extends RefCounted

# Эталон указов мэра (#140, docs/measures.md) для сверки ядра: подготовка, вступление и отмена указов, деньги,
# усталость и соблюдение каждого жителя, оценка для мэра. Команды заданы сценой, поэтому весь ход мер
# известен до расчёта болезни. Действие масок считает disease_reference.gd, удалённой работы —
# epidemic_reference.gd. Ядро не вызывается. Формат — tests/scenarios/README.md.

const Philox := preload("res://sim/core/philox.gd")

const DAY := 86400
const INTERVAL := 300
const TWO32 := 4294967296.0
const STREAM_MEASURES := 10
const STREAM_ESTIMATE := 11
const MEASURES := ["masks", "remote"]
const PLACES := ["collective", "visit", "ride"]
const KEYS := ["compliance", "fatigue", "masks", "remote", "budget", "estimate_sample", "decrees"]
const FULL := 10000  # усталость — в 1/10 000
enum Draw { MASKS, REMOTE, ELIGIBLE }


# Параметры сцены в целых: пороги ⌊P·2³²⌋, доли масок в 1/1024, деньги в 1/1000 суточной единицы.
static func parse(data: Variant, residents: int) -> Dictionary:
	if typeof(data) != TYPE_DICTIONARY:
		return {"error": "measures: нужен объект"}
	var wrong := _keys(data, KEYS, "measures")
	for x in [["fatigue", ["grace_days", "per_day", "floor"]], ["masks", ["capability", "source_factor", "receiver_factor", "prepare_h"]],
			["remote", ["workers", "eligible", "prepare_h"]], ["budget", ["start", "income", "masks", "remote"]]]:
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
		"workers": {}, "money": milli.call(data.budget.start), "income": milli.call(data.budget.income),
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
	var previous := 0
	for c in data.decrees:
		var t := int(c.time_s)
		if t < previous or t % INTERVAL != 0:
			return {"error": "measures.decrees: времена не убывают и кратны %d с" % INTERVAL}
		previous = t
		if not MEASURES.has(c.measure) or not ["issue", "repeal"].has(c.action):
			return {"error": "measures.decrees: неизвестная мера или действие"}
		var places: Array = c.get("places", [])
		if (c.measure == "masks" and c.action == "issue") != (not places.is_empty()) or places.any(func(p): return not PLACES.has(p)):
			return {"error": "measures.decrees: места — только у введения масок"}
		m.commands.append({"time": t, "measure": c.measure, "issue": c.action == "issue", "places": places})
	return m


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


# Дальше этого числа суток усталость не растёт, поэтому отдых помогает сразу.
static func _tired_cap(m: Dictionary) -> int:
	return m.grace + (ceili(float(FULL - m.floor) / m.per_day) if m.per_day > 0 else 0)


# Указ стоит за каждый вид мест, удалённая работа — один раз.
static func _parts(decree: Dictionary) -> int:
	return maxi(1, decree.places.size())


# Ход мер до duration_s. changes — [время, мера, места, {соблюдающий: true}] при каждом изменении; пустые места и
# состав — мера не действует. log — [время, событие, номер указа, мера, остаток денег].
static func run(m: Dictionary, seed: int, profiles: Array, duration_s: int) -> Dictionary:
	var key := Philox.stream_key(seed, STREAM_MEASURES)
	var key_estimate := Philox.stream_key(seed, STREAM_ESTIMATE)
	var money: int = m.money
	var active := {}    # мера → указ
	var pending := {}
	var ending := {}    # мера → true: отмена в ближайшую полночь
	var days := {"masks": 0, "remote": 0}
	var out := {"log": [], "budget": [], "changes": [], "estimates": []}
	var last := {"masks": [[], {}], "remote": [[], {}]}
	var issued := 0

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
			var name: String = c.measure
			if not c.issue:
				if pending.has(name):
					out.log.append([t, "withdrawn", pending[name].index, name, money])
					pending.erase(name)
				if active.has(name):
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
			for name in MEASURES:
				if ending.has(name):
					out.log.append([t, "repealed", active[name].index, name, money])
					active.erase(name)
			ending.clear()
			money += m.income
			var spent := 0
			while true:
				spent = 0
				var newest := ""   # изданный последним среди действующих и вступающих
				var index := -1
				for name in MEASURES:
					var entering: bool = pending.has(name) and pending[name].from == t
					if not entering and not active.has(name):
						continue
					var decree: Dictionary = pending[name] if entering else active[name]
					spent += m.daily[name] * _parts(decree)
					if decree.index > index:
						index = decree.index
						newest = name
				if spent <= money:
					break
				out.log.append([t, "no_money", index, newest, money])
				(pending if pending.has(newest) and pending[newest].index == index else active).erase(newest)
			money -= spent
			out.budget.append([t, m.income, spent, money])
			for name in MEASURES:
				days[name] = mini(days[name] + 1, _tired_cap(m)) if before.has(name) else maxi(days[name] - 1, 0)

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
	return out


# Работает ли житель из дома в секунду t.
static func works_home(course: Dictionary, id: int, t: int) -> bool:
	var home := false
	for x in course.get("changes", []):
		if x[1] == "remote" and x[0] <= t:
			home = x[3].has(id)
	return home
