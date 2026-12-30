extends RefCounted

# Эталон обращения к врачу (#116) и больницы (#117, docs/medicine.md) для сверки ядра: запись в ближайшую
# поликлинику, очередь по (время записи, ID), приём, анализ, выявление и изоляция; койки, единая очередь
# тяжёлых, перевозка и выписка. Вход — переходы болезни и журнал
# движения прошлого прохода, выход — приёмы для движения, запреты выезда и журнал медицины. Всё решается
# на границах минут; ядро не вызывается. Формат — tests/scenarios/README.md.

const Philox := preload("res://sim/core/philox.gd")
const MinHeap := preload("res://sim/core/min_heap.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")
const Mobility := preload("res://sim/mobility/mobility_reference.gd")

const KEYS := ["clinics", "start_weekday", "seek_care", "seek_delay_h", "result_delay_h", "clinic_visits_per_1000",
		"clinic_hours", "visit_min", "arrive_early_min", "booking_lead_h", "test_sensitivity", "isolation_days", "isolation"]
const HOSPITAL_KEYS := ["hospitals", "hospital_areas", "beds_per_1000", "transfer_h", "hospital_death_factor"]
const DAY := 86400
const TWO32 := 4294967296.0
const STREAM_BEHAVIOR := 7
const STREAM_MEDICINE := 9
const NEVER := 1 << 60
# Номера розыгрышей: у жителя одно обращение за партию.
enum Draw { SEEK, SEEK_DELAY, TEST, RESULT_DELAY, HOSPITAL_TEST, HOSPITAL_RESULT_DELAY }
# Порядок внутри одной границы минуты; одинаковые — по (время, ID).
enum Kind { CHANGE, RESULT, CHECK, BOOK, REPLAN, DEPART, NEED, FREE, ASSIGN, ADMIT, HOSPITAL_RESULT }
enum State { WAITING, BOOKED, TRAVELLING, TESTED, CLOSED }
# Порядок записей журнала одного жителя в одну секунду — коды MedicineEvent ядра.
const EVENTS := ["miss", "visit", "negative", "positive", "cancel", "book", "no_path"]
# То же у больницы — коды HospitalEventKind: стал тяжёлым, выделена койка, поступил, результат анализа,
# болезнь кончилась до поступления (с койкой и без неё), выписан, умер в больнице.
const HOSPITAL_EVENTS := ["need", "bed", "admit", "negative", "positive", "release", "unserved", "discharge", "death"]
enum Bed { WAITING, ASSIGNED, ADMITTED, CLOSED }


# Параметры сцены в целых: секунды и пороги ⌊P·2³²⌋. {"error"} — сцена неверна.
static func parse(data: Variant, stay_home: Dictionary, buildings: int) -> Dictionary:
	if typeof(data) != TYPE_DICTIONARY:
		return {"error": "medicine: нужен объект"}
	var known: Array = data.keys()
	known.sort()
	var wanted := KEYS + (HOSPITAL_KEYS if data.has("hospitals") else []) + (["report_delay_h"] if data.has("report_delay_h") else [])
	wanted.sort()
	if known != wanted:
		return {"error": "medicine: поля %s" % [wanted]}
	var m := {"clinics": data.clinics.map(func(b): return int(b)), "start_weekday": int(data.start_weekday)}
	if m.clinics.is_empty() or m.clinics.any(func(b): return b < 0 or b >= buildings):
		return {"error": "medicine.clinics: здания сцены"}
	for name in ["seek_delay_h", "result_delay_h"]:
		var q: Array = data[name].map(func(h): return int(floorf(h * 3600.0 + 0.5)))
		var ordered := q.duplicate()
		ordered.sort()
		if q.size() != 11 or q[0] < 0 or q != ordered:
			return {"error": "medicine.%s: 11 неубывающих квантилей" % name}
		m[name.trim_suffix("_h")] = q
	for name in ["seek_care", "isolation"]:
		m[name] = []
		for b in 4:
			for r in 4:
				if name == "isolation" and (data.isolation.behavior[b] < stay_home.behavior[b]
						or data.isolation.resources[r] < stay_home.resources[r]):
					return {"error": "medicine.isolation: множители не меньше stay_home"}
				m[name].append(int(floorf(data[name].behavior[b] * data[name].resources[r] * TWO32)))
	m.per_1000 = float(data.clinic_visits_per_1000)
	m.open = int(data.clinic_hours[0]) * 3600
	m.close = int(data.clinic_hours[1]) * 3600
	m.visit = int(data.visit_min) * 60
	m.early = int(data.arrive_early_min) * 60
	m.lead = int(data.booking_lead_h) * 3600
	m.sensitivity = int(floorf(data.test_sensitivity * TWO32))
	m.isolation_s = int(data.isolation_days) * DAY
	if data.has("hospitals"):
		m.hospitals = data.hospitals.map(func(b): return int(b))
		m.areas = data.hospital_areas.map(func(a): return int(a))
		if m.hospitals.is_empty() or m.hospitals.any(func(b): return b < 0 or b >= buildings) or m.areas.size() != m.hospitals.size():
			return {"error": "medicine.hospitals: здания сцены и площадь каждого"}
		m.beds_per_1000 = float(data.beds_per_1000)
		m.transfer_s = int(floorf(data.transfer_h * 3600.0 + 0.5))
		m.factor = int(floorf(data.hospital_death_factor * 65536.0 + 0.5))
	if data.has("report_delay_h"):
		m.report_delay = int(floorf(data.report_delay_h * 3600.0 + 0.5))
	return m


