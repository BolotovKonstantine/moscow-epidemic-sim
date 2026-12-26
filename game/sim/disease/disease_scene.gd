extends RefCounted

# Сцена эталона заражения (#111): JSON со схемой версии SCHEMA_VERSION, формат —
# tests/scenarios/README.md. Загрузка проверяет состав полей, типы, диапазоны и ссылки, раскрывает
# присутствия по дням и переводит доли и ставки в целые. Ошибка — текст в "error", без падения.

const SCHEMA_VERSION := 1
const DAY := 86400
const MAX_DAYS := 366
const TWO32 := 4294967296.0
const UNIT := 1024          # относительная заразность и восприимчивость — в 1/1024
const MAX_FACTOR := 4.0
const MAX_RATE_PER_H := 10.0
const QUANTILES := 11       # квантили 0, 10, …, 100 %

const TOP_KEYS := ["schema_version", "name", "seed", "days", "sweep_s", "checkpoints_s", "contexts",
		"infectiousness", "durations_h", "health", "persons", "groups", "presences", "initial"]
const SOURCES := ["Ip", "Ia", "Is", "V"]
const DURATIONS := ["latent", "presymptomatic", "asymptomatic", "symptomatic", "to_severe", "severe"]
const HEALTH_KEYS := ["susceptibility", "p_symptomatic", "p_severe", "p_death"]
const PRESENCE_KEYS := ["person", "group", "from_s", "to_s", "first_day", "last_day"]


static func load_file(path: String) -> Dictionary:
	var text := FileAccess.get_file_as_string(path)
	if text.is_empty():
		return {"error": "не удалось прочитать %s" % path}
	var json := JSON.new()
	if json.parse(text) != OK:
		return {"error": "%s: JSON, строка %d: %s" % [path, json.get_error_line(), json.get_error_message()]}
	return parse(json.data)


static func parse(data: Variant) -> Dictionary:
	var v := _Validator.new()
	var scene := v.scene(data)
	if v.error != "":
		return {"error": v.error}
	return {"scene": scene}


