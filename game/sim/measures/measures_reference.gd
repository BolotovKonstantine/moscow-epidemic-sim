extends RefCounted

# Эталон указов мэра (#140, docs/measures.md) для сверки ядра: подготовка, вступление и отмена указов, деньги,
# усталость и соблюдение каждого жителя, оценка для мэра. Команды заданы сценой, поэтому весь ход мер
# известен до расчёта болезни. Действие масок считает disease_reference.gd, удалённой работы —
# epidemic_reference.gd, кордона — cordon_reference.gd и mobility_reference.gd. Ядро не вызывается. Формат — tests/scenarios/README.md.

const Philox := preload("res://sim/core/philox.gd")
const Cordon := preload("res://sim/measures/cordon_reference.gd")
const CordonPlanner := preload("res://sim/measures/cordon_planner.gd")

const DAY := 86400
const INTERVAL := 300
const TWO32 := 4294967296.0
const STREAM_MEASURES := 10
const STREAM_ESTIMATE := 11
const MEASURES := ["masks", "remote"]
const PLACES := ["collective", "visit", "ride"]
const KEYS := ["compliance", "fatigue", "masks", "remote", "budget", "estimate_sample", "decrees"]
const FULL := 10000  # усталость — в 1/10 000
const NEVER := 1 << 60
const CORDON_KEYS := ["pass", "service_s", "patience_h", "prepare_h", "post_prepare_h", "area_m2", "max_zones", "max_posts",
		"intro", "daily", "new_post"]
enum Draw { MASKS, REMOTE, ELIGIBLE, PASS }


# Параметры сцены в целых: пороги ⌊P·2³²⌋, доли масок в 1/1024, деньги в 1/1000 суточной единицы.
# scene — сцена движения: число жителей и улицы для постов.
static func parse(data: Variant, scene: Dictionary) -> Dictionary:
	var residents: int = scene.residents.size()
	if typeof(data) != TYPE_DICTIONARY:
		return {"error": "measures: нужен объект"}
	var wrong := _keys(data, KEYS + (["cordon"] if data.has("cordon") else []), "measures")
	if wrong == "" and data.has("cordon"):
		wrong = _keys(data.cordon, CORDON_KEYS, "measures.cordon")
	for x in [["fatigue", ["grace_days", "per_day", "floor"]], ["masks", ["capability", "source_factor", "receiver_factor", "prepare_h"]],
			["remote", ["workers", "eligible", "prepare_h"]], ["budget", ["start", "income", "masks", "remote"] + (["loss_factor"] if data.budget.has("loss_factor") else [])]]:
		if wrong == "":
			wrong = _keys(data[x[0]], x[1], "measures.%s" % x[0])
	if wrong != "":
		return {"error": wrong}
	for x in [["compliance", data.compliance], ["masks.capability", data.masks.capability], ["remote.eligible", data.remote.eligible]]:
		if x[1].size() != 4 or x[1].any(func(p): return p < 0.0 or p > 1.0):
			return {"error": "measures.%s: четыре вероятности" % x[0]}
	for x in [data.masks.source_factor, data.masks.receiver_factor, data.fatigue.per_day, data.fatigue.floor]:
		if x < 0.0 or x > 1.0:
			return {"error": "measures: доля вне [0, 1]"}
	var milli := func(x: float) -> int: return int(floorf(x * 1000.0 + 0.5))
	var m := {
		"grace": int(data.fatigue.grace_days),
		"per_day": int(floorf(data.fatigue.per_day * FULL + 0.5)),
		"floor": int(floorf(data.fatigue.floor * FULL + 0.5)),
		"source": int(floorf(data.masks.source_factor * 1024.0 + 0.5)),
		"receiver": int(floorf(data.masks.receiver_factor * 1024.0 + 0.5)),
		"prepare": {"masks": int(data.masks.prepare_h) * 3600, "remote": int(data.remote.prepare_h) * 3600},
		"workers": {}, "money": milli.call(data.budget.start), "income": milli.call(data.budget.income), "loss": milli.call(data.budget.get("loss_factor", 0.0)),
		"intro": {}, "daily": {}, "sample": int(data.estimate_sample), "commands": [],
	}
	for name in MEASURES:
		m.intro[name] = milli.call(data.budget[name][0])
		m.daily[name] = milli.call(data.budget[name][1])
	for id in data.remote.workers:
		if id < 0 or id >= residents:
			return {"error": "measures.remote.workers: жители сцены"}
		m.workers[int(id)] = true
	# Пороги по профилю behavior × 4 + resources.
	m.masks = []
	m.remote = []
	m.eligible = []
	for b in 4:
		for r in 4:
			m.masks.append(int(floorf(data.compliance[b] * data.masks.capability[r] * TWO32)))
			m.remote.append(int(floorf(data.compliance[b] * TWO32)))
			m.eligible.append(int(floorf(data.remote.eligible[r] * TWO32)))
	if data.has("cordon"):
		var c: Dictionary = data.cordon
		m.cordon = {"pass": int(floorf(c["pass"] * TWO32)), "service_s": int(c.service_s), "patience_s": int(c.patience_h * 3600),
				"post_prepare": int(c.post_prepare_h * 3600), "area": c.area_m2, "max_zones": int(c.max_zones),
				"max_posts": int(c.max_posts), "intro": c.intro.map(milli), "daily": c.daily.map(milli), "new_post": milli.call(c.new_post)}
		m.prepare.cordon = int(c.prepare_h * 3600)
	var previous := 0
	for c in data.decrees:
		var t := int(c.time_s)
		if t < previous or t % INTERVAL != 0:
			return {"error": "measures.decrees: времена не убывают и кратны %d с" % INTERVAL}
		previous = t
		if c.measure == "cordon" and m.has("cordon"):
			var command := _cordon_command(c, m.cordon, scene)
			if command.has("error"):
				return command
			m.commands.append(command)
			continue
		if not MEASURES.has(c.measure) or not ["issue", "repeal"].has(c.action):
			return {"error": "measures.decrees: неизвестная мера или действие"}
		var places: Array = c.get("places", [])
		if (c.measure == "masks" and c.action == "issue") != (not places.is_empty()) or places.any(func(p): return not PLACES.has(p)):
			return {"error": "measures.decrees: места — только у введения масок"}
		m.commands.append({"time": t, "measure": c.measure, "issue": c.action == "issue", "places": places,
				"decree": int(c.get("decree", -1))})
	return m