# Поликлиника каждого дома и приёмов в день у каждой.
static func attach(m: Dictionary, scene: Dictionary) -> void:
	m.clinic_of = []
	var people := []
	people.resize(m.clinics.size())
	people.fill(0)
	for r in scene.residents:
		var home: Array = scene.buildings[r.home]
		var best := 0
		for c in m.clinics.size():
			if _far(home, scene.buildings[m.clinics[c]]) < _far(home, scene.buildings[m.clinics[best]]):
				best = c
		m.clinic_of.append(best)
		people[best] += 1
	m.capacity = people.map(func(n): return maxi(1, int(floorf(n * m.per_1000 / 1000.0))))
	if m.has("hospitals"):
		m.beds = share_beds(int(floorf(scene.residents.size() * m.beds_per_1000 / 1000.0)), m.areas)


# Койки региона по больницам пропорционально площади: целые части, остаток — наибольшим дробным частям,
# при равенстве — меньшему номеру. Площадь неизвестна у всех — поровну.
static func share_beds(total: int, areas: Array) -> Array:
	var sum: int = areas.reduce(func(a, b): return a + b, 0)
	var parts := areas if sum > 0 else areas.map(func(_a): return 1)
	if sum == 0:
		sum = areas.size()
	var beds := parts.map(func(a): return total * a / sum)
	var order := range(parts.size())
	order.sort_custom(func(a, b):
		var x: int = total * parts[a] % sum
		var y: int = total * parts[b] % sum
		return x > y or (x == y and a < b))
	for i in total - int(beds.reduce(func(a, b): return a + b, 0)):
		beds[order[i]] += 1
	return beds


# Состояние до первого прохода: никто не обращался и не в больнице.
static func nothing() -> Dictionary:
	return {"log": [], "errands": [], "records": {}, "hospital_log": [], "stays": [], "admissions": {}, "beds": {}}


static func _far(a: Array, b: Array) -> float:
	return (a[0] - b[0]) * (a[0] - b[0]) + (a[1] - b[1]) * (a[1] - b[1])


# Время приёма номер k рабочего дня: равномерно по часам приёма, с точностью до минуты.
static func _slot_time(m: Dictionary, clinic: int, day: int, k: int) -> int:
	return day * DAY + (m.open + (m.close - m.open) * k / int(m.capacity[clinic])) / 60 * 60


# Первое свободное время не раньше earliest; пропущенные места пропадают.
static func _next_slot(m: Dictionary, cursors: Array, clinic: int, earliest: int) -> int:
	var c: Array = cursors[clinic]
	if c[0] < earliest / DAY:
		c[0] = earliest / DAY
		c[1] = 0
	while true:
		if c[1] >= m.capacity[clinic] or (m.start_weekday + c[0]) % 7 >= 5:
			c[0] += 1
			c[1] = 0
			continue
		var t := _slot_time(m, clinic, c[0], c[1])
		c[1] += 1
		if t >= earliest:
			return t
	return 0


# Место жителя перед границей t по журналу движения: [время, где] по возрастанию.
static func _where(places: Array, t: int) -> String:
	var at := Mobility.HOME
	for x in places:
		if x[0] < t:
			at = x[1]
	return at


