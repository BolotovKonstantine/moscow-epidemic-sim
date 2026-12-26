extends SceneTree

# Тест эталона заражения и течения болезни (#111), game/sim/disease. Личный порог совпадает с
# логарифмом; момент заражения пары — с ручным счётом; частота заражений — с формулой
# 1 − exp(−Σλ·Δt); вспышки в семьях — с простым пошаговым перебором на другом генераторе. На сцене
# tests/scenarios/infection_mini: население сохраняется, переходы разрешены, источник заразен и рядом,
# порции продвижения, порядок регистрации и частота проверок не меняют результат, выход совпадает
# с expected.json. Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/disease_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/disease_reference.gd

const Philox := preload("res://sim/core/philox.gd")
const SceneLoader := preload("res://sim/disease/disease_scene.gd")
const Reference := preload("res://sim/disease/disease_reference.gd")

const SCENE_DIR := "../tests/scenarios/infection_mini"
const DAY := 86400
const NONE_STEP := -1000000  # перебор: не заражён

var failures := 0
var update := false


func _initialize() -> void:
	update = OS.get_cmdline_user_args().has("--update")
	_test_risk_limit()
	_test_rejects()
	_test_pair_time()
	_test_split_presence()
	_test_zero_risk()
	_test_frequency()
	_test_sources()
	_test_course()
	_test_household_outbreaks()
	var dir := ProjectSettings.globalize_path("res://").path_join(SCENE_DIR).simplify_path()
	var loaded := SceneLoader.load_file(dir.path_join("scene.json"))
	if loaded.has("error"):
		check(false, loaded.error)
	else:
		var out := Reference.run_scene(loaded.scene)
		_test_invariants(loaded.scene, out)
		_test_independence(loaded.scene, out)
		_test_expected(dir, out)
	print("FAIL: %d" % failures if failures else "OK: все проверки эталона заражения пройдены")
	quit(1 if failures else 0)


func check(condition: bool, message: String) -> void:
	if not condition:
		failures += 1
		printerr("FAIL: ", message)


# ---------- Малые сцены в коде ----------

func _constant(hours: float) -> Array:
	var q := []
	q.resize(SceneLoader.QUANTILES)
	q.fill(hours)
	return q


# Житель i всю сцену в группе member_of[i]. Источник в Ip заразен до конца сцены.
func _data(days: int, rate: float, groups: int, member_of: Array, sources: Array) -> Dictionary:
	var presences := []
	var persons := []
	for id in member_of.size():
		persons.append(0)
		presences.append({"person": id, "group": member_of[id], "from_s": 0, "to_s": DAY, "first_day": 0, "last_day": days})
	var names := []
	names.resize(groups)
	names.fill("room")
	return {
		"schema_version": 1, "name": "test", "seed": 11, "days": days, "sweep_s": 3600, "checkpoints_s": [],
		"contexts": {"room": rate},
		"infectiousness": {"Ip": 1.0, "Ia": 1.0, "Is": 1.0, "V": 1.0},
		"durations_h": {"latent": _constant(8000), "presymptomatic": _constant(8000), "asymptomatic": _constant(24),
				"symptomatic": _constant(24), "to_severe": _constant(24), "severe": _constant(24)},
		"health": [{"susceptibility": 1.0, "p_symptomatic": 0.5, "p_severe": 0.5, "p_death": 0.5}],
		"persons": persons, "groups": names, "presences": presences,
		"initial": sources.map(func(id): return {"person": id, "stage": "Ip"}),
	}


func _run(data: Dictionary) -> Dictionary:
	var loaded := SceneLoader.parse(data)
	check(not loaded.has("error"), "сцена: %s" % loaded.get("error", ""))
	var out := Reference.run_scene(loaded.scene)
	check(out.violations.is_empty(), "нарушения: %s" % [out.violations])
	return out


func _caught(out: Dictionary) -> Array:
	return out.infections.filter(func(x): return x[3] >= 0)


func _limit_of(seed: int, id: int) -> float:
	var r := Philox.draw(Philox.stream_key(seed, Reference.STREAM_TRANSMISSION), id, 0, 0, 0)
	return -log((r + 1.0) / 4294967296.0)


