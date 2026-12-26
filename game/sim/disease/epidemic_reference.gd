extends RefCounted

# Эталон заражения в настоящих поездках (#113): поездки малой сцены считает эталон движения (#39), из
# его журнала получаются присутствия — дома с семьёй, на месте с коллективом, в вагоне рейса, — а
# заражения и течение считает эталон #111. Болезнь меняет поездки (#114), поэтому расчёт повторяется с
# решениями по стадиям прошлого прохода, пока проходы не совпадут: решение зависит только от прошлого,
# и каждый проход верен дальше предыдущего. Формат сцены — tests/scenarios/README.md.

const MobilityScene := preload("res://sim/mobility/mobility_scene.gd")
const Mobility := preload("res://sim/mobility/mobility_reference.gd")
const DiseaseScene := preload("res://sim/disease/disease_scene.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")
const Philox := preload("res://sim/core/philox.gd")

const DAY := 86400
const CONTEXTS := ["household", "collective", "visit", "ride"]
const OWN_KEYS := ["mobility_scene", "household_sizes", "collectives", "stay_home", "behavior", "resources"]
const STREAM_BEHAVIOR := 7
const MAX_ROUNDS := 100


# Сцена с раскрытыми присутствиями: {"scene", "places", "stays", "skipped", "departures", "rounds"} или {"error"}. places[группа] —
# ["household", семья], ["collective", коллектив] или ["ride", сутки, номер рейса, вагон].
static func load_file(path: String) -> Dictionary:
	var data: Variant = JSON.parse_string(FileAccess.get_file_as_string(path))
	if typeof(data) != TYPE_DICTIONARY:
		return {"error": "не удалось прочитать %s" % path}
	for key in OWN_KEYS:
		if not data.has(key):
			return {"error": "сцена: нет поля %s" % key}
	var moving := MobilityScene.load_file(path.get_base_dir().get_base_dir().path_join(data.mobility_scene).path_join("scene.json"))
	if moving.has("error"):
		return moving
	var disease_data: Dictionary = data.duplicate()
	for key in OWN_KEYS:
		disease_data.erase(key)
	disease_data.groups = []
	disease_data.presences = []
	var loaded := DiseaseScene.parse(disease_data)
	if loaded.has("error"):
		return loaded
	var scene: Dictionary = loaded.scene
	for name in CONTEXTS:
		if not scene.contexts.has(name):
			return {"error": "contexts: нет вида %s" % name}
	var n: int = moving.scene.residents.size()
	if scene.persons.size() != n:
		return {"error": "persons: %d вместо %d жителей сцены движения" % [scene.persons.size(), n]}

	# Члены семьи идут подряд по ID, как в ядре; коллектив — список ID.
	var household := []
	var home_group := {}
	for size in data.household_sizes:
		for i in int(size):
			household.append(home_group.size())
		home_group[home_group.size()] = true
	if household.size() != n:
		return {"error": "household_sizes: сумма не равна числу жителей"}
	var places := []
	for h in home_group.size():
		scene.groups.append("household")
		places.append(["household", h])
	var collective := []
	collective.resize(n)
	collective.fill(-1)
	for c in data.collectives.size():
		for id in data.collectives[c]:
			if collective[int(id)] >= 0:
				return {"error": "collectives: житель %d дважды" % id}
			collective[int(id)] = places.size()
		scene.groups.append("collective")
		places.append(["collective", c])

	var stays := _stay_home(data, scene.seed, n)
	if stays.has("error"):
		return stays
	moving.scene.duration_s = scene.duration_s
	moving.scene.checkpoints_s = []
	var standing: int = places.size()
	var transitions := []
	for round in MAX_ROUNDS:
		var history := []
		for id in n:
			history.append([])
		for x in transitions:
			history[x[1]].append([x[0], x[3]])
		var skipped := []
		var out := Mobility.run_scene(moving.scene, [], false, func(id: int, which: int, t: int) -> int:
			var decision := _decide(history[id], stays.home[id], which, t)
			if decision != Mobility.GO:
				skipped.append([t, id, which])
			return decision)
		if not out.violations.is_empty():
			return {"error": "движение: %s" % [out.violations]}
		places.resize(standing)
		scene.groups.resize(standing)
		for id in n:
			scene.presences[id].clear()
		_fill_presences(scene, places, out.log, household, collective)
		var next: Array = Disease.run_scene(scene).transitions
		if round > 0 and next == transitions:
			var departures := []
			departures.resize(n)
			departures.fill(0)
			for x in out.log:
				if x[2] == "depart":
					departures[x[1]] += 1
			skipped.sort()
			return {"scene": scene, "places": places, "stays": stays.home, "skipped": skipped,
					"departures": departures, "rounds": round + 1}
		transitions = next
	return {"error": "проходы не сошлись"}


