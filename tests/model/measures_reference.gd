extends SceneTree

# Тест эталона мер мэра (#140), game/sim/measures. Ход указов — ручной счёт денег, сроков, усталости и
# соблюдения; маски — пример трёх пассажиров из docs/measures.md и частота заражений; мера нулевой силы не
# меняет выход сцены; удалённые работники не выезжают, пока указ действует. Выход сцен measures_mini и
# measures_clinic совпадает с expected.json. Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/measures_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/measures_reference.gd

const Philox := preload("res://sim/core/philox.gd")
const Measures := preload("res://sim/measures/measures_reference.gd")
const Reference := preload("res://sim/disease/epidemic_reference.gd")
const Disease := preload("res://sim/disease/disease_reference.gd")
const DiseaseScene := preload("res://sim/disease/disease_scene.gd")

const SCENES := "../tests/scenarios"
const DAY := 86400
const HOUR := 3600
const KEYS := ["absent", "budget", "checkpoints", "compliance", "decrees", "departures", "estimates", "hospital", "infections",
		"medicine", "remote", "reports", "skipped", "transitions", "violations", "work"]

var SCENE := {"residents": range(400)}
var failures := 0


func _initialize() -> void:
	_test_rejects()
	_test_decrees()
	_test_money()
	_test_fatigue()
	_test_pair_masks()
	_test_wagon()
	_test_mask_frequency()
	_test_scene("measures_mini")
	_test_scene("measures_clinic")
	print("FAIL: %d" % failures if failures else "OK: все проверки эталона мер пройдены")
	quit(1 if failures else 0)


func check(condition: bool, message: String) -> void:
	if not condition:
		failures += 1
		printerr("FAIL: ", message)


func same(got: Variant, expected: Variant, message: String) -> void:
	check(got == expected, "%s: %s вместо %s" % [message, got, expected])


# ---------- Указы ----------

func _data(decrees: Array) -> Dictionary:
	return {
		"compliance": [0.3, 0.6, 0.85, 0.95],
		"fatigue": {"grace_days": 14, "per_day": 0.01, "floor": 0.5},
		"masks": {"capability": [0.8, 0.9, 1.0, 1.0], "source_factor": 0.5, "receiver_factor": 0.7, "prepare_h": 24},
		"remote": {"workers": range(200), "eligible": [0.1, 0.3, 0.5, 0.6], "prepare_h": 48},
		"budget": {"start": 60, "income": 0.2, "masks": [2, 0.3], "remote": [5, 0.5]},
		"estimate_sample": 1000,
		"decrees": decrees,
	}


func _issue(t: int, measure: String, places := []) -> Dictionary:
	var d := {"time_s": t, "measure": measure, "action": "issue"}
	if not places.is_empty():
		d.places = places
	return d


func _repeal(t: int, measure: String) -> Dictionary:
	return {"time_s": t, "measure": measure, "action": "repeal"}


# 400 жителей среднего поведения и средних ресурсов, первые 200 — работники.
func _course(data: Dictionary, days: int) -> Dictionary:
	var m := Measures.parse(data, SCENE)
	check(not m.has("error"), "меры: %s" % m.get("error", ""))
	var profiles := []
	profiles.resize(400)
	profiles.fill(1 * 4 + 1)
	return Measures.run(m, 3, profiles, days * DAY)


func _test_rejects() -> void:
	var cases := {
		"лишнее поле": func(d): d.extra = 1,
		"маски без мест": func(d): d.decrees = [_issue(0, "masks")],
		"маски дома": func(d): d.decrees = [_issue(0, "masks", ["household"])],
		"не на границе интервала": func(d): d.decrees = [_issue(100, "remote")],
		"указы не по порядку": func(d): d.decrees = [_issue(DAY, "remote"), _repeal(0, "remote")],
		"доля больше 1": func(d): d.masks.source_factor = 1.5,
		"чужой работник": func(d): d.remote.workers = [400],
	}
	for name in cases:
		var data := _data([])
		cases[name].call(data)
		check(Measures.parse(data, SCENE).has("error"), "меры приняты: %s" % name)