# ---------- Проверки ----------

func _test_risk_limit() -> void:
	for r in [0, 1, 2, 12345, 0x3FFFFFFF, 0x40000000, 0x7FFFFFFF, 0x80000000, 0xDEADBEEF, 0xFFFFFFF0]:
		var exact: float = -log((r + 1.0) / 4294967296.0) * 67108864.0
		# Округление ln 2 даёт до 14 единиц 2⁻²⁶, то есть 2·10⁻⁷ порога.
		check(absf(Reference.risk_limit(r) - exact) <= 16.0, "порог r=%d: %d вместо %f" % [r, Reference.risk_limit(r), exact])
	check(Reference.risk_limit(0xFFFFFFFF) == 1, "порог не бывает нулевым")


func _test_rejects() -> void:
	var cases := {
		"неизвестное поле": func(d): d["extra"] = 1,
		"отрицательный риск": func(d): d.contexts.room = -0.1,
		"вероятность больше 1": func(d): d.health[0].p_death = 1.5,
		"убывающие квантили": func(d): d.durations_h.severe[10] = 1,
		"латентный период короче проверки": func(d): d.durations_h.latent = _constant(0.5),
		"две группы сразу": func(d): d.presences.append({"person": 0, "group": 0, "from_s": 5, "to_s": 9, "first_day": 0, "last_day": 0}),
		"ссылка на группу": func(d): d.presences[0].group = 7,
		"нулевой пациент дважды": func(d): d.initial.append({"person": 0, "stage": "E"}),
		"другая версия": func(d): d.schema_version = 2,
	}
	for name in cases:
		var data := _data(2, 0.1, 1, [0, 0], [0])
		cases[name].call(data)
		check(SceneLoader.parse(data).has("error"), "сцена принята: %s" % name)


# Один источник, один восприимчивый: время заражения — порог / риск в час.
func _test_pair_time() -> void:
	var out := _run(_data(300, 0.02, 1, [0, 0], [0]))
	var got := _caught(out)
	check(got.size() == 1 and got[0][1] == 1 and got[0][3] == 0, "пара: одно заражение от источника: %s" % [got])
	if got.size() == 1:
		var expected := _limit_of(11, 1) / 0.02 * 3600.0
		check(absf(got[0][0] - expected) <= 2.0 + expected * 1e-4, "пара: %d с вместо %f" % [got[0][0], expected])


# Риск копится через перерывы: каждые сутки вместе только первые 6 часов.
func _test_split_presence() -> void:
	var data := _data(300, 0.08, 1, [0, 0], [0])
	data.presences[1].to_s = 6 * 3600
	var got := _caught(_run(data))
	var hours := _limit_of(11, 1) / 0.08
	var expected := (floorf(hours / 6.0) * 24.0 + fmod(hours, 6.0)) * 3600.0
	check(got.size() == 1 and absf(got[0][0] - expected) <= 5.0, "перерывы: %s вместо %f" % [got, expected])


func _test_zero_risk() -> void:
	check(_caught(_run(_data(30, 0.0, 1, [0, 0, 0], [0]))).is_empty(), "нулевая ставка заражает")
	var data := _data(30, 5.0, 1, [0, 0, 0], [0])
	data.health[0].susceptibility = 0.0
	check(_caught(_run(data)).is_empty(), "нулевая восприимчивость заражает")
	check(_caught(_run(_data(30, 5.0, 2, [0, 1, 1], [0]))).is_empty(), "заражение через другую группу")
	check(_caught(_run(_data(30, 5.0, 1, [0, 0, 0], []))).is_empty(), "заражение без источника")


# 600 одинаковых групп по 5 человек, двое заразны, 1 сутки: λ = 0,05 × 2 / 4 в час.
func _test_frequency() -> void:
	var member_of := []
	var sources := []
	for g in 600:
		for k in 5:
			if k < 2:
				sources.append(member_of.size())
			member_of.append(g)
	var got := _caught(_run(_data(1, 0.05, 600, member_of, sources)))
	_check_share("частота в группе", got.size(), 1800, 1.0 - exp(-0.05 * 2.0 / 4.0 * 24.0))