static func run(m: Dictionary, mover, scene: Dictionary, seed: int, profiles: Array, transitions: Array, moves: Array) -> Dictionary:
	var planner = mover.planner
	var key := Philox.stream_key(seed, STREAM_MEDICINE)
	var key_behavior := Philox.stream_key(seed, STREAM_BEHAVIOR)
	var n: int = scene.residents.size()
	var history := []   # переходы жителя [время, стадия]
	var places := []
	for id in n:
		history.append([])
		places.append([])
	for x in transitions:
		history[x[1]].append([x[0], x[3]])
	var last := []
	last.resize(n)
	last.fill(0)
	for x in moves:
		var id: int = x[1]
		match x[2]:
			"depart":
				last[id] = x[4]
				places[id].append([x[0], "way"])
			"arrive":
				places[id].append([x[0], x[3]])
			"hospital":
				places[id].append([x[0], Mobility.HOSPITAL])
			"discharged":
				places[id].append([x[0], Mobility.HOME])
			"returned":
				var from_home: bool = last[id] == Mobility.OUTBOUND or last[id] == Mobility.TO_CLINIC
				places[id].append([x[0], Mobility.HOME if from_home else (Mobility.VISIT if last[id] == Mobility.FROM_CLINIC else Mobility.PLACE)])
	var stage_before := func(id: int, t: int) -> String:
		var stage := "S"
		for x in history[id]:
			if x[0] < t:
				stage = x[1]
		return stage

	var heap := MinHeap.new()
	var records := {}
	var log := []
	var errands := []
	var cursors := []
	for c in m.clinics.size():
		cursors.append([0, 0])
	var after := func(t: int) -> int: return t / 60 * 60 + 60  # первая граница позже t
	for x in transitions:
		if x[3] == "Is" and Philox.draw(key, x[1], Draw.SEEK, 0, 0) < m.seek_care[profiles[x[1]]]:
			var t: int = x[0] + Disease.duration(m.seek_delay, Philox.draw(key, x[1], Draw.SEEK_DELAY, 0, 0))
			records[x[1]] = {"state": State.WAITING, "slot": -1, "depart": -1, "days": [], "isolated": [NEVER, NEVER]}
			heap.push([after.call(t), Kind.BOOK, t, x[1]])
		elif x[2] == "Is" and records.has(x[1]):
			heap.push([after.call(x[0]), Kind.CHANGE, x[0], x[1]])
	var hospital := nothing()
	var free: Array = m.get("beds", []).duplicate()
	var queue := []   # ждущие койки [время перехода в V, житель]
	var ended := {}   # когда кончился тяжёлый период
	if m.has("hospitals"):
		for x in transitions:
			if x[3] == "V":
				heap.push([after.call(x[0]), Kind.NEED, x[0], x[1]])
			elif x[2] == "V" and x[3] != "H" or x[2] == "H":
				heap.push([after.call(x[0]), Kind.FREE, x[0], x[1]])
				ended[x[1]] = x

	# Кордон меняет пути записанных: движение вводит его раньше событий секунды, медицина видит на следующей границе.
	if mover.cordon != null:
		for t in mover.cordon.changes:
			heap.push([t + 60, Kind.REPLAN, t, -1])

	while not heap.is_empty() and heap.top()[0] <= scene.duration_s:
		var item: Array = heap.pop()
		var now: int = item[0]
		var id: int = item[3]
		if item[1] >= Kind.NEED:
			_hospital_step(m, scene, item, heap, hospital, free, queue, ended, records.get(id, {}),
					_where(places[id], now), profiles[id], key, key_behavior)
			continue
		if item[1] == Kind.REPLAN:
			for i in n:
				if not records.has(i) or records[i].state != State.BOOKED or records[i].depart < now:
					continue
				var booked: Dictionary = records[i]
				var there: Dictionary = mover.route(now, scene.residents[i].profile, planner.endpoint_building(scene.residents[i].home),
						planner.endpoint_building(m.clinics[m.clinic_of[i]]), booked.periods[0])
				if there.mode == "none":
					continue
				booked.there = there
				var depart := maxi(now, booked.slot - m.early - there.time_s)
				if depart != booked.depart:
					booked.depart = depart
					heap.push([depart / 60 * 60, Kind.DEPART, depart, i])
			continue
		var r: Dictionary = records[id]
		var clinic: int = m.clinic_of[id]
		match item[1]:
			Kind.CHANGE:  # выздоровел или стал тяжёлым до выезда на приём
				if r.state == State.WAITING or r.state == State.BOOKED or (r.state == State.TRAVELLING and item[2] <= r.depart):
					if r.slot >= 0:
						log.append([item[2], id, "cancel", clinic])
					if r.state != State.WAITING:
						r.days[-1][1] = now
					r.state = State.CLOSED
			Kind.BOOK:
				if r.state != State.WAITING:
					continue
				var earliest: int = now + m.lead
				if _where(places[id], now) != Mobility.HOME:
					earliest = maxi(earliest, (now / DAY + 1) * DAY)
				r.slot = _next_slot(m, cursors, clinic, earliest)
				var home: Dictionary = planner.endpoint_building(scene.residents[id].home)
				var place: Dictionary = planner.endpoint_building(m.clinics[clinic])
				var profile: String = scene.residents[id].profile
				r.periods = [planner.period_at(maxi(0, r.slot - m.early)), planner.period_at(r.slot + m.visit)]
				r.there = mover.route(now, profile, home, place, r.periods[0])
				r.back = mover.route(now, profile, place, home, r.periods[1])
				if r.back.mode == "none":  # кордон не пускает назад: домой вернётся обычным путём без контроля
					r.back = planner.choose(profile, place, home, r.periods[1])
				if r.there.mode == "none" or r.back.mode == "none":
					log.append([item[2], id, "no_path", clinic])
					r.state = State.CLOSED
					continue
				log.append([item[2], id, "book", clinic, r.slot])
				r.state = State.BOOKED
				r.days.append([now, NEVER, r.slot / DAY])
				r.depart = maxi(now, r.slot - m.early - r.there.time_s)
				heap.push([r.depart / 60 * 60, Kind.DEPART, r.depart, id])
				heap.push([r.slot, Kind.CHECK, r.slot, id])
			Kind.DEPART:
				if r.state == State.BOOKED and r.depart == item[2] and _where(places[id], now) == Mobility.HOME:
					r.state = State.TRAVELLING
					errands.append({"id": id, "begin_s": now, "depart_s": r.depart, "by_s": r.slot,
							"until_s": r.slot + m.visit, "building": m.clinics[clinic], "there": r.there, "back": r.back, "periods": r.periods})
			Kind.CHECK:
				if (r.state != State.BOOKED and r.state != State.TRAVELLING) or r.slot != now:
					continue
				if r.state == State.TRAVELLING and _where(places[id], now) == Mobility.VISIT:
					var stage: String = stage_before.call(id, now)
					var positive: bool = (stage == "Is" or stage == "V") and Philox.draw(key, id, Draw.TEST, 0, 0) < m.sensitivity
					var t: int = now + Disease.duration(m.result_delay, Philox.draw(key, id, Draw.RESULT_DELAY, 0, 0))
					log.append([now, id, "visit", clinic])
					r.state = State.TESTED
					r.positive = positive
					if positive and Philox.draw(key_behavior, id, 0, 0, 0) < m.isolation[profiles[id]]:
						r.isolated = [t, t + m.isolation_s]
					heap.push([after.call(t), Kind.RESULT, t, id])
				else:
					log.append([now, id, "miss", clinic])
					r.days[-1][1] = now
					if stage_before.call(id, now) == "Is":
						r.state = State.WAITING
						heap.push([after.call(now), Kind.BOOK, now, id])
					else:  # выздоровел или стал тяжёлым в дороге
						r.state = State.CLOSED
			Kind.RESULT:
				log.append([item[2], id, "positive" if r.positive else "negative", clinic])
	log.sort_custom(func(a, b):
		var x := [a[0], a[1], EVENTS.find(a[2])]
		return MinHeap.less(x, [b[0], b[1], EVENTS.find(b[2])]))
	hospital.hospital_log.sort_custom(func(a, b):
		var x := [a[0], a[1], HOSPITAL_EVENTS.find(a[2])]
		return MinHeap.less(x, [b[0], b[1], HOSPITAL_EVENTS.find(b[2])]))
	hospital.merge({"log": log, "errands": errands, "records": records}, true)
	return hospital