# Останется ли житель дома при симптомах: один розыгрыш на всю болезнь, счётчик (житель, 0, 0, 0).
static func _stay_home(data: Dictionary, seed: int, n: int) -> Dictionary:
	var p: Variant = data.stay_home
	if typeof(p) != TYPE_DICTIONARY or p.keys() != ["behavior", "resources"]:
		return {"error": "stay_home: нужны behavior и resources"}
	for name in ["behavior", "resources"]:
		if p[name].size() != 4 or p[name].any(func(x): return x < 0.0 or x > 1.0):
			return {"error": "stay_home.%s: четыре вероятности" % name}
		if data[name].size() != n or data[name].any(func(x): return x != int(x) or x < 0 or x > 3):
			return {"error": "%s: код 0–3 каждого жителя" % name}
	var key := Philox.stream_key(seed, STREAM_BEHAVIOR)
	var home := []
	for id in n:
		var chance: float = p.behavior[int(data.behavior[id])] * p.resources[int(data.resources[id])]
		home.append(Philox.draw(key, id, 0, 0, 0) < int(floorf(chance * 4294967296.0)))
	return {"home": home}


# Поездка начинается в секунду t; стадия действует с секунды перехода.
static func _decide(history: Array, stays_home: bool, which: int, t: int) -> int:
	var stage := "S"
	for x in history:
		if x[0] <= t:
			stage = x[1]
	if stage == "D":
		return Mobility.NEVER
	if which == Mobility.OUTBOUND and (stage == "V" or (stage == "Is" and stays_home)):
		return Mobility.SKIP
	return Mobility.GO


# Журнал движения → [вход, выход, группа] каждого жителя. Присутствие нулевой длины риска не даёт.
static func _fill_presences(scene: Dictionary, places: Array, log: Array, household: Array, collective: Array) -> void:
	var n: int = household.size()
	var open := []      # на жителя [время входа, группа] или []
	var back := []      # последняя поездка — обратная
	for id in n:
		open.append([0, household[id]])
		back.append(false)
	var rides := {}
	var leave := func(id: int, t: int) -> void:
		if not open[id].is_empty() and open[id][0] < t:
			scene.presences[id].append([open[id][0], t, open[id][1]])
		open[id] = []
	var stand := func(id: int, t: int, at_home: bool, outside: bool) -> void:
		var group: int = household[id] if at_home else (-1 if outside else collective[id])
		open[id] = [t, group] if group >= 0 else []
	var gone := []
	gone.resize(n)
	gone.fill(false)
	for x in log:
		var id: int = x[1]
		match x[2]:
			"depart":
				leave.call(id, x[0])
				back[id] = x[4] == Mobility.BACK
			"arrive":
				gone[id] = x[3] == Mobility.OUTSIDE
				stand.call(id, x[0], x[3] == Mobility.HOME, gone[id])
			"returned":
				stand.call(id, x[0], not back[id], gone[id])
			"board":
				var key := [x[3], x[4], x[5]]
				if not rides.has(key):
					rides[key] = places.size()
					places.append(["ride"] + key)
					scene.groups.append("ride")
				open[id] = [x[0], rides[key]]
			"alight":
				leave.call(id, x[0])
	for id in n:
		leave.call(id, scene.duration_s)


static func run_scene(loaded: Dictionary) -> Dictionary:
	var out := Disease.run_scene(loaded.scene)
	for x in out.infections:
		x[2] = loaded.places[x[2]] if x[2] >= 0 else []
	out.skipped = loaded.skipped
	out.departures = loaded.departures
	return out