# Источники с заразностью 1 и 0,25: доля заражений от первого — 0,8.
func _test_sources() -> void:
	var member_of := []
	var initial := []
	for g in 700:
		member_of.append_array([g, g, g])
		initial.append(g * 3)
		initial.append(g * 3 + 1)
	var data := _data(20, 1.0, 700, member_of, initial)
	# Предсимптомный час не заразен, затем источник либо в Is (заразность 1), либо в Ia (0,25);
	# считаются группы, где источники разные.
	data.durations_h.presymptomatic = _constant(1)
	data.durations_h.asymptomatic = _constant(8000)
	data.durations_h.symptomatic = _constant(8000)
	data.health[0].p_severe = 0.0
	data.infectiousness = {"Ip": 0.0, "Ia": 0.25, "Is": 1.0, "V": 1.0}
	var out := _run(data)
	var branch := {}
	for x in out.transitions:
		if x[3] == "Ia" or x[3] == "Is":
			branch[x[1]] = x[3]
	var mixed := 0
	var strong := 0
	for x in _caught(out):
		var g: int = x[1] / 3
		if branch[g * 3] != branch[g * 3 + 1]:
			mixed += 1
			strong += 1 if branch[x[3]] == "Is" else 0
	check(mixed > 250, "источники: мало смешанных групп (%d)" % mixed)
	_check_share("доля источника по вкладу", strong, mixed, 0.8)


# Ветки течения у 3000 заражённых без контактов.
func _test_course() -> void:
	var member_of := range(3000)
	var data := _data(20, 0.0, 3000, member_of, member_of)
	for name in data.durations_h:
		data.durations_h[name] = _constant(24)
	data.health[0] = {"susceptibility": 1.0, "p_symptomatic": 0.6, "p_severe": 0.4, "p_death": 0.3}
	var out := _run(data)
	var into := {}
	for x in out.transitions:
		into[x[3]] = into.get(x[3], 0) + 1
	_check_share("симптомы", into["Is"], 3000, 0.6)
	_check_share("тяжёлое течение", into["V"], into["Is"], 0.4)
	_check_share("смерть", into["D"], into["V"], 0.3)
	check(into["R"] + into["D"] == 3000 and into["Ia"] + into["Is"] == 3000, "течение: исход у каждого один")


# Вспышки в семьях из 4: эталон против пошагового перебора каждого жителя (шаг 30 минут, вероятность
# 1 − exp(−λ·Δt) по состояниям на начало шага, другой генератор).
func _test_household_outbreaks() -> void:
	var homes := 1500
	var days := 25
	var member_of := []
	var sources := []
	for g in homes:
		sources.append(member_of.size())
		member_of.append_array([g, g, g, g])
	var data := _data(days, 0.02, homes, member_of, sources)
	data.durations_h.latent = _constant(24)
	data.durations_h.presymptomatic = _constant(72)
	data.infectiousness = {"Ip": 1.0, "Ia": 0.0, "Is": 0.0, "V": 0.0}
	var sizes := []
	sizes.resize(homes)
	sizes.fill(1)
	for x in _caught(_run(data)):
		sizes[x[1] / 4] += 1

	var rng := RandomNumberGenerator.new()
	rng.seed = 20261226
	var naive := []
	for g in homes:
		var caught_at := [-48, NONE_STEP, NONE_STEP, NONE_STEP]  # шаг заражения; первый заразен с шага 0
		for step in days * 48:
			var infectious := 0
			var pending := false
			for t in caught_at:
				if t != NONE_STEP:
					infectious += 1 if step >= t + 48 and step < t + 192 else 0
					pending = pending or step < t + 192
			if not pending:
				break
			if infectious == 0:
				continue
			var p := 1.0 - exp(-0.02 * infectious / 3.0 * 0.5)
			for i in 4:
				if caught_at[i] == NONE_STEP and rng.randf() < p:
					caught_at[i] = step
		naive.append(4 - caught_at.count(NONE_STEP))
	for size in [1, 2, 3, 4]:
		var a: int = sizes.count(size)
		var b := naive.count(size)
		var pooled := (a + b) / (2.0 * homes)
		var sigma := sqrt(2.0 * homes * pooled * (1.0 - pooled))
		check(absf(a - b) <= 4.0 * sigma, "семьи, заболело %d: эталон %d, перебор %d" % [size, a, b])
	print("семьи по числу заболевших 1–4: эталон %s, перебор %s" % [
			[1, 2, 3, 4].map(func(s): return sizes.count(s)), [1, 2, 3, 4].map(func(s): return naive.count(s))])