# Больница (#117). На одной границе сначала становятся в очередь и освобождают койки, затем койки
# достаются очереди по порядку, затем приезжают: перевозка за нулевое время возможна в ту же минуту.
static func _hospital_step(m: Dictionary, scene: Dictionary, item: Array, heap, out: Dictionary, free: Array, queue: Array,
		ended: Dictionary, care: Dictionary, where: String, profile: int, key: int, key_behavior: int) -> void:
	var now: int = item[0]
	var id: int = item[3]
	var note := func(t: int, event: String, hospital: int) -> void: out.hospital_log.append([t, id, event, hospital])
	match item[1]:
		Kind.NEED:
			out.beds[id] = {"state": Bed.WAITING, "hospital": -1, "isolated": [NEVER, NEVER]}
			queue.append([item[2], id])
			note.call(item[2], "need", -1)
			heap.push([now, Kind.ASSIGN, now, id])
		Kind.FREE:
			var r: Dictionary = out.beds[id]
			if r.state == Bed.WAITING:
				queue.erase(queue.filter(func(x): return x[1] == id)[0])
				note.call(item[2], "unserved", -1)
			else:
				free[r.hospital] += 1
				var event := "release"
				if r.state == Bed.ADMITTED:
					event = "death" if ended[id][3] == "D" else "discharge"
					if event == "discharge":
						out.stays.filter(func(x): return x.id == id)[0].to_s = now
				note.call(item[2], event, r.hospital)
				heap.push([now, Kind.ASSIGN, now, id])
			r.state = Bed.CLOSED
		Kind.ASSIGN:  # одного события на границу хватило бы, повторы ничего не меняют
			queue.sort()
			while not queue.is_empty() and free.any(func(x): return x > 0):
				var first: int = queue.pop_front()[1]
				var home: Array = scene.buildings[scene.residents[first].home]
				var best := -1
				for h in free.size():
					if free[h] > 0 and (best < 0 or _far(home, scene.buildings[m.hospitals[h]]) < _far(home, scene.buildings[m.hospitals[best]])):
						best = h
				free[best] -= 1
				out.beds[first].state = Bed.ASSIGNED
				out.beds[first].hospital = best
				out.hospital_log.append([now, first, "bed", best])
				heap.push([(now + m.transfer_s + 59) / 60 * 60, Kind.ADMIT, now, first])
		Kind.ADMIT:
			var r: Dictionary = out.beds[id]
			if r.state != Bed.ASSIGNED or (ended.has(id) and ended[id][0] <= now):
				return
			if not [Mobility.HOME, Mobility.PLACE, Mobility.VISIT].has(where):  # заберут после поездки
				heap.push([now + 60, Kind.ADMIT, item[2], id])
				return
			r.state = Bed.ADMITTED
			out.admissions[id] = now
			out.stays.append({"id": id, "from_s": now, "to_s": -1})
			note.call(now, "admit", r.hospital)
			if care.get("positive", false):  # уже выявлен или положительный результат в пути
				return
			r.positive = Philox.draw(key, id, Draw.HOSPITAL_TEST, 0, 0) < m.sensitivity
			var t: int = now + Disease.duration(m.result_delay, Philox.draw(key, id, Draw.HOSPITAL_RESULT_DELAY, 0, 0))
			if r.positive and Philox.draw(key_behavior, id, 0, 0, 0) < m.isolation[profile]:
				r.isolated = [t, t + m.isolation_s]
			heap.push([t / 60 * 60 + 60, Kind.HOSPITAL_RESULT, t, id])
		Kind.HOSPITAL_RESULT:
			note.call(item[2], "positive" if out.beds[id].positive else "negative", out.beds[id].hospital)


