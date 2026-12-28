extends SceneTree

# Тест эталона заражения в настоящих поездках (#113), game/sim/disease/epidemic_reference.gd: присутствия
# из журнала движения не пересекаются, заражённый и источник в одной группе, численность сходится,
# порции и частота проверок не меняют результат, при нулевом риске заражений нет, выход совпадает с
# expected.json сцены. epidemic_long — рейсы длиннее суток: в одном вагоне едут больше суток, а рейсы
# нескольких суток идут одновременно. Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/epidemic_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/epidemic_reference.gd

const Reference := preload("res://sim/disease/epidemic_reference.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")

const SCENES := "../tests/scenarios"
const DAY := 86400

var failures := 0


func _initialize() -> void:
	for name in ["epidemic_mini", "epidemic_long"]:
		print(name)
		_test_scene(name)
	print("FAIL: %d" % failures if failures else "OK: все проверки эталона заражения в поездках пройдены")
	quit(1 if failures else 0)


func _test_scene(name: String) -> void:
	var dir := ProjectSettings.globalize_path("res://").path_join(SCENES).path_join(name).simplify_path()
	var loaded := Reference.load_file(dir.path_join("scene.json"))
	if loaded.has("error"):
		check(false, loaded.error)
	else:
		_test_presences(loaded.scene)
		var out := Reference.run_scene(loaded)
		_test_infections(loaded, out, ["ride"] if name == "epidemic_long" else ["household", "collective", "ride"])
		if name == "epidemic_long":
			_test_long_rides(loaded, out)
		else:
			_test_trips(loaded, out)
		_test_independence(loaded.scene)
		_test_expected(dir, out)


func check(condition: bool, message: String) -> void:
	if not condition:
		failures += 1
		printerr("FAIL: ", message)


func _test_presences(scene: Dictionary) -> void:
	for id in scene.presences.size():
		var previous := 0
		for p in scene.presences[id]:
			check(p[0] >= previous and p[1] > p[0], "житель %d: присутствия пересекаются: %s" % [id, p])
			previous = p[1]


func _test_infections(loaded: Dictionary, out: Dictionary, required: Array) -> void:
	check(out.violations.is_empty(), "нарушения: %s" % [out.violations])
	var kinds := {}
	for x in out.infections:
		if x[3] < 0:
			continue
		kinds[x[2][0]] = kinds.get(x[2][0], 0) + 1
		var group: int = loaded.places.find(x[2])
		for id in [x[1], x[3]]:
			check(loaded.scene.presences[id].any(func(p): return p[2] == group and p[0] < x[0] and x[0] <= p[1]),
					"заражение %s: житель %d не в группе" % [x, id])
	print("заражений по видам групп: ", kinds)
	for kind in required:
		check(kinds.get(kind, 0) >= 2, "сцена: мало заражений вида %s" % kind)
	for c in out.checkpoints:
		check(c.counts.values().reduce(func(a, b): return a + b) == loaded.scene.persons.size(), "t=%d: численность" % c.t)


func _test_long_rides(loaded: Dictionary, out: Dictionary) -> void:
	var longest := 0  # от начала суток отправления рейса до выхода последнего пассажира
	for id in loaded.scene.presences.size():
		for p in loaded.scene.presences[id]:
			var place: Array = loaded.places[p[2]]
			if place[0] == "ride":
				longest = maxi(longest, p[1] - int(place[1]) * DAY)
	var late: int = out.infections.filter(func(x): return x[3] >= 0 and x[2][0] == "ride" and x[0] >= (int(x[2][1]) + 1) * DAY).size()
	print("пассажиры едут до %.1f ч от начала суток рейса, заражений в рейсах прошлых суток: %d" % [longest / 3600.0, late])
	check(longest > 2 * DAY and late >= 1, "сцена: рейсы короче двух суток")


# Болезнь меняет поездки (#114): кто и когда не поехал, выводится заново из стадий и журнала решений.
func _test_trips(loaded: Dictionary, out: Dictionary) -> void:
	var stage_at := func(id: int, t: int) -> String:
		var stage := "S"
		for x in out.transitions:
			if x[1] == id and x[0] <= t:
				stage = x[3]
		return stage
	var stages := {}
	for x in out.skipped:
		var stage: String = stage_at.call(x[1], x[0])
		stages[stage] = stages.get(stage, 0) + 1
		check(stage == "D" or (x[2] == 0 and (stage == "V" or (stage == "Is" and loaded.stays[x[1]]))),
				"поездка %s пропущена в стадии %s" % [x, stage])
	print("проходов: %d; пропущено поездок по стадиям: %s" % [loaded.rounds, stages])
	for stage in ["Is", "V", "D"]:
		check(stages.get(stage, 0) >= 1, "сцена: нет пропущенных поездок в стадии %s" % stage)
	var worked := false
	for x in out.transitions:
		if x[3] == "Is" and not loaded.stays[x[1]]:
			worked = true
		if x[3] == "D":
			for p in loaded.scene.presences[x[1]]:
				check(p[0] <= x[0] or loaded.scene.groups[p[2]] != "collective", "умерший %d вышел на работу" % x[1])
	check(worked, "сцена: все с симптомами остались дома")


func _test_independence(scene: Dictionary) -> void:
	var base := JSON.stringify(Disease.run_scene(scene), "", true)
	check(JSON.stringify(Disease.run_scene(scene, [7001, 1, 90000], true), "", true) == base, "порции меняют результат")
	var other := scene.duplicate()
	other.sweep_s = 900
	check(JSON.stringify(Disease.run_scene(other), "", true) == base, "частота проверок меняет результат")
	other = scene.duplicate()
	other.contexts = scene.contexts.duplicate()
	for name in other.contexts:
		other.contexts[name] = 0
	check(Disease.run_scene(other).infections.size() == scene.initial.size(), "нулевой риск заражает")


func _test_expected(dir: String, out: Dictionary) -> void:
	var parts := []
	for key in ["checkpoints", "departures", "infections", "skipped", "transitions", "violations"]:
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
