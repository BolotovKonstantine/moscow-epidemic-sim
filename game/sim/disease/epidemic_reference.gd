extends RefCounted

# Эталон заражения в настоящих поездках (#113): поездки малой сцены считает эталон движения (#39), из
# его журнала получаются присутствия — дома с семьёй, на месте с коллективом, в вагоне рейса, — а
# заражения и течение считает эталон #111. Болезнь меняет поездки (#114), поэтому расчёт повторяется с
# решениями по стадиям прошлого прохода, пока проходы не совпадут: решение зависит только от прошлого,
# и каждый проход верен дальше предыдущего. С объектом medicine так же повторяются запись к врачу, поездки
# на приём и изоляция (#116, medicine_reference.gd), койки и пребывания в больнице (#117). Объект measures — указы мэра (#140): маски меняют
# риск группы, удалённые работники не выезжают на работу. Формат сцены — tests/scenarios/README.md.

const MobilityScene := preload("res://sim/mobility/mobility_scene.gd")
const Mobility := preload("res://sim/mobility/mobility_reference.gd")
const DiseaseScene := preload("res://sim/disease/disease_scene.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")
const Medicine := preload("res://sim/disease/medicine_reference.gd")
const Measures := preload("res://sim/measures/measures_reference.gd")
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
	return load_data(data, path.get_base_dir())


# Та же сцена из прочитанного JSON; dir — её каталог, рядом лежит сцена движения.
static func load_data(data: Dictionary, dir: String) -> Dictionary:
	for key in OWN_KEYS:
		if not data.has(key):
			return {"error": "сцена: нет поля %s" % key}
	var moving := MobilityScene.load_file(dir.get_base_dir().path_join(data.mobility_scene).path_join("scene.json"))
	if moving.has("error"):
		return moving
	var disease_data: Dictionary = data.duplicate()
	disease_data.erase("medicine")
	disease_data.erase("measures")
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
	var medicine := {}
	var profiles := []
	for id in n:
		profiles.append(int(data.behavior[id]) * 4 + int(data.resources[id]))
	if data.has("medicine"):
		medicine = Medicine.parse(data.medicine, data.stay_home, moving.scene.buildings.size())
		if medicine.has("error"):
			return medicine
		Medicine.attach(medicine, moving.scene)
	var course := {}
	var measures := {}
	if data.has("measures"):
		measures = Measures.parse(data.measures, moving.scene)
		if measures.has("error"):
			return measures
		course = _course(measures, scene, moving.scene, profiles, {})
	moving.scene.duration_s = scene.duration_s
	moving.scene.checkpoints_s = []
	var standing: int = places.size()
	var transitions := []
	var care := Medicine.nothing()
	var mover = Mobility.new(moving.scene)
	for round in MAX_ROUNDS:
		var history := []
		for id in n:
			history.append([])
		for x in transitions:
			history[x[1]].append([x[0], x[3]])
		var skipped := []
		var remote := []
		var out := Mobility.run_scene(moving.scene, [], false, func(id: int, which: int, t: int) -> int:
			var decision := _decide(history[id], stays.home[id], which, t)
			if decision == Mobility.GO and which == Mobility.OUTBOUND and Medicine.keeps_home(care, id, t):
				decision = Mobility.SKIP
			if decision == Mobility.GO and which == Mobility.OUTBOUND and Measures.works_home(course, id, t):
				decision = Mobility.SKIP
				remote.append([t, id])
			if decision != Mobility.GO:
				skipped.append([t, id, which])
			return decision, care.errands, care.stays)
		if not out.violations.is_empty():
			return {"error": "движение: %s" % [out.violations]}
		places.resize(standing)
		scene.groups.resize(standing)
		for id in n:
			scene.presences[id].clear()
		_fill_presences(scene, places, out.log, household, collective)
		scene.admissions = care.admissions
		scene.hospital_factor = medicine.get("factor", 0)
		var next: Array = Disease.run_scene(scene).transitions
		var next_care := care
		if not medicine.is_empty():
			next_care = Medicine.run(medicine, mover, moving.scene, scene.seed, profiles, next, out.log)
		# Доход зависит от пропавших смен, а от него — хватит ли денег на указ: ход мер тоже повторяется.
		var again := false
		if not measures.is_empty():
			var work := _work({"workers": course.workers, "residents": moving.scene.residents, "trips": mover.plans, "scene": scene,
					"moves": out.log, "remote": remote, "skipped": skipped}, next)
			var redone := _course(measures, scene, moving.scene, profiles, work)
			again = redone.log != course.log or redone.budget != course.budget
			if redone.log.map(func(x): return x.slice(0, 4)) != course.log.map(func(x): return x.slice(0, 4)):
				mover = Mobility.new(moving.scene)
			course = redone
		if round > 0 and next == transitions and next_care == care and not again:
			var taken: int = out.log.filter(func(x): return x[2] == "hospital" or x[2] == "discharged").size()
			if taken != care.stays.reduce(func(sum, x): return sum + 1 + int(x.to_s >= 0), 0):
				return {"error": "движение не исполнило пребывания в больнице"}
			var departures := []
			departures.resize(n)
			departures.fill(0)
			for x in out.log:
				if x[2] == "depart":
					departures[x[1]] += 1
			skipped.sort()
			return {"scene": scene, "places": places, "stays": stays.home, "skipped": skipped,
					"departures": departures, "rounds": round + 1, "measures": course, "remote": remote, "workers": course.get("workers", []), "residents": moving.scene.residents, "trips": mover.plans, "medicine": medicine, "care": care, "moves": out.log}
		transitions = next
		care = next_care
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
	if which == Mobility.TO_CLINIC and stage != "Is":
		return Mobility.SKIP
	if which == Mobility.OUTBOUND and (stage == "V" or (stage == "Is" and stays_home)):
		return Mobility.SKIP
	return Mobility.GO


