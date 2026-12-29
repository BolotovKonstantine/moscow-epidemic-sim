extends SceneTree

# Тест эталона обращения к врачу (#116) и больницы (#117), game/sim/disease/medicine_reference.gd: вместимость поликлиник не
# превышена, очередь идёт по порядку записи и никого не теряет, на приёме житель действительно в
# поликлинике, изолированный не выезжает, выход совпадает с expected.json сцен.
# clinic_early — приёмы в первые часы сценария и короткая болезнь: запас на дорогу длиннее времени от начала,
# часть жителей выздоравливает в дороге.
# hospital_mini и hospital_early — коек меньше, чем тяжёлых: занято не больше коек, очередь по порядку, риск
# смерти по доле времени без койки, в больнице не ездят и не заражаются; во второй болезнь короткая, больных
# забирают с места, с приёма и после поездки, а часть до больницы не доезжает.
# Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/medicine_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/medicine_reference.gd

const Reference := preload("res://sim/disease/epidemic_reference.gd")
const Medicine := preload("res://sim/disease/medicine_reference.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")
const Mobility := preload("res://sim/mobility/mobility_reference.gd")
const Philox := preload("res://sim/core/philox.gd")

const SCENES := "../tests/scenarios"
const DAY := 86400

var failures := 0


func _initialize() -> void:
	_test_rules()
	for scene in ["clinic_mini", "clinic_early", "hospital_mini", "hospital_early"]:
		_test_scene(scene)
	print("FAIL: %d" % failures if failures else "OK: все проверки эталона обращения к врачу пройдены")
	quit(1 if failures else 0)


func _test_scene(scene: String) -> void:
	var dir := ProjectSettings.globalize_path("res://").path_join(SCENES).path_join(scene).simplify_path()
	print(scene)
	var loaded := Reference.load_file(dir.path_join("scene.json"))
	if loaded.has("error"):
		check(false, loaded.error)
	else:
		var out := Reference.run_scene(loaded)
		check(out.violations.is_empty(), "нарушения: %s" % [out.violations])
		var hospital := scene.begins_with("hospital")
		_test_queue(loaded, out, [] if hospital else ["book", "visit", "miss", "cancel", "positive"]
				+ ([] if scene == "clinic_early" else ["negative"]))
		_test_visits(loaded, out)
		if hospital:
			_test_hospital(loaded, out, scene == "hospital_early")
			_test_reports(loaded, out)
		elif scene == "clinic_early":
			_test_early(loaded, out)
		else:
			_test_isolation(loaded, out)
		_test_expected(dir, out)


func check(condition: bool, message: String) -> void:
	if not condition:
		failures += 1
		printerr("FAIL: ", message)


func _test_queue(loaded: Dictionary, out: Dictionary, required: Array) -> void:
	var kinds := {}
	var per_day := {}
	var last_slot := {}
	var open := {}  # житель → последняя запись журнала
	for x in out.medicine:
		kinds[x[2]] = kinds.get(x[2], 0) + 1
		var previous: String = open.get(x[1], "")
		match x[2]:
			"book":
				check(previous == "" or previous == "miss", "житель %d: запись после «%s»" % [x[1], previous])
				check(x[4] >= last_slot.get(x[3], 0), "поликлиника %d: очередь не по порядку" % x[3])
				last_slot[x[3]] = x[4]
				var day := [x[3], int(x[4]) / DAY]
				per_day[day] = per_day.get(day, 0) + 1
				check((loaded.medicine.start_weekday + day[1]) % 7 < 5, "приём в выходной: %s" % [x])
			"visit", "miss":
				check(previous == "book", "житель %d: «%s» после «%s»" % [x[1], x[2], previous])
			"cancel":
				check(previous == "book" or previous == "miss", "житель %d: отмена после «%s»" % [x[1], previous])
			"positive", "negative":
				check(previous == "visit", "житель %d: результат после «%s»" % [x[1], previous])
		open[x[1]] = x[2]
	print("журнал медицины: ", kinds)
	for kind in required:
		check(kinds.get(kind, 0) >= 1, "сцена: нет события %s" % kind)
	for day in per_day:
		check(per_day[day] <= loaded.medicine.capacity[day[0]], "поликлиника и сутки %s: %d приёмов" % [day, per_day[day]])
	for id in open:  # без исхода остаются только ждущие приёма или результата после конца сцены
		if open[id] == "book":
			check(loaded.care.records[id].slot >= loaded.scene.duration_s, "житель %d потерян в очереди" % id)


func _test_visits(loaded: Dictionary, out: Dictionary) -> void:
	for x in out.medicine:
		if x[2] != "visit" and x[2] != "miss":
			continue
		var place := loaded.places.find(["visit", loaded.medicine.clinics[x[3]]]) as int
		var there: bool = loaded.scene.presences[x[1]].any(func(p):
			return p[2] == place and p[0] < x[0] and p[1] >= mini(x[0] + loaded.medicine.visit, loaded.scene.duration_s))
		check(there == (x[2] == "visit"), "приём %s: житель %s в поликлинике" % [x, "" if there else "не"])


