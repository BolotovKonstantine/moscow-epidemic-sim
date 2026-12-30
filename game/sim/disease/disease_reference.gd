extends RefCounted

# Независимый эталон заражения и течения болезни (#111) для сверки нативного ядра (#112, #113).
# Вход — готовые присутствия жителей в группах, без движения и медицины; время поступления в больницу
# (#117) даёт medicine_reference.gd полями admissions и hospital_factor. Правила —
# docs/infection.md: накопленный риск сравнивается с личным порогом жителя, момент заражения
# находится точно, поэтому результат не зависит от частоты проверок. Все величины целые.
# Маски (#140, docs/measures.md) — поле masks {source, receiver, changes}: смена состава соблюдающих и мест.
# Эталон ядро не вызывает и не оптимизирован: история групп хранится целиком.

const Philox := preload("res://sim/core/philox.gd")
const MinHeap := preload("res://sim/core/min_heap.gd")

const STREAM_TRANSMISSION := 5
const STREAM_COURSE := 6
const NONE := -1
const STAGES := ["S", "E", "Ip", "Ia", "Is", "V", "H", "R", "D"]
const ALLOWED := ["S>E", "E>Ip", "Ip>Ia", "Ip>Is", "Ia>R", "Is>R", "Is>V", "V>H", "V>R", "V>D", "H>R", "H>D"]
const LN2_Q26 := 46516320  # ln 2 в единицах 2⁻²⁶
# Номера розыгрышей течения: у жителя одно заражение за партию, поэтому время в счётчик не входит.
enum Draw { LATENT, PRESYMPTOMATIC, SYMPTOMATIC, INFECTIOUS, SEVERE, TO_SEVERE, DEATH, SEVERE_TIME }
# Порядок событий одного жителя в одну секунду.
enum Kind { LEAVE, STAGE, ENTER, MASKS }

var scene: Dictionary
var now := 0
var next_sweep: int
var key_transmission: int
var key_course: int

var stage: Array = []
var limit: PackedInt64Array      # личный порог риска, 2⁻²⁶
var exposure: PackedInt64Array   # риск завершённых присутствий, 2⁻²⁶
var course: Array = []           # на жителя: будущие [время, стадия]
var group_of: PackedInt32Array
var groups: Array = []           # {rate, risk, time, slope, present, sources, history}
var masked := {}                 # соблюдающие жители
var mask_places: Array = []      # виды групп, где действуют маски
var heap := MinHeap.new()
var infections: Array = []       # [время, житель, группа, источник]
var transitions: Array = []      # [время, житель, из, в]
var violations: Array = []


func _init(scene_value: Dictionary, reverse_init := false) -> void:
	scene = scene_value
	next_sweep = scene.sweep_s
	key_transmission = Philox.stream_key(scene.seed, STREAM_TRANSMISSION)
	key_course = Philox.stream_key(scene.seed, STREAM_COURSE)
	var n: int = scene.persons.size()
	limit.resize(n)
	exposure.resize(n)
	group_of.resize(n)
	group_of.fill(NONE)
	for id in n:
		stage.append("S")
		course.append([])
		limit[id] = risk_limit(Philox.draw(key_transmission, id, 0, 0, 0))
	for name in scene.groups:
		groups.append({"kind": name, "rate": scene.contexts[name], "risk": 0, "time": 0, "slope": 0,
				"present": {}, "sources": {}, "history": []})
	var order := range(n)
	if reverse_init:
		order.reverse()
	for id in order:
		for p in scene.presences[id]:
			heap.push([p[0], id, Kind.ENTER, p[2]])
			heap.push([p[1], id, Kind.LEAVE, p[2]])
	for i in scene.get("masks", {}).get("changes", []).size():
		heap.push([scene.masks.changes[i][0], NONE, Kind.MASKS, i])
	for item in scene.initial:
		_infect(item[0], 0, NONE, NONE, item[1] == "Ip")


# −ln((r + 1) / 2³²) в единицах 2⁻²⁶, целыми числами: двоичный логарифм возведением в квадрат. Не
# меньше 1, поэтому нулевой риск никогда не заражает.
static func risk_limit(r: int) -> int:
	var x := r + 1
	var e := 0
	while (x >> (e + 1)) > 0:
		e += 1
	var m := x << (30 - e) if e <= 30 else x >> (e - 30)  # мантисса в [2³⁰, 2³¹)
	var log2 := e
	for i in 30:
		m = (m * m) >> 30
		log2 <<= 1
		if m >= 1 << 31:
			m >>= 1
			log2 |= 1
	return maxi(1, (((32 << 30) - log2) * LN2_Q26) >> 30)


# Длительность по квантилям 0, 10, …, 100 % с линейной интерполяцией.
static func duration(quantiles: Array, r: int) -> int:
	var x := r * 10
	var i := x >> 32
	return quantiles[i] + (((quantiles[i + 1] - quantiles[i]) * (x & 0xFFFFFFFF)) >> 32)