# Команда кордона: ввести зону с постами на рёбрах, снять указ, добавить или снять пост.
static func _cordon_command(c: Dictionary, rules: Dictionary, scene: Dictionary) -> Dictionary:
	var command := {"time": int(c.time_s), "measure": "cordon", "action": c.action, "issue": c.action == "issue"}
	match c.action:
		"issue":
			command.polygon = CordonPlanner.hull(c.polygon)
			command.posts = c.posts.map(func(e): return int(e))
			var size := CordonPlanner.area(command.polygon) if command.polygon.size() > 2 else 0.0
			if command.polygon.size() > 16 or size < rules.area[0] or size > rules.area[1]:
				return {"error": "measures.decrees: зона — до 16 вершин, площадь в %s м²" % [rules.area]}
			if command.posts.is_empty() or command.posts.size() > rules.max_posts \
					or command.posts.any(func(e): return Cordon.crossing(scene, command.polygon, e).is_empty()):
				return {"error": "measures.decrees: посты — на двусторонних улицах через границу"}
		"repeal":
			command.decree = int(c.decree)
		"add_post":
			command.decree = int(c.decree)
			command.edge = int(c.edge)
			command.crosses = func(polygon): return not Cordon.crossing(scene, polygon, int(c.edge)).is_empty()
		"remove_post":
			command.decree = int(c.decree)
			command.post = int(c.post)
		_:
			return {"error": "measures.decrees: неизвестное действие кордона"}
	return command


# Есть ли общая точка у двух выпуклых зон: разделяющая прямая проходит по стороне одной из них.
static func _overlap(a: Array, b: Array) -> bool:
	for pair in [[a, b], [b, a]]:
		for i in pair[0].size():
			if pair[1].all(func(p): return CordonPlanner._turn(pair[0][i - 1], pair[0][i], p) < 0.0):
				return false
	return true


static func _keys(d: Variant, expected: Array, where: String) -> String:
	if typeof(d) != TYPE_DICTIONARY:
		return "%s: нужен объект" % where
	var known: Array = d.keys()
	var wanted := expected.duplicate()
	known.sort()
	wanted.sort()
	return "" if known == wanted else "%s: поля %s" % [where, wanted]


# Множитель усталости: days — суток действия, накопленных к этому времени.
static func fatigue(m: Dictionary, days: int) -> int:
	return maxi(m.floor, FULL - m.per_day * maxi(0, days - m.grace))


# Доход суток: доля потерянных часов в миллионных, умноженная на коэффициент, уменьшает его до нуля.
static func _income(m: Dictionary, work: Array) -> int:
	if work[1] == 0:
		return m.income
	var share: int = mini(work[0], work[1]) * 1000000 / work[1]
	return m.income - mini(m.income, m.income * share / 1000000 * m.loss / 1000)


# Дальше этого числа суток усталость не растёт, поэтому отдых помогает сразу.
static func _tired_cap(m: Dictionary) -> int:
	return m.grace + (ceili(float(FULL - m.floor) / m.per_day) if m.per_day > 0 else 0)