func _test_early(loaded: Dictionary, out: Dictionary) -> void:
	var early := 0
	var left := {}  # житель → когда симптомы кончились
	for x in out.transitions:
		if x[2] == "Is":
			left[x[1]] = x[0]
	var last := {}
	for x in out.medicine:
		last[x[1]] = x
		if x[2] == "book":
			early += int(x[4] < loaded.medicine.early)
			check(x[0] <= left.get(x[1], loaded.scene.duration_s), "житель %d записан уже без симптомов: %s" % [x[1], x])
	var closed := last.values().filter(func(x): return x[2] == "miss" and left.get(x[1], x[0]) < x[0]).size()
	print("приёмов раньше запаса на дорогу: %d, выздоровели в дороге и опоздали: %d" % [early, closed])
	check(early >= 1 and closed >= 1, "сцена: нет раннего приёма или выздоровевшего в дороге")


func _test_isolation(loaded: Dictionary, out: Dictionary) -> void:
	var isolated := 0
	var held := 0
	for id in loaded.care.records:
		var r: Dictionary = loaded.care.records[id]
		if r.isolated[0] >= loaded.scene.duration_s:
			continue
		isolated += 1
		check(r.positive, "житель %d изолирован без положительного результата" % id)
		for x in loaded.moves:
			check(x[1] != id or x[2] != "depart" or x[4] == Mobility.BACK or x[4] == Mobility.FROM_CLINIC
					or x[0] < r.isolated[0] or x[0] >= r.isolated[1], "изолированный %d выехал: %s" % [id, x])
		held += out.skipped.filter(func(x): return x[1] == id and x[0] >= r.isolated[0] and x[0] < r.isolated[1]).size()
	print("в изоляции: %d, поездок не состоялось: %d" % [isolated, held])
	check(isolated >= 1 and held >= 1, "сцена: изоляция никого не удержала")


# Мэр видит не больше, чем есть: случаев не больше результатов, смертей не больше настоящих и случаев.
func _test_reports(loaded: Dictionary, out: Dictionary) -> void:
	var cases := 0
	var deaths := 0
	for day in out.reports:
		cases += day[0]
		deaths += day[1]
		check(deaths <= cases, "умерших в отчётах больше, чем выявленных")
	var positive: int = (out.medicine + out.hospital).filter(func(x): return x[2] == "positive").size()
	var infected: int = out.transitions.filter(func(x): return x[3] == "E").size()
	var died: int = out.transitions.filter(func(x): return x[3] == "D").size()
	print("в отчётах: случаев %d из %d результатов при %d заражениях, умерло %d из %d" % [cases, positive, infected, deaths, died])
	check(cases >= 1 and cases <= positive and positive < infected and deaths <= died, "сцена: отчёты не меньше истины или пусты")


# Пример «Одна койка, двое тяжёлых» из docs/medicine.md и делёж коек.
func _test_rules() -> void:
	var p := func(x: float) -> int: return int(floorf(x * 4294967296.0))
	var k := 16384  # 0,25
	for x in [[0, 0.1], [40, 0.22], [100, 0.4]]:
		var got := Disease.treated_death(p.call(0.4), k, x[0] * 3600, 100 * 3600)
		check(absf(got / 4294967296.0 - x[1]) < 1e-4, "риск после %d ч без койки: %f" % [x[0], got / 4294967296.0])
	check(Medicine.share_beds(10, [1, 1, 2]) == [3, 2, 5], "койки: остаток — меньшему номеру при равенстве")
	check(Medicine.share_beds(3, [0, 0]) == [2, 1], "койки: без площадей — поровну")
	check(Medicine.share_beds(2, [5, 0, 5]) == [1, 0, 1] and Medicine.share_beds(0, [7]) == [0], "койки: нулевая площадь")