# Журнал движения → [вход, выход, группа] каждого жителя. Присутствие нулевой длины риска не даёт.
static func _fill_presences(scene: Dictionary, places: Array, log: Array, household: Array, collective: Array) -> void:
	var n: int = household.size()
	var open := []      # на жителя [время входа, группа] или []
	var last := []      # вид последней поездки
	for id in n:
		open.append([0, household[id]])
		last.append(Mobility.OUTBOUND)
	var found := {}     # вагоны и здания приёма
	var group_at := func(place: Array) -> int:
		if not found.has(place):
			found[place] = places.size()
			places.append(place)
			scene.groups.append(place[0])
		return found[place]
	var clinic := {}    # житель → здание приёма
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
				last[id] = x[4]
				if x[4] == Mobility.TO_CLINIC:
					clinic[id] = x[5]
			"arrive" when x[3] == Mobility.VISIT:
				open[id] = [x[0], group_at.call(["visit", clinic[id]])]
			"returned" when last[id] == Mobility.FROM_CLINIC:
				open[id] = [x[0], group_at.call(["visit", clinic[id]])]
			"arrive":
				gone[id] = x[3] == Mobility.OUTSIDE
				stand.call(id, x[0], x[3] == Mobility.HOME, gone[id])
			"returned":
				stand.call(id, x[0], last[id] != Mobility.BACK, gone[id])
			"hospital":  # в больнице групп заражения нет
				leave.call(id, x[0])
			"discharged":
				stand.call(id, x[0], true, false)
			"board":
				open[id] = [x[0], group_at.call(["ride", x[3], x[4], x[5]])]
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
	if not loaded.measures.is_empty():
		out.decrees = loaded.measures.log
		out.budget = loaded.measures.budget
		out.compliance = loaded.measures.changes.map(func(x):
			var who: Array = x[3].keys()
			who.sort()
			return [x[0], x[1], x[2], who])
		out.estimates = loaded.measures.estimates
		loaded.remote.sort()
		out.remote = loaded.remote
		out.absent = _absent(loaded, out.transitions)
		var work := _work(loaded, out.transitions)
		var days := work.keys()
		days.sort()
		out.work = days.map(func(t): return [t] + work[t])
		if loaded.measures.has("cordon"):
			out.cordon = loaded.moves.filter(func(x): return x[2] in ["denied", "free", "post_queue", "post_pass", "post_cancel"])
	if not loaded.medicine.is_empty():
		out.medicine = loaded.care.log
		if loaded.medicine.has("hospitals"):
			out.hospital = loaded.care.hospital_log
		if loaded.medicine.has("report_delay"):
			out.reports = Medicine.reports(loaded.medicine, loaded.care, out.transitions, loaded.scene.duration_s)
	return out