# Сроки и журнал: [время, событие, номер, мера, остаток].
func _test_decrees() -> void:
	var out := _course(_data([
			_issue(10 * HOUR, "masks", ["ride"]),            # с суток 1, 10:00
			_issue(9 * HOUR + DAY, "remote"),                # не раньше 48 ч: с суток 4
			_issue(2 * DAY + 5 * HOUR, "masks", ["ride", "visit"]),  # замена с суток 3, 05:00
			_repeal(5 * DAY, "remote"),                      # в полночь — сразу
			_issue(5 * DAY + HOUR, "remote"),
			_repeal(5 * DAY + 2 * HOUR, "masks"),            # с суток 6
			_repeal(5 * DAY + 3 * HOUR, "remote"),           # отозван до вступления
	]), 8)
	same(out.log, [
			[10 * HOUR, "issued", 0, "masks", 58000],
			[DAY + 9 * HOUR, "issued", 1, "remote", 53200],
			[DAY + 10 * HOUR, "in_force", 0, "masks", 53200],
			[2 * DAY + 5 * HOUR, "issued", 2, "masks", 49100],
			[3 * DAY + 5 * HOUR, "in_force", 2, "masks", 49000],
			[4 * DAY, "in_force", 1, "remote", 48100],
			[5 * DAY, "repealed", 1, "remote", 48100],
			[5 * DAY + HOUR, "issued", 3, "remote", 42700],
			[5 * DAY + 3 * HOUR, "withdrawn", 3, "remote", 42700],
			[6 * DAY, "repealed", 2, "masks", 42700],
	], "журнал указов")
	same(out.budget.map(func(x): return x.slice(2)),
			[[0, 58200], [300, 53100], [300, 49000], [1100, 48100], [600, 47700], [0, 42900], [0, 43100]], "расход и остаток по суткам")
	same(out.changes.map(func(x): return [x[0], x[1], x[2]]), [
			[DAY + 10 * HOUR, "masks", ["ride"]], [3 * DAY + 5 * HOUR, "masks", ["ride", "visit"]], [4 * DAY, "remote", []],
			[5 * DAY, "remote", []], [6 * DAY, "masks", []]], "смены мер")
	check(out.changes[0][3] == out.changes[1][3], "замена указа меняет соблюдающих")
	# Отмена по номеру: замену отозвали, маски остались; потом прежний указ отменён, а замена вступает.
	var one := func(t: int, decree: int) -> Dictionary:
		var c := _repeal(t, "masks")
		c["decree"] = decree
		return c
	out = _course(_data([_issue(0, "masks", ["ride"]), _issue(DAY + HOUR, "masks", ["visit"]), one.call(DAY + 2 * HOUR, 1),
			_issue(2 * DAY + HOUR, "masks", ["visit"]), one.call(2 * DAY + 2 * HOUR, 0)]), 5)
	same(out.log.map(func(x): return x.slice(0, 3)), [[0, "issued", 0], [DAY, "in_force", 0], [DAY + HOUR, "issued", 1],
			[DAY + 2 * HOUR, "withdrawn", 1], [2 * DAY + HOUR, "issued", 2], [3 * DAY, "repealed", 0],
			[3 * DAY + HOUR, "in_force", 2]], "отмена по номеру")
	same(_course(_data([]), 3).changes, [], "без указов меры не действуют")