func _test_hospital(loaded: Dictionary, out: Dictionary, early: bool) -> void:
	var m: Dictionary = loaded.medicine
	var kinds := {}
	var bed := {}       # житель → [граница, больница]
	var admitted := {}
	var busy := []
	busy.resize(m.beds.size())
	busy.fill(0)
	# Освобождение видно с границы минуты после исхода; на одной границе — раньше выдачи.
	var steps := []
	for x in out.hospital:
		kinds[x[2]] = kinds.get(x[2], 0) + 1
		match x[2]:
			"bed":
				bed[x[1]] = [x[0], x[3]]
				steps.append([x[0], 1, x[3]])
			"admit":
				admitted[x[1]] = x[0]
				check(bed[x[1]][1] == x[3] and x[0] >= bed[x[1]][0] + m.transfer_s, "поступление %s: не туда или рано" % [x])
			"release", "discharge", "death":
				steps.append([x[0] / 60 * 60 + 60, 0, x[3]])
	print("журнал больницы: ", kinds, ", коек ", m.beds)
	for kind in ["need", "bed", "admit", "positive", "negative", "discharge", "death"] + (["release", "unserved"] if early else []):
		check(kinds.get(kind, 0) >= 1, "сцена: нет события %s" % kind)
	steps.sort()
	var full := false
	for x in steps:
		busy[x[2]] += 1 if x[1] == 1 else -1
		check(busy[x[2]] >= 0 and busy[x[2]] <= m.beds[x[2]], "больница %d: занято %d из %d" % [x[2], busy[x[2]], m.beds[x[2]]])
		full = full or busy == m.beds
	check(full, "сцена: нехватки коек нет")

	var severe := {}    # житель → [начало V, исход, стадия исхода]
	for x in out.transitions:
		if x[3] == "V":
			severe[x[1]] = [x[0], -1, ""]
		elif x[3] == "H":
			check(admitted.get(x[1], -1) == x[0], "житель %d: переход в H не при поступлении" % x[1])
		elif x[2] == "V" or x[2] == "H":
			check(severe[x[1]][1] < 0, "житель %d: два исхода" % x[1])
			severe[x[1]] = [severe[x[1]][0], x[0], x[3]]
	# Койки достаются по порядку (время перехода в V, житель).
	var order := bed.keys()
	order.sort_custom(func(a, b): return [severe[a][0], a] < [severe[b][0], b])
	for i in range(1, order.size()):
		check(bed[order[i - 1]][0] <= bed[order[i]][0], "очередь: %d раньше %d" % [order[i], order[i - 1]])
	var key := Philox.stream_key(loaded.scene.seed, Disease.STREAM_COURSE)
	var saved := 0
	for id in severe:
		var v: Array = severe[id]
		if v[1] < 0:
			continue
		var u: int = Philox.draw(key, id, Disease.Draw.DEATH, 0, 0)
		var p: int = loaded.scene.persons[id].death
		var waited: float = 1.0 if not admitted.has(id) else float(admitted[id] - v[0]) / (v[1] - v[0])
		var limit: float = p * (m.factor / 65536.0 + (1.0 - m.factor / 65536.0) * waited)
		if absf(u - limit) > 2.0 ** 18:  # ядро и эталон округляют долю до 2⁻¹⁶
			check((v[2] == "D") == (u < limit), "житель %d: исход %s при риске %f" % [id, v[2], limit / 4294967296.0])
		check(v[2] == "R" or u < p, "житель %d умер из-за больницы" % id)
		saved += int(v[2] == "R" and u < p)
	print("поступили %d из %d тяжёлых, койка спасла %d" % [admitted.size(), severe.size(), saved])
	check(saved >= 1 and bed.keys().any(func(id): return bed[id][0] - severe[id][0] > 3600), "сцена: никто не ждал койку или не спасён")

	var from := {}
	var late := 0
	for id in admitted:
		var until: int = loaded.scene.duration_s
		var where := Mobility.HOME
		for x in loaded.moves:
			if x[1] != id:
				continue
			if x[2] == "discharged":
				until = x[0]
			elif x[0] < admitted[id]:
				where = x[3] if x[2] == "arrive" else where
			elif x[2] != "hospital":
				check(x[0] >= until, "житель %d в больнице, а движется: %s" % [id, x])
		check((until < loaded.scene.duration_s) == (severe[id][1] >= 0 and severe[id][2] == "R" and severe[id][1] / 60 * 60 + 60 < loaded.scene.duration_s),
				"житель %d: выписка не по исходу" % id)
		check(loaded.scene.presences[id].all(func(p): return p[1] <= admitted[id] or p[0] >= until), "житель %d в группе и в больнице" % id)
		from[where] = from.get(where, 0) + 1
		late += int(admitted[id] > (bed[id][0] + m.transfer_s + 59) / 60 * 60)
	print("забрали: ", from, ", ждали конца поездки: ", late)
	if early:
		check(from.has(Mobility.HOME) and from.has(Mobility.PLACE) and from.has(Mobility.VISIT) and late >= 1, "сцена: забрали не отовсюду")


func _test_expected(dir: String, out: Dictionary) -> void:
	var parts := []
	for key in ["checkpoints", "departures", "hospital", "infections", "medicine", "reports", "skipped", "transitions", "violations"]:
		if not out.has(key):
			continue
		var lines: Array = out[key].map(func(item): return "    " + JSON.stringify(item, "", true))
		parts.append("  \"%s\": [\n%s\n  ]" % [key, ",\n".join(lines)])
	var text := "{\n%s\n}\n" % ",\n".join(parts)
	var path := dir.path_join("expected.json")
	if OS.get_cmdline_user_args().has("--update"):
		var f := FileAccess.open(path, FileAccess.WRITE)
		f.store_string(text)
		f.close()
		print("записан ", path)
		return
	check(FileAccess.get_file_as_string(path) == text,
			"выход отличается от expected.json (после осознанного изменения правил — --update)")
