extends SceneTree

# Тест эталона обращения к врачу (#116), game/sim/disease/medicine_reference.gd: вместимость поликлиник не
# превышена, очередь идёт по порядку записи и никого не теряет, на приёме житель действительно в
# поликлинике, изолированный не выезжает, выход совпадает с expected.json сцен.
# clinic_early — приёмы в первые часы сценария и короткая болезнь: запас на дорогу длиннее времени от начала,
# часть жителей выздоравливает в дороге.
# Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/medicine_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/medicine_reference.gd

const Reference := preload("res://sim/disease/epidemic_reference.gd")
const Mobility := preload("res://sim/mobility/mobility_reference.gd")

const SCENES := "../tests/scenarios"
const DAY := 86400

var failures := 0


func _initialize() -> void:
	for scene in ["clinic_mini", "clinic_early"]:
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
		_test_queue(loaded, out, ["book", "visit", "miss", "cancel", "positive"] + ([] if scene == "clinic_early" else ["negative"]))
		_test_visits(loaded, out)
		if scene == "clinic_early":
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


func _test_expected(dir: String, out: Dictionary) -> void:
	var parts := []
	for key in ["checkpoints", "departures", "infections", "medicine", "skipped", "transitions", "violations"]:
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