class _Validator:
	var error := ""

	func fail(message: String) -> void:
		if error == "":
			error = message

	func keys(d: Variant, expected: Array, where: String) -> bool:
		if typeof(d) != TYPE_DICTIONARY:
			fail("%s: нужен объект" % where)
			return false
		for k in d:
			if not expected.has(k):
				fail("%s: неизвестное поле %s" % [where, k])
				return false
		for k in expected:
			if not d.has(k):
				fail("%s: нет поля %s" % [where, k])
				return false
		return true

	func list(value: Variant, where: String) -> Array:
		if typeof(value) != TYPE_ARRAY:
			fail("%s: нужен массив" % where)
			return []
		return value

	func number(value: Variant, lo: float, hi: float, where: String) -> float:
		if typeof(value) != TYPE_INT and typeof(value) != TYPE_FLOAT:
			fail("%s: нужно число" % where)
			return lo
		var x := float(value)
		if is_nan(x) or x < lo or x > hi:
			fail("%s вне [%s, %s]" % [where, lo, hi])
			return lo
		return x

	func whole(value: Variant, lo: int, hi: int, where: String) -> int:
		var x := number(value, lo, hi, where)
		if x != floorf(x):
			fail("%s: нужно целое" % where)
			return lo
		return int(x)

	func text(value: Variant, where: String) -> String:
		if typeof(value) != TYPE_STRING or value == "":
			fail("%s: нужна непустая строка" % where)
			return ""
		return value

	func scene(data: Variant) -> Dictionary:
		if not keys(data, TOP_KEYS, "сцена"):
			return {}
		if whole(data.schema_version, 0, 1 << 30, "schema_version") != SCHEMA_VERSION:
			fail("schema_version: поддерживается только %d" % SCHEMA_VERSION)
			return {}
		var s := {"name": text(data.name, "name"), "seed": whole(data.seed, 0, 1 << 53, "seed")}
		var duration := whole(data.days, 1, MAX_DAYS, "days") * DAY
		s.duration_s = duration
		s.sweep_s = whole(data.sweep_s, 60, DAY, "sweep_s")
		if error == "" and DAY % s.sweep_s != 0:
			fail("sweep_s: должен делить сутки")
		if error != "":
			return {}
		s.checkpoints_s = []
		var previous := -1
		for value in list(data.checkpoints_s, "checkpoints_s"):
			var t := whole(value, 0, duration, "checkpoints_s")
			if t <= previous or t % s.sweep_s != 0:
				fail("checkpoints_s: времена строго возрастают и кратны sweep_s")
			previous = t
			s.checkpoints_s.append(t)

		# Условный риск × контактов в час → 2⁻³² единиц риска в секунду.
		s.contexts = {}
		if typeof(data.contexts) != TYPE_DICTIONARY:
			fail("contexts: нужен объект")
			return {}
		for name in data.contexts:
			var rate := number(data.contexts[name], 0.0, MAX_RATE_PER_H, "contexts.%s" % name)
			s.contexts[name] = int(floorf(rate / 3600.0 * TWO32 + 0.5))
		if not keys(data.infectiousness, SOURCES, "infectiousness"):
			return {}
		s.infectiousness = {}
		for stage in SOURCES:
			s.infectiousness[stage] = _factor(data.infectiousness[stage], "infectiousness.%s" % stage)
		if not keys(data.durations_h, DURATIONS, "durations_h"):
			return {}
		s.durations = {}
		for name in DURATIONS:
			s.durations[name] = _quantiles(data.durations_h[name], "durations_h.%s" % name)
		if error == "" and s.durations.latent[0] < s.sweep_s:
			fail("durations_h.latent: не короче sweep_s, иначе заражённый стал бы заразным до проверки")

		var health := []
		for h in list(data.health, "health"):
			if not keys(h, HEALTH_KEYS, "health"):
				return {}
			health.append({
				"susceptibility": _factor(h.susceptibility, "health.susceptibility"),
				"symptomatic": _threshold(h.p_symptomatic, "health.p_symptomatic"),
				"severe": _threshold(h.p_severe, "health.p_severe"),
				"death": _threshold(h.p_death, "health.p_death"),
			})
		s.persons = []
		for value in list(data.persons, "persons"):
			var level := whole(value, 0, health.size() - 1, "persons")
			if error != "":
				return {}
			s.persons.append(health[level])
		s.groups = []
		for name in list(data.groups, "groups"):
			if not s.contexts.has(name):
				fail("groups: неизвестный вид %s" % [name])
				return {}
			s.groups.append(name)
		_presences(data, s)
		s.initial = []
		var seen := {}
		for item in list(data.initial, "initial"):
			if not keys(item, ["person", "stage"], "initial"):
				return {}
			var id := whole(item.person, 0, s.persons.size() - 1, "initial.person")
			if item.stage != "E" and item.stage != "Ip":
				fail("initial.stage: E или Ip")
			if seen.has(id):
				fail("initial: житель %d указан дважды" % id)
			seen[id] = true
			s.initial.append([id, item.stage])
		return s if error == "" else {}

	func _factor(value: Variant, where: String) -> int:
		return int(floorf(number(value, 0.0, MAX_FACTOR, where) * UNIT + 0.5))

	# Порог вероятности docs/sim-core.md: событие наступает, если r < ⌊P·2³²⌋.
	func _threshold(value: Variant, where: String) -> int:
		return int(floorf(number(value, 0.0, 1.0, where) * TWO32))

	func _quantiles(value: Variant, where: String) -> Array:
		var out := []
		for hours in list(value, where):
			var t := int(floorf(number(hours, 0.0, 24.0 * MAX_DAYS, where) * 3600.0 + 0.5))
			if t < 1 or (not out.is_empty() and t < out[-1]):
				fail("%s: квантили положительны и не убывают" % where)
			out.append(t)
		if out.size() != QUANTILES:
			fail("%s: нужно %d квантилей" % [where, QUANTILES])
			out.resize(QUANTILES)
			out.fill(1)
		return out

	# Окно [from_s, to_s) каждых суток first_day..last_day; окно через полночь — to_s больше суток,
	# ночь перед началом сцены — first_day = -1. Всё обрезается сценой.
	func _presences(data: Dictionary, s: Dictionary) -> void:
		s.presences = []
		for id in s.persons.size():
			s.presences.append([])
		for item in list(data.presences, "presences"):
			if not keys(item, PRESENCE_KEYS, "presences"):
				return
			var id := whole(item.person, 0, s.persons.size() - 1, "presences.person")
			var group := whole(item.group, 0, s.groups.size() - 1, "presences.group")
			var from := whole(item.from_s, 0, DAY - 1, "presences.from_s")
			var to := whole(item.to_s, from + 1, from + DAY, "presences.to_s")
			var first := whole(item.first_day, -1, MAX_DAYS, "presences.first_day")
			var last := whole(item.last_day, first, MAX_DAYS, "presences.last_day")
			if error != "":
				return
			for day in range(first, last + 1):
				var a := maxi(0, day * DAY + from)
				var b := mini(s.duration_s, day * DAY + to)
				if a < b:
					s.presences[id].append([a, b, group])
		for id in s.persons.size():
			s.presences[id].sort()
			for i in range(1, s.presences[id].size()):
				if s.presences[id][i][0] < s.presences[id][i - 1][1]:
					fail("presences: житель %d одновременно в двух группах" % id)
					return