func _check_share(name: String, hits: int, total: int, p: float) -> void:
	var sigma := sqrt(p * (1.0 - p) / total)
	var share := float(hits) / total
	print("%s: %.4f, ожидалось %.4f ± %.4f (σ)" % [name, share, p, sigma])
	check(absf(share - p) <= 4.0 * sigma, "%s: %f вместо %f" % [name, share, p])


# ---------- Сцена infection_mini ----------

func _stage_at(out: Dictionary, id: int, t: int) -> String:
	var stage := "S"
	for x in out.transitions:
		if x[1] == id and x[0] < t:
			stage = x[3]
	return stage


func _group_at(scene: Dictionary, id: int, t: int) -> int:
	for p in scene.presences[id]:
		if p[0] < t and t <= p[1]:
			return p[2]
	return -1


func _test_invariants(scene: Dictionary, out: Dictionary) -> void:
	check(out.violations.is_empty(), "нарушения: %s" % [out.violations])
	check(_caught(out).size() >= 4, "сцена: мало заражений (%d)" % _caught(out).size())
	for c in out.checkpoints:
		var total := 0
		for name in c.counts:
			total += c.counts[name]
		check(total == scene.persons.size(), "t=%d: численность %d" % [c.t, total])
	var seen := {}
	for x in out.infections:
		check(not seen.has(x[1]), "житель %d заражён дважды" % x[1])
		seen[x[1]] = true
		if x[3] < 0:
			continue
		check(_group_at(scene, x[1], x[0]) == x[2] and _group_at(scene, x[3], x[0]) == x[2],
				"заражение %s: житель или источник не в группе" % [x])
		check(Reference.STAGES.find(_stage_at(out, x[3], x[0])) in [2, 3, 4, 5], "заражение %s: источник не заразен" % [x])
	check(out.infections.filter(func(x): return x[3] < 0).size() == scene.initial.size(), "нулевой пациент один")


func _test_independence(scene: Dictionary, out: Dictionary) -> void:
	var base := JSON.stringify(out, "", true)
	check(JSON.stringify(Reference.run_scene(scene, [300]), "", true) == base, "порции по 5 минут меняют результат")
	check(JSON.stringify(Reference.run_scene(scene, [7001, 1, 90000]), "", true) == base, "неровные порции меняют результат")
	check(JSON.stringify(Reference.run_scene(scene, [], true), "", true) == base, "порядок регистрации меняет результат")
	for sweep in [300, 900, DAY]:
		var other := scene.duplicate()
		other.sweep_s = sweep
		check(JSON.stringify(Reference.run_scene(other), "", true) == base, "проверка каждые %d с меняет результат" % sweep)


func _test_expected(dir: String, out: Dictionary) -> void:
	var parts := []
	for key in ["checkpoints", "infections", "transitions", "violations"]:
		var lines: Array = out[key].map(func(item): return "    " + JSON.stringify(item, "", true))
		parts.append("  \"%s\": [\n%s\n  ]" % [key, ",\n".join(lines)])
	var text := "{\n%s\n}\n" % ",\n".join(parts)
	var path := dir.path_join("expected.json")
	if update:
		var f := FileAccess.open(path, FileAccess.WRITE)
		f.store_string(text)
		f.close()
		print("записан ", path)
		return
	check(FileAccess.get_file_as_string(path) == text,
			"выход отличается от expected.json (после осознанного изменения правил — --update)")