# Дорогой указ отклоняется; при нехватке на сутки меры остаются, бюджет уходит в минус — это поражение.
func _test_money() -> void:
	var data := _data([_issue(0, "masks", ["ride"]), _issue(HOUR, "remote"), _issue(2 * HOUR, "masks", ["ride", "visit", "collective"])])
	data.budget.start = 7.5
	data.budget.income = 0
	var out := _course(data, 5)
	same(out.log, [
			[0, "issued", 0, "masks", 5500], [HOUR, "issued", 1, "remote", 500], [2 * HOUR, "rejected", 2, "masks", 500],
			[DAY, "in_force", 0, "masks", 200],
			[3 * DAY, "in_force", 1, "remote", -900],
	], "нехватка денег")
	same([out.bankrupt, out.budget[1]], [2 * DAY, [2 * DAY, 0, 300, -100]], "поражение в первую полночь с минусом")
	same(_course(_data([]), 3).bankrupt, Measures.NEVER, "без указов поражения нет")
	# Замена, на которую не хватило содержания, вступает, но бюджет уходит в минус.
	data = _data([_issue(0, "masks", ["ride"]), _issue(DAY + 12 * HOUR, "masks", ["ride", "visit"])])
	data.masks.prepare_h = 12
	data.budget.start = 6.8
	data.budget.income = 0
	out = _course(data, 3)
	same(out.log.slice(-2), [[DAY + 12 * HOUR, "issued", 1, "masks", 500], [2 * DAY, "in_force", 1, "masks", -100]], "замена без денег")
	same([out.bankrupt, out.changes.size()], [2 * DAY, 2], "замена без денег: поражение")
	# Доход 0,2: при коэффициенте 2 потеря десятой части часов отнимает пятую часть дохода, половины — весь.
	data = _data([])
	data.budget["loss_factor"] = 2.0
	var m := Measures.parse(data, SCENE)
	same([[0, 0], [0, 100], [10, 100], [50, 100], [100, 100]].map(func(w): return Measures._income(m, w)), [200, 200, 160, 0, 0], "доход и потери")
	data.budget["loss_factor"] = 100.0
	m = Measures.parse(data, SCENE)
	same([[1, 1000], [4, 1000], [9, 1000], [10, 1000]].map(func(w): return Measures._income(m, w)), [180, 120, 20, 0], "малые потери при большом коэффициенте")


# Среднее поведение, средние ресурсы: порог 0,54; житель с u перестаёт в первые сутки, когда
# 0,54 × усталость ≤ u. После отмены усталость спадает с той же скоростью.
func _test_fatigue() -> void:
	var m := Measures.parse(_data([]), SCENE)
	same([0, 14, 15, 22, 64, 90].map(func(d): return Measures.fatigue(m, d)), [10000, 10000, 9900, 9200, 5000, 5000], "усталость")
	var data := _data([_issue(0, "masks", ["ride"]), _repeal(80 * DAY, "masks"), _issue(89 * DAY, "masks", ["ride"])])
	var out := _course(data, 92)
	var key := Philox.stream_key(3, Measures.STREAM_MEASURES)
	var stopped := 0
	for id in 400:
		var u := Philox.draw(key, id, 0, 0, 0) / 4294967296.0
		var end := -1   # сутки действия, когда перестал
		var worn := false
		for x in out.changes:
			if x[0] >= 80 * DAY:
				break
			if x[3].has(id):
				check(end < 0, "житель %d передумал" % id)
				worn = true
			elif worn and end < 0:
				end = x[0] / DAY - 1
		check(worn == (u < 0.54), "житель %d: u = %f, маска %s" % [id, u, worn])
		if worn:
			var limit := ceilf((1.0 - u / 0.54) * 100.0 - 1e-6) + 14  # первые сутки, когда усталость не больше u / 0,54
			check(end == (int(limit) if u >= 0.27 else -1), "житель %d: u = %f, перестал на %d, ждали %d" % [id, u, end, limit])
			stopped += int(end >= 0)
	check(stopped > 50, "усталость: перестали только %d" % stopped)
	# Отмена в полночь суток 80 — ещё сутки действия; к суткам 90 усталость спала на 10 суток: 64 → 54.
	var back: Dictionary = out.changes.filter(func(x): return x[0] == 90 * DAY)[0][3]
	for id in 400:
		check(back.has(id) == (Philox.draw(key, id, 0, 0, 0) / 4294967296.0 < 0.54 * 0.6), "житель %d после перерыва" % id)
	# Оценка — выборка с повторами, поэтому около истинной доли.
	var truth: float = out.changes[0][3].size() / 400.0
	for x in out.estimates.slice(0, 10):
		check(x[3] == 1000 and absf(x[2] / 1000.0 - truth) < 4.0 * sqrt(truth * (1.0 - truth) / 1000.0), "оценка %s при доле %f" % [x, truth])


# ---------- Маски ----------