# Отчёт мэру (#118): выявленные и умершие среди них по суткам отчёта, [случаи, смерти] на сутки.
# Смерть попадает в отчёт не раньше, чем житель выявлен; виден отчёт со временем не позже конца сцены.
static func reports(m: Dictionary, care: Dictionary, transitions: Array, duration_s: int) -> Array:
	var days := []
	for d in duration_s / DAY + 1:
		days.append([0, 0])
	var found := {}
	for x in care.log + care.hospital_log:
		if x[2] == "positive":
			found[x[1]] = x[0]
	var add := func(t: int, column: int) -> void:
		if t + m.report_delay <= duration_s:
			days[(t + m.report_delay) / DAY][column] += 1
	for id in found:
		add.call(found[id], 0)
	for x in transitions:
		if x[3] == "D" and found.has(x[1]):
			add.call(maxi(x[0], found[x[1]]), 1)
	return days


# Держит ли медицина дома: день приёма или изоляция. Запись действует с границы, на которой сделана.
static func keeps_home(care: Dictionary, id: int, t: int) -> bool:
	if care.beds.has(id) and t >= care.beds[id].isolated[0] and t < care.beds[id].isolated[1]:
		return true
	if not care.records.has(id):
		return false
	var r: Dictionary = care.records[id]
	return (t >= r.isolated[0] and t < r.isolated[1]) or r.days.any(func(d): return t >= d[0] and t < d[1] and t / DAY == d[2])