# Указы и деньги при известных потерях работы; маски и кордоны переносятся в сцены болезни и движения.
static func _course(measures: Dictionary, scene: Dictionary, moving: Dictionary, profiles: Array, work: Dictionary) -> Dictionary:
	var course := Measures.run(measures, scene.seed, profiles, scene.duration_s, work)
	scene.masks = {"source": measures.source, "receiver": measures.receiver,
			"changes": course.changes.filter(func(x): return x[1] == "masks").map(func(x): return [x[0], x[2], x[3]])}
	course.workers = measures.workers.keys()
	if course.has("cordon"):
		moving.cordon = course.cordon
	return course


# Пропавшие смены работников (#146): [сутки прибытия, житель, причина illness | remote | cordon].
static func _absent(loaded: Dictionary, transitions: Array) -> Array:
	var out := _shifts(loaded, transitions).filter(func(x): return x[2] != "").map(func(x): return x.slice(0, 3))
	out.sort()
	return out


# Полночь → [потеряно, запланировано] секунд за закончившиеся сутки. Начатая смена считается в сутки выезда, пропавшая —
# в сутки, когда она пропала; смена из дома теряет пятую часть. Как в ядре, потери суток складываются по причинам.
static func _work(loaded: Dictionary, transitions: Array) -> Dictionary:
	var days := {}
	for x in _shifts(loaded, transitions):
		var r: Dictionary = loaded.residents[x[1]]
		var length: int = r.leave_at_s + (DAY if r.leave_at_s < r.arrive_by_s else 0) - r.arrive_by_s
		for part in [["planned", x[3]], [x[2], x[4]]]:
			var day: Dictionary = days.get_or_add((int(part[1]) / DAY + 1) * DAY, {})
			day[part[0]] = day.get(part[0], 0) + length
	var out := {}
	for t in days:
		var day: Dictionary = days[t]
		out[t] = [day.get("illness", 0) + day.get("remote", 0) / 5 + day.get("cordon", 0), day.get("planned", 0)]
	return out


# Смены работников: [сутки прибытия, житель, причина или "" — вышел, когда запланирована, когда пропала]. Каждая смена
# ищет себе выезд за сутки до начала работы; если его нет, причину дают отказы, а без отказа — где был житель.
static func _shifts(loaded: Dictionary, transitions: Array) -> Array:
	var out := []
	var died := {}
	for x in transitions:
		if x[3] == "D":
			died[x[1]] = x[0]
	for id in loaded.workers:
		var moves: Array = loaded.moves.filter(func(x): return x[1] == id)
		var r: Dictionary = loaded.residents[id]
		var day := 0
		while true:
			var begin: int = day * DAY + r.arrive_by_s
			var time: int = begin - loaded.trips[id][Mobility.OUTBOUND].time_s
			day += 1
			if time >= loaded.scene.duration_s:
				break
			if time < 0 or time >= died.get(id, time + 1):
				continue
			var mine := func(x: Array) -> bool: return x[0] > begin - DAY and x[0] <= begin
			var cause := ""
			var at_work := false
			var going := false      # последняя поездка — на работу этой смены
			var started := false
			var planned := time
			var missed := time
			for x in moves:
				if x[0] <= time and x[2] == "arrive":
					at_work = x[3] in [Mobility.PLACE, Mobility.OUTSIDE]
				if x[2] == "depart":
					going = x[4] == Mobility.OUTBOUND and mine.call(x)
					started = started or going
					planned = x[0] if going else planned
				elif x[2] == "post_cancel" and going:
					cause = "cordon"
					missed = x[0]
			if not started:
				if loaded.remote.has([time, id]) or loaded.remote.any(func(x): return x[1] == id and mine.call(x)):
					cause = "remote"
				elif loaded.skipped.any(func(x): return x[1] == id and x[2] == Mobility.OUTBOUND and mine.call(x)):
					cause = "illness"
				elif moves.any(func(x): return x[2] == "denied" and mine.call(x)):
					cause = "cordon"
				elif not at_work:
					cause = "illness"
			if started or cause != "":
				out.append([day - 1, id, cause, planned, missed if started else planned])
	return out