# Содержание указа за сутки, начинающиеся в t.
static func _daily(m: Dictionary, name: String, decree: Dictionary, t: int) -> int:
	if decree.has("polygon"):
		return m.cordon.daily[0] + m.cordon.daily[1] * _working(decree, t).size()
	return m.daily[name] * _parts(decree)


static func _working(decree: Dictionary, t: int) -> Array:
	return decree.posts.filter(func(p): return p.from <= maxi(t, decree.from) and t < p.to)


# Меры, которые действуют или готовятся: маски, удалённая работа, затем кордоны по номеру указа.
static func _names(active: Dictionary, pending: Dictionary) -> Array:
	var zones := (active.keys() + pending.keys()).filter(func(x): return x is int)
	zones.sort()
	return MEASURES + zones


static func _title(name: Variant) -> String:
	return "cordon" if name is int else name


# Указ стоит за каждый вид мест, удалённая работа — один раз.
static func _parts(decree: Dictionary) -> int:
	return maxi(1, decree.places.size())


# Ход мер до duration_s. changes — [время, мера, места, {соблюдающий: true}] при каждом изменении; пустые места и
# состав — мера не действует. log — [время, событие, номер указа, мера, остаток денег]. work — полночь → [потеряно,
# запланировано] секунд работы за закончившиеся сутки; bankrupt — первая полночь с остатком меньше нуля.
static func run(m: Dictionary, seed: int, profiles: Array, duration_s: int, work := {}) -> Dictionary:
	var key := Philox.stream_key(seed, STREAM_MEASURES)
	var key_estimate := Philox.stream_key(seed, STREAM_ESTIMATE)
	var money: int = m.money
	var active := {}    # мера → указ
	var pending := {}
	var ending := {}    # мера → true: отмена в ближайшую полночь
	var days := {"masks": 0, "remote": 0}
	var out := {"log": [], "budget": [], "changes": [], "estimates": [], "bankrupt": NEVER}
	var last := {"masks": [[], {}], "remote": [[], {}]}
	var issued := 0
	var zones := []     # указы кордонов, вступавшие в силу

	var draws := {"masks": [], "remote": []}   # личное число жителя у каждой меры
	for id in profiles.size():
		draws.masks.append(Philox.draw(key, id, Draw.MASKS, 0, 0))
		draws.remote.append(Philox.draw(key, id, Draw.REMOTE, 0, 0))
	var eligible := {}
	for id in m.workers:
		if Philox.draw(key, id, Draw.ELIGIBLE, 0, 0) < m.eligible[profiles[id]]:
			eligible[id] = true
	var obey := func(name: String, id: int) -> bool:
		if name == "remote" and not eligible.has(id):
			return false
		return draws[name][id] < int(m[name][profiles[id]]) * fatigue(m, days[name]) / FULL

	for t in range(0, duration_s, INTERVAL):
		for c in m.commands:
			if c.time != t:
				continue
			if c.measure == "cordon":
				var spent := _cordon(m, c, t, issued, money, active, pending, ending, out.log)
				money -= spent
				issued += int(c.issue)
				continue
			var name: String = c.measure
			if not c.issue:
				# Без номера отменяется вся мера: и действующий указ, и готовящийся.
				if pending.has(name) and c.decree in [-1, pending[name].index]:
					out.log.append([t, "withdrawn", pending[name].index, name, money])
					pending.erase(name)
				if active.has(name) and c.decree in [-1, active[name].index]:
					ending[name] = true
				continue
			var decree := {"index": issued, "places": c.places, "from": t + int(m.prepare[name])}
			issued += 1
			if name == "remote":
				decree.from = (decree.from + DAY - 1) / DAY * DAY
			var price: int = m.intro[name] * _parts(decree)
			if price > money:
				out.log.append([t, "rejected", decree.index, name, money])
				continue
			if pending.has(name):
				out.log.append([t, "withdrawn", pending[name].index, name, money])
			money -= price
			pending[name] = decree
			out.log.append([t, "issued", decree.index, name, money])

		var midnight: bool = t > 0 and t % DAY == 0
		if midnight:
			var before := active.duplicate()
			for name in _names(active, {}):
				if ending.has(name):
					out.log.append([t, "repealed", active[name].index, _title(name), money])
					active[name].to = t
					active.erase(name)
			ending.clear()
			var income := _income(m, work.get(t, [0, 0]))
			money += income
			var spent := 0
			for name in _names(active, pending):
				var entering: bool = pending.has(name) and pending[name].from == t
				if entering or active.has(name):
					spent += _daily(m, _title(name), pending[name] if entering else active[name], t)
			money -= spent
			out.budget.append([t, income, spent, money])
			if money < 0:
				out.bankrupt = mini(out.bankrupt, t)
			for name in MEASURES:
				days[name] = mini(days[name] + 1, _tired_cap(m)) if before.has(name) else maxi(days[name] - 1, 0)

		for name in pending.keys().filter(func(x): return x is int and pending[x].from == t):
			active[name] = pending[name]
			pending.erase(name)
			zones.append(active[name])
			out.log.append([t, "in_force", name, "cordon", money])
		for name in MEASURES:
			var enters: bool = pending.has(name) and pending[name].from == t
			if not enters and not midnight:   # состав меняется только в полночь и при вступлении
				continue
			if enters:
				active[name] = pending[name]
				pending.erase(name)
				ending.erase(name)
				out.log.append([t, "in_force", active[name].index, name, money])
			var who := {}
			if active.has(name):
				for id in profiles.size():
					if obey.call(name, id):
						who[id] = true
			var now := [active[name].places if active.has(name) else [], who]
			if now != last[name]:
				last[name] = now
				out.changes.append([t, name] + now)
			if midnight and active.has(name):
				var asked := 0
				var yes := 0
				for k in m.sample:
					var id: int = Philox.below(key_estimate, t / DAY, k, MEASURES.find(name), 0, profiles.size())[0]
					if name == "masks" or eligible.has(id):
						asked += 1
						yes += int(who.has(id))
				out.estimates.append([t, name, yes, asked])
	if m.has("cordon"):
		out.cordon = {"rules": {"service_s": m.cordon.service_s, "patience_s": m.cordon.patience_s, "passes": {}}, "zones": [], "posts": []}
		for id in m.workers:
			if Philox.draw(key, id, Draw.PASS, 0, 0) < m.cordon["pass"]:
				out.cordon.rules.passes[id] = true
		for z in zones:
			for p in z.posts:
				out.cordon.posts.append({"zone": out.cordon.zones.size(), "edge": p.edge, "from": p.from, "to": p.to})
			out.cordon.zones.append({"polygon": z.polygon, "from": z.from, "to": z.to})
	return out