# ---------- Группы и риск ----------

# Довести накопленный риск группы до текущего времени.
func _touch(g: Dictionary) -> void:
	if now > g.time:
		if g.slope > 0:
			g.history.append([g.time, g.risk, g.slope, g.sources.duplicate()])
			g.risk += g.slope * (now - g.time)
		g.time = now


# Риск в секунду для восприимчивого: средняя заразность остальных присутствующих × ставка вида.
func _retune(g: Dictionary) -> void:
	var total := 0
	for id in g.sources:
		total += g.sources[id]
	var others: int = g.present.size() - 1
	g.slope = total * g.rate / (others * 1024) if others > 0 else 0


# Риск жителя, пока накопленный риск группы рос от from до to. Округляется каждый конец отдельно:
# так ядро может прибавлять вход и вычитать выход в любом порядке (docs/infection.md).
func _gain(id: int, from: int, to: int) -> int:
	var s: int = scene.persons[id].susceptibility
	if _in_mask(id):
		s = (s * scene.masks.receiver) >> 10
	return ((to * s) >> 16) - ((from * s) >> 16)  # 2⁻³² × 1/1024 → 2⁻²⁶


func _enter(id: int, group: int) -> void:
	if stage[id] == "D":
		return
	if group_of[id] != NONE:
		violations.append("житель %d в двух группах" % id)
	var g: Dictionary = groups[group]
	_touch(g)
	group_of[id] = group
	g.present[id] = g.risk
	_set_source(g, id)
	_retune(g)


func _leave(id: int) -> void:
	if group_of[id] == NONE:
		return
	var g: Dictionary = groups[group_of[id]]
	_touch(g)
	_check(id, g)
	if stage[id] == "S":
		exposure[id] += _gain(id, g.present[id], g.risk)
	g.present.erase(id)
	g.sources.erase(id)
	group_of[id] = NONE
	_retune(g)


func _set_source(g: Dictionary, id: int) -> void:
	var q: int = scene.infectiousness.get(stage[id], 0)
	if _in_mask(id):
		q = (q * scene.masks.source) >> 10
	if q > 0:
		g.sources[id] = q
	else:
		g.sources.erase(id)


func _in_mask(id: int) -> bool:
	return masked.has(id) and group_of[id] != NONE and mask_places.has(groups[group_of[id]].kind)


# Меняется состав масок: прежний риск засчитывается по прежним множителям, дальше действуют новые.
func _change_masks(change: Array) -> void:
	for g in groups:
		_touch(g)
		for id in g.present.keys():
			_check(id, g)
			if stage[id] == "S":
				exposure[id] += _gain(id, g.present[id], g.risk)
			g.present[id] = g.risk
	mask_places = change[1]
	masked = change[2]
	for g in groups:
		for id in g.present:
			_set_source(g, id)
		_retune(g)


# Дошёл ли риск жителя до порога; если да — первая секунда, когда это случилось, и источник среди
# заразных этого отрезка с вероятностью по их вкладу.
func _check(id: int, g: Dictionary) -> void:
	if stage[id] != "S":
		return
	var need: int = limit[id] - exposure[id]
	var start: int = g.present[id]
	if _gain(id, start, g.risk) < need:
		return
	for i in g.history.size():
		var h: Array = g.history[i]
		var end_risk: int = g.history[i + 1][1] if i + 1 < g.history.size() else g.risk
		if end_risk <= start or _gain(id, start, end_risk) < need:
			continue
		var lo := 0
		var hi: int = (end_risk - h[1]) / h[2]
		while hi - lo > 1:
			var mid := (lo + hi) / 2
			if _gain(id, start, h[1] + h[2] * mid) >= need:
				hi = mid
			else:
				lo = mid
		_infect(id, h[0] + hi, group_of[id], _pick_source(id, h[3]), false)
		return
	violations.append("житель %d: момент заражения не найден" % id)


func _pick_source(id: int, sources: Dictionary) -> int:
	var ids := sources.keys()
	ids.sort()
	var total := 0
	for j in ids:
		total += sources[j]
	var r: int = Philox.below(key_transmission, id, 1, 0, 0, total)[0]
	for j in ids:
		r -= sources[j]
		if r < 0:
			return j
	return NONE


# ---------- Течение ----------

func _draw(id: int, what: int) -> int:
	return Philox.draw(key_course, id, what, 0, 0)