# Группы вида ride: жители в группе member_of[i] до конца сцены, источники в Ip.
func _group_scene(days: int, rate: float, member_of: Array, sources: Array, masks: Dictionary) -> Dictionary:
	var constant := func(hours: float) -> Array:
		var q := []
		q.resize(DiseaseScene.QUANTILES)
		q.fill(hours)
		return q
	var groups := []
	groups.resize(member_of.max() + 1)
	groups.fill("ride")
	var durations := {}
	for name in DiseaseScene.DURATIONS:
		durations[name] = constant.call(8000)
	var loaded := DiseaseScene.parse({
		"schema_version": 1, "name": "masks", "seed": 11, "days": days, "sweep_s": 3600, "checkpoints_s": [],
		"contexts": {"ride": rate}, "infectiousness": {"Ip": 1.0, "Ia": 1.0, "Is": 1.0, "V": 1.0}, "durations_h": durations,
		"health": [{"susceptibility": 1.0, "p_symptomatic": 0.5, "p_severe": 0.5, "p_death": 0.5}],
		"persons": member_of.map(func(_g): return 0), "groups": groups,
		"presences": range(member_of.size()).map(func(id):
			return {"person": id, "group": member_of[id], "from_s": 0, "to_s": DAY, "first_day": 0, "last_day": days}),
		"initial": sources.map(func(id): return {"person": id, "stage": "Ip"}),
	})
	check(not loaded.has("error"), "сцена: %s" % loaded.get("error", ""))
	loaded.scene.masks = masks
	return loaded.scene


func _masks(changes: Array) -> Dictionary:
	return {"source": 512, "receiver": 717, "changes": changes}


func _limit(id: int) -> float:
	return -log((Philox.draw(Philox.stream_key(11, Disease.STREAM_TRANSMISSION), id, 0, 0, 0) + 1.0) / 4294967296.0)


# Время заражения пары: порог / ставка, ставка меняется в час смены масок.
func _test_pair_masks() -> void:
	var need := _limit(1)
	for x in [["без масок", {}, 1.0], ["источник", {0: true}, 0.5], ["получатель", {1: true}, 717 / 1024.0], ["оба", {0: true, 1: true}, 0.5 * 717 / 1024.0]]:
		var rate := 0.02
		var from := need / rate / 2.0   # маски надевают на половине порога
		from = floorf(from)
		var out := Disease.run_scene(_group_scene(366, rate, [0, 0], [0], _masks([[int(from) * HOUR, ["ride"], x[1]]])))
		var got: Array = out.infections.filter(func(y): return y[3] >= 0)
		var expected: float = (from + (need / rate - from) / x[2]) * HOUR
		check(got.size() == 1 and absf(got[0][0] - expected) <= 2.0 + expected * 1e-4, "маска, %s: %s вместо %f" % [x[0], got, expected])
		same(out.violations, [], "маска, %s" % x[0])
	var elsewhere := Disease.run_scene(_group_scene(366, 0.02, [0, 0], [0], _masks([[0, ["visit"], {0: true, 1: true}]])))
	var plain := Disease.run_scene(_group_scene(366, 0.02, [0, 0], [0], _masks([])))
	same(elsewhere, plain, "маски в других местах")


# Пример docs/measures.md: заразный А, восприимчивые Б и В, ставка 0,2 в час, час поездки.
func _test_wagon() -> void:
	for x in [[{}, 0.1, 0.1], [{0: true}, 0.05, 0.05], [{1: true}, 0.07, 0.1], [{0: true, 1: true}, 0.035, 0.05]]:
		var sim = Disease.new(_group_scene(1, 0.2, [0, 0, 0], [0], _masks([[0, ["ride"], x[0]]])))
		sim.limit[1] = 1 << 40
		sim.limit[2] = 1 << 40
		sim.advance_to(HOUR)
		var g: Dictionary = sim.groups[0]
		sim._touch(g)
		for id in [1, 2]:
			var risk: float = (sim.exposure[id] + sim._gain(id, g.present[id], g.risk)) / 67108864.0
			check(absf(risk - x[id]) < 1e-4, "вагон, маски %s: риск %d — %f вместо %f" % [x[0].keys(), id, risk, x[id]])