# Команда кордона на границе t; возвращает потраченные деньги. Ключ указа в active и pending — его номер.
static func _cordon(m: Dictionary, c: Dictionary, t: int, issued: int, money: int, active: Dictionary, pending: Dictionary,
		ending: Dictionary, log: Array) -> int:
	if c.issue:
		var price: int = m.cordon.intro[0] + m.cordon.intro[1] * c.posts.size()
		var others := (active.keys().filter(func(x): return not ending.has(x)) + pending.keys()).filter(func(x): return x is int)
		if others.size() >= m.cordon.max_zones or others.any(func(x):
				return _overlap(c.polygon, (active[x] if active.has(x) else pending[x]).polygon)):
			log.append([t, "refused", issued, "cordon", money])
			return 0
		if price > money:
			log.append([t, "rejected", issued, "cordon", money])
			return 0
		var from: int = (t + int(m.prepare.cordon) + DAY - 1) / DAY * DAY
		pending[issued] = {"index": issued, "places": [], "from": from, "to": NEVER, "polygon": c.polygon,
				"posts": c.posts.map(func(e): return {"edge": e, "from": from, "to": NEVER})}
		log.append([t, "issued", issued, "cordon", money - price])
		return price
	var name: int = c.decree
	if not active.has(name) and not pending.has(name):
		log.append([t, "refused", name, "cordon", money])
		return 0
	var decree: Dictionary = active[name] if active.has(name) else pending[name]
	match c.action:
		"repeal":
			if active.has(name):
				ending[name] = true
			else:
				pending.erase(name)
				log.append([t, "withdrawn", name, "cordon", money])
		"add_post":
			var standing: Array = decree.posts.filter(func(p): return p.to == NEVER)
			if standing.size() >= m.cordon.max_posts or standing.any(func(p): return p.edge == c.edge) \
					or not c.crosses.call(decree.polygon):
				log.append([t, "refused", name, "cordon", money])
			elif m.cordon.new_post > money:
				log.append([t, "rejected", name, "cordon", money])
			else:
				decree.posts.append({"edge": c.edge, "from": maxi(decree.from, t + m.cordon.post_prepare), "to": NEVER})
				log.append([t, "post_added", name, "cordon", money - m.cordon.new_post])
				return m.cordon.new_post
		"remove_post":  # последний работающий пост остаётся
			var working := _working(decree, t)
			if c.post >= decree.posts.size() or decree.posts[c.post].to != NEVER or working == [decree.posts[c.post]]:
				log.append([t, "refused", name, "cordon", money])
			else:
				decree.posts[c.post].to = t
				log.append([t, "post_removed", name, "cordon", money])
	return 0


# Работает ли житель из дома в секунду t.
static func works_home(course: Dictionary, id: int, t: int) -> bool:
	var home := false
	for x in course.get("changes", []):
		if x[1] == "remote" and x[0] <= t:
			home = x[3].has(id)
	return home