# Всё течение разыгрывается при заражении; without_latent — нулевой пациент сразу в Ip.
func _infect(id: int, t: int, group: int, source: int, without_latent: bool) -> void:
	var p: Dictionary = scene.persons[id]
	var d: Dictionary = scene.durations
	infections.append([t, id, group, source])
	_set_stage(id, t, "E")
	var plan := []
	var at := t if without_latent else t + duration(d.latent, _draw(id, Draw.LATENT))
	plan.append([at, "Ip"])
	at += duration(d.presymptomatic, _draw(id, Draw.PRESYMPTOMATIC))
	if _draw(id, Draw.SYMPTOMATIC) >= p.symptomatic:
		plan.append([at, "Ia"])
		plan.append([at + duration(d.asymptomatic, _draw(id, Draw.INFECTIOUS)), "R"])
	else:
		plan.append([at, "Is"])
		if _draw(id, Draw.SEVERE) >= p.severe:
			plan.append([at + duration(d.symptomatic, _draw(id, Draw.INFECTIOUS)), "R"])
		else:
			at += duration(d.to_severe, _draw(id, Draw.TO_SEVERE))
			plan.append([at, "V"])
			var end := at + duration(d.severe, _draw(id, Draw.SEVERE_TIME))
			var death: int = p.death
			var admitted: int = scene.get("admissions", {}).get(id, NONE)
			if admitted > at and admitted < end:  # больница меняет только вероятность смерти (docs/medicine.md)
				plan.append([admitted, "H"])
				death = treated_death(death, scene.hospital_factor, admitted - at, end - at)
			plan.append([end, "D" if _draw(id, Draw.DEATH) < death else "R"])
	course[id] = plan
	if without_latent:
		_next_stage(id, t)
	else:
		if at <= now and now > 0:
			violations.append("житель %d: переход раньше проверки" % id)
		heap.push([plan[0][0], id, Kind.STAGE, 0])


# Порог смерти при лечении: factor — доля риска в больнице в единицах 2⁻¹⁶, waited — секунд без койки из
# total секунд тяжёлого периода.
static func treated_death(death: int, factor: int, waited: int, total: int) -> int:
	return (death * (factor + (65536 - factor) * waited / total)) >> 16


func _next_stage(id: int, t: int) -> void:
	var step: Array = course[id].pop_front()
	_set_stage(id, t, step[1])
	if not course[id].is_empty():
		heap.push([course[id][0][0], id, Kind.STAGE, 0])
	if group_of[id] == NONE:
		return
	if stage[id] == "D":
		_leave(id)
		return
	var g: Dictionary = groups[group_of[id]]
	_touch(g)
	_set_source(g, id)
	_retune(g)


func _set_stage(id: int, t: int, to: String) -> void:
	if not ALLOWED.has(stage[id] + ">" + to):
		violations.append("житель %d: переход %s → %s" % [id, stage[id], to])
	transitions.append([t, id, stage[id], to])
	stage[id] = to


# ---------- Продвижение ----------

# События раньше t; на границах sweep_s — проверка всех присутствующих, включая границу t.
func advance_to(t: int) -> void:
	assert(t >= now)
	while next_sweep <= t:
		_events_before(next_sweep)
		now = next_sweep
		for g in groups:
			_touch(g)
			for id in g.present.keys():
				_check(id, g)
		next_sweep += scene.sweep_s
	_events_before(t)
	now = t


func _events_before(t: int) -> void:
	while not heap.is_empty() and heap.top()[0] < t:
		var e: Array = heap.pop()
		now = e[0]
		match e[2]:
			Kind.LEAVE:
				_leave(e[1])
			Kind.STAGE:
				_next_stage(e[1], now)
			Kind.ENTER:
				_enter(e[1], e[3])
			Kind.MASKS:
				_change_masks(scene.masks.changes[e[3]])


func snapshot() -> Dictionary:
	var counts := {}
	for name in STAGES:
		counts[name] = 0
	for s in stage:
		counts[s] += 1
	return {"t": now, "counts": counts, "stages": stage.duplicate()}


static func run_scene(scene_value: Dictionary, chunks := [], reverse_init := false) -> Dictionary:
	var sim = load("res://sim/disease/disease_reference.gd").new(scene_value, reverse_init)
	var checkpoints := []
	var i := 0
	for t in scene_value.checkpoints_s + [scene_value.duration_s]:
		while sim.now < t:
			var step: int = t - sim.now
			if not chunks.is_empty():
				step = mini(step, chunks[i % chunks.size()])
				i += 1
			sim.advance_to(sim.now + step)
		if checkpoints.size() < scene_value.checkpoints_s.size():
			checkpoints.append(sim.snapshot())
	# Заражение находится при проверке, поэтому порядок записи зависит от неё; выход — по времени.
	# Два перехода жителя в одну секунду возможны только у нулевого пациента (S → E → Ip).
	sim.infections.sort()
	sim.transitions.sort_custom(func(a, b):
		return [a[0], a[1], STAGES.find(a[3])] < [b[0], b[1], STAGES.find(b[3])])
	return {"infections": sim.infections, "transitions": sim.transitions,
			"checkpoints": checkpoints, "violations": sim.violations}
