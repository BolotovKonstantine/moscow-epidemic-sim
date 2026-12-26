extends SceneTree

# Тест эталона заражения в настоящих поездках (#113), game/sim/disease/epidemic_reference.gd: присутствия
# из журнала движения не пересекаются, заражённый и источник в одной группе, численность сходится,
# порции и частота проверок не меняют результат, при нулевом риске заражений нет, выход совпадает с
# tests/scenarios/epidemic_mini/expected.json. Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/epidemic_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/epidemic_reference.gd

const Reference := preload("res://sim/disease/epidemic_reference.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")

const SCENE_DIR := "../tests/scenarios/epidemic_mini"

var failures := 0


func _initialize() -> void:
	var dir := ProjectSettings.globalize_path("res://").path_join(SCENE_DIR).simplify_path()
	var loaded := Reference.load_file(dir.path_join("scene.json"))
	if loaded.has("error"):
		check(false, loaded.error)
	else:
		_test_presences(loaded.scene)
		var out := Reference.run_scene(loaded)
		_test_infections(loaded, out)
		_test_independence(loaded.scene)
		_test_expected(dir, out)
	print("FAIL: %d" % failures if failures else "OK: все проверки эталона заражения в поездках пройдены")
	quit(1 if failures else 0)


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


func _test_infections(loaded: Dictionary, out: Dictionary) -> void:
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
	for kind in ["household", "collective", "ride"]:
		check(kinds.get(kind, 0) >= 2, "сцена: мало заражений вида %s" % kind)
	for c in out.checkpoints:
		check(c.counts.values().reduce(func(a, b): return a + b) == loaded.scene.persons.size(), "t=%d: численность" % c.t)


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
	for key in ["checkpoints", "infections", "transitions", "violations"]:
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