# 700 групп по 3 человека, один заразен, сутки, в масках источник и первый восприимчивый.
func _test_mask_frequency() -> void:
	var member_of := []
	var sources := []
	var wear := {}
	for g in 700:
		sources.append(member_of.size())
		wear[member_of.size()] = true
		wear[member_of.size() + 1] = true
		member_of.append_array([g, g, g])
	var out := Disease.run_scene(_group_scene(1, 0.1, member_of, sources, _masks([[0, ["ride"], wear]])))
	for k in [1, 2]:
		var hits: int = out.infections.filter(func(x): return x[3] >= 0 and x[1] % 3 == k).size()
		var p := 1.0 - exp(-0.1 / 2.0 * 0.5 * (717 / 1024.0 if k == 1 else 1.0) * 24.0)
		print("частота с масками: %.4f, ожидалось %.4f" % [hits / 700.0, p])
		check(absf(hits / 700.0 - p) <= 4.0 * sqrt(p * (1.0 - p) / 700.0), "частота с масками, житель %d" % k)


# ---------- Сцены ----------

func _load(path: String) -> Dictionary:
	var loaded := Reference.load_file(path)
	check(not loaded.has("error"), "%s: %s" % [path, loaded.get("error", "")])
	return loaded


func _test_scene(name: String) -> void:
	print(name)
	var root := ProjectSettings.globalize_path("res://").path_join(SCENES).simplify_path()
	var dir := root.path_join(name)
	var loaded := _load(dir.path_join("scene.json"))
	if loaded.has("error"):
		return
	var out := Reference.run_scene(loaded)
	same(out.violations, [], "нарушения")
	_test_remote(loaded, out)
	_test_strength_zero(dir)
	var base := JSON.stringify(Disease.run_scene(loaded.scene), "", true)
	same(JSON.stringify(Disease.run_scene(loaded.scene, [7001, 1, 90000], true), "", true) == base, true, "порции не меняют результат")
	var other: Dictionary = loaded.scene.duplicate()
	other.sweep_s = 900
	same(JSON.stringify(Disease.run_scene(other), "", true) == base, true, "частота проверок не меняет результат")
	print("указы: ", out.decrees.map(func(x): return "%s %s" % [x[1], x[3]]))
	print("заражений %d, смен из дома %d" % [out.infections.size(), out.remote.size()])
	_test_expected(dir, out)


# Пока указ действует, подходящий и соблюдающий не выезжает; остальные пропуски — из-за болезни и медицины.
func _test_remote(loaded: Dictionary, out: Dictionary) -> void:
	check(out.remote.size() >= 5, "сцена: мало смен из дома")
	var course: Dictionary = loaded.measures
	for x in loaded.moves:
		if x[2] == "depart" and x[4] == 0:
			check(not Measures.works_home(course, x[1], x[0]), "житель %d выехал на работу при удалённой: %s" % [x[1], x])
	for x in out.remote:
		check(out.skipped.has([x[0], x[1], 0]), "смена из дома %s не среди пропущенных" % [x])
		# Дома в группе семьи в тот же час.
		check(loaded.scene.presences[x[1]].any(func(p): return p[0] <= x[0] and x[0] < p[1] and loaded.scene.groups[p[2]] == "household"),
				"житель %d работает из дома, но не дома" % x[1])
	var last: int = out.remote[-1][0]
	check(loaded.moves.any(func(x): return x[2] == "depart" and x[4] == 0 and x[0] > last and out.remote.any(func(y): return y[1] == x[1])),
			"после отмены никто не вернулся на работу")


# Маски без эффекта и удалённая работа, которая никому не подходит, не меняют болезнь и поездки.
func _test_strength_zero(dir: String) -> void:
	var data: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(dir.path_join("scene.json")))
	data.measures.masks.source_factor = 1.0
	data.measures.masks.receiver_factor = 1.0
	data.measures.remote.eligible = [0, 0, 0, 0]
	var plain: Dictionary = data.duplicate()
	plain.erase("measures")
	var expected := Reference.run_scene(Reference.load_data(plain, dir))
	var loaded := Reference.load_data(data, dir)
	check(not loaded.has("error"), "мера нулевой силы: %s" % loaded.get("error", ""))
	var out := Reference.run_scene(loaded)
	for key in expected:
		same(out[key] == expected[key], true, "мера нулевой силы меняет %s" % key)


func _test_expected(dir: String, out: Dictionary) -> void:
	var parts := []
	for key in KEYS:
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
