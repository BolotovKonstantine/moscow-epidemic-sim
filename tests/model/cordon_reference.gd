extends SceneTree

# Тест эталона кордона (#140), game/sim/measures/cordon_*.gd и посты в game/sim/mobility: геометрия зоны, пути
# через пост и в обход — ручной счёт; пропускная способность, терпение, очередь врача и снятие зоны — на
# одном посту; зона в стороне от всех путей ничего не меняет. На сцене cordon_mini границу проходят только
# через посты, на закрытых остановках никто не садится, рейсы их проезжают, численность сходится, выход совпадает с expected.json.
# Обновить после осознанного изменения правил:
# godot --headless --path game --script ../tests/model/cordon_reference.gd -- --update
# Запуск: godot --headless --path game --script ../tests/model/cordon_reference.gd

const Geometry := preload("res://sim/measures/cordon_planner.gd")
const MobilityPlanner := preload("res://sim/mobility/mobility_planner.gd")
const Measures := preload("res://sim/measures/measures_reference.gd")
const Mobility := preload("res://sim/mobility/mobility_reference.gd")
const MobilityScene := preload("res://sim/mobility/mobility_scene.gd")
const Reference := preload("res://sim/disease/epidemic_reference.gd")

const SCENES := "../tests/scenarios"
const DAY := 86400
const HOUR := 3600
const NEVER := 1 << 60
const KEYS := ["absent", "budget", "checkpoints", "compliance", "cordon", "decrees", "departures", "estimates", "infections", "medicine",
		"remote", "skipped", "transitions", "violations", "work"]

var failures := 0
var scenes_dir: String


func _initialize() -> void:
	scenes_dir = ProjectSettings.globalize_path("res://").path_join(SCENES).simplify_path()
	_test_geometry()
	_test_paths()
	_test_queue()
	_test_priority_and_lift()
	_test_clinic_after_lift()
	_test_far_zone()
	_test_decrees()
	_test_scene()
	print("FAIL: %d" % failures if failures else "OK: все проверки эталона кордона пройдены")
	quit(1 if failures else 0)


func check(condition: bool, message: String) -> void:
	if not condition:
		failures += 1
		printerr("FAIL: ", message)


func same(got: Variant, expected: Variant, message: String) -> void:
	check(got == expected, "%s: %s вместо %s" % [message, got, expected])


# ---------- Геометрия и пути ----------

const SQUARE := [[0.0, 0.0], [100.0, 0.0], [100.0, 100.0], [0.0, 100.0]]


func _test_geometry() -> void:
	same(Geometry.hull([[0.0, 100.0], [50.0, 50.0], [100.0, 0.0], [0.0, 0.0], [50.0, 0.0], [100.0, 100.0]]), SQUARE, "оболочка")
	same(Geometry.area(SQUARE), 10000.0, "площадь")
	check(Geometry.inside(SQUARE, [100.0, 50.0]) and not Geometry.inside(SQUARE, [100.5, 50.0]), "граница — внутри")
	same(Geometry.clip(SQUARE, [-100.0, 50.0], [300.0, 50.0]), [0.25, 0.5], "отрезок через зону")
	same(Geometry.clip(SQUARE, [-100.0, 100.0], [300.0, 100.0]), [], "вдоль стороны — не пересекает")
	same(Geometry.clip(SQUARE, [-100.0, 0.0], [0.0, -100.0]), [], "мимо угла")
	# Из (−100, 25) в (200, 25): снизу до углов (0, 0) и (100, 0) короче, чем сверху.
	check(absf(Geometry.around(SQUARE, [-100.0, 25.0], [200.0, 25.0]) - (100.0 + 2.0 * sqrt(100.0 * 100.0 + 25.0 * 25.0))) < 1e-9, "обход")
	# Две зоны 400 × 2000 м поперёк пути: общий обход идёт вдоль их верхних сторон.
	var box := func(x: float) -> Array: return [[x - 200.0, -1000.0], [x + 200.0, -1000.0], [x + 200.0, 1000.0], [x - 200.0, 1000.0]]
	var pair := Geometry.new(MobilityPlanner.new(_scene([])), [box.call(-1000.0), box.call(1000.0)], [], 9)
	check(absf(pair.walk_m([-2000.0, 0.0], [2000.0, 0.0]) - (2400.0 + 2.0 * sqrt(800.0 * 800.0 + 1000.0 * 1000.0))) < 1e-6, "обход двух зон")
	check(Measures._overlap(SQUARE, [[100.0, 0.0], [200.0, 0.0], [200.0, 50.0]]) and not Measures._overlap(SQUARE, [[101.0, 0.0], [200.0, 0.0], [200.0, 50.0]]), "касание зон — пересечение")


# Дорога вдоль оси x: узлы 0, 1000, 2000, 3000 м и объезд 0 → (0, 2000) → (3000, 2000) → 3000. 1 м/с для
# машины (3,6 км/ч), пешком 1 м/с без извилистости. Зона x от 900 до 2500, |y| ≤ 500: внутри узлы 1000 и 2000.
func _scene(residents: Array) -> Dictionary:
	var edge := func(a: int, b: int, length: int) -> Dictionary: return {"from": a, "to": b, "length_m": length, "speed_kmh": 3.6, "oneway": false}
	return {
		"name": "cordon", "seed": 1, "duration_s": DAY, "checkpoints_s": [],
		"params": {"walk_speed_mps": 1.0, "walk_detour": 1.0, "parking_s": 10, "attach_radius_m": 500.0, "access_radius_m": 300.0,
				"access_stops_max": 8, "transfer_radius_m": 250.0, "cell_size_m": 250.0, "board_penalty_s": 0, "max_wait_s": 1800,
				"walk_only_max_s": 4000, "walk_fallback_max_s": 4800, "demand_load_bp": 0},
		"periods": [{"name": "day", "start_s": 0}], "modes": {},
		"road_nodes": [[0.0, 0.0], [1000.0, 0.0], [2000.0, 0.0], [3000.0, 0.0], [0.0, 2000.0], [3000.0, 2000.0]],
		"road_edges": [edge.call(0, 1, 1000), edge.call(1, 2, 1000), edge.call(2, 3, 1000), edge.call(0, 4, 2000), edge.call(4, 5, 3000), edge.call(5, 3, 2000)],
		"buildings": [[0.0, 10.0], [1000.0, 10.0], [2000.0, 10.0], [3000.0, 10.0], [950.0, 10.0]],
		"stops": [], "stop_areas": [], "routes": [], "gateways": [], "residents": residents,
	}


func _resident(home: int, place: int, profile := "other") -> Dictionary:
	return {"home": home, "profile": profile, "place": {"building": place}, "arrive_by_s": 9 * HOUR, "leave_at_s": 18 * HOUR}


func _cordon(passes: Dictionary, posts: Array, from := 0, to := NEVER) -> Dictionary:
	return {"rules": {"service_s": 9, "patience_s": 60, "passes": passes},
			"zones": [{"polygon": [[900.0, -500.0], [2500.0, -500.0], [2500.0, 500.0], [900.0, 500.0]], "from": from, "to": to}],
			"posts": posts.map(func(e): return {"zone": 0, "edge": e, "from": from, "to": NEVER})}


func _test_paths() -> void:
	var scene := _scene([])
	scene.cordon = _cordon({}, [0, 2])
	var sim = Mobility.new(scene)
	var regime = sim.cordon.regime(0)
	var trip := func(profile: String, a: int, b: int) -> Dictionary:
		return regime.plan(profile, sim.planner.endpoint_building(a), sim.planner.endpoint_building(b), 0)
	same(sim.cordon.posts.map(func(p): return [p.pos[0], p.out[0], p.inner, p.outer]), [[900.0, 899.0, 1, 0], [2500.0, 2501.0, 2, 3]], "точки постов")
	# Насквозь на машине: объезд 7000 м вместо 3000; пешком — вокруг углов зоны.
	same(trip.call("car", 0, 3).time_s, 7020, "объезд на машине")
	var around := sqrt(900.0 * 900.0 + 490.0 * 490.0) + 1600.0 + sqrt(500.0 * 500.0 + 490.0 * 490.0)
	same(trip.call("other", 0, 3), {"mode": "walk", "time_s": int(floorf(around + 0.5))}, "обход пешком")
	same(trip.call("other", 1, 2), {"mode": "walk", "time_s": 1000}, "внутри зоны — как прежде")
	same(trip.call("car", 1, 2).time_s, 1020, "внутри зоны на машине")
	# Через пост 0: 10 + 500 до поста, проверка 9, 500 + 10 после.
	var car: Dictionary = trip.call("car", 0, 1)
	same([car.mode, car.time_s, car.posts, car.legs.map(func(x): return x.time_s)], ["cordon", 1029, [0], [510, 510]], "машина через пост")
	var foot: Dictionary = trip.call("other", 2, 3)
	same([foot.posts, foot.legs.map(func(x): return x.time_s)], [[1], [500, 499]], "пешком через пост")
	# Здание у границы привязано к узлу внутри; без постов пути через границу нет.
	same(trip.call("car", 4, 2).time_s, 1020, "узел по свою сторону")
	scene.cordon = _cordon({}, [])
	sim = Mobility.new(scene)
	same(sim.cordon.regime(0).plan("car", sim.planner.endpoint_building(0), sim.planner.endpoint_building(1), 0), {"mode": "none"}, "без постов")
	regime = sim.cordon.regime(0)
	check(regime.cell_usable([0.0, 0.0], [100.0, 0.0]) and regime.cell_usable([1000.0, 0.0], [1100.0, 0.0]), "дерево от центра ячейки")
	check(not regime.cell_usable([800.0, 0.0], [1000.0, 0.0]) and not regime.cell_usable([800.0, 0.0], [2600.0, 0.0]), "зона между центром и точкой")


# ---------- Посты ----------

func _events(out: Dictionary, kinds: Array) -> Array:
	return out.log.filter(func(x): return x[2] in kinds)


# 12 человек с пропуском приходят к посту вместе: по одному за 9 с в порядке ID; терпение 60 с — у тех,
# кого не взяли на проверку до 60-й секунды. Домой ждут все.
func _test_queue() -> void:
	var people := []
	var passes := {}
	for i in 12:
		people.append(_resident(0, 1))
		passes[i] = true
	passes.erase(5)
	var scene := _scene(people)
	scene.cordon = _cordon(passes, [0])
	var out := Mobility.run_scene(scene)
	same(out.violations, [], "очередь: нарушения")
	same(_events(out, ["denied"]).map(func(x): return x.slice(1)), [[5, "denied", "pass"]], "без пропуска")
	var morning := _events(out, ["post_queue"]).filter(func(x): return x[0] < 12 * HOUR)
	var t: int = morning[0][0]
	check(morning.size() == 11 and morning.all(func(x): return x[0] == t), "к посту пришли вместе: %s" % [morning])
	same(_events(out, ["post_pass"]).filter(func(x): return x[0] < 12 * HOUR).map(func(x): return [x[0] - t, x[1]]),
			[[9, 0], [18, 1], [27, 2], [36, 3], [45, 4], [54, 6], [63, 7]], "по одному за 9 с")
	same(_events(out, ["post_cancel"]).map(func(x): return [x[0] - t, x[1]]), [[60, 8], [60, 9], [60, 10], [60, 11]], "терпение")
	# Вернулись тем же путём без времени ожидания.
	same(_events(out, ["returned"]).map(func(x): return x[0] - t - 60), [899, 899, 899, 899], "возвращение")
	same(_events(out, ["post_pass"]).filter(func(x): return x[0] > 12 * HOUR).size(), 7, "домой прошли все")
	same(out.log.filter(func(x): return x[2] == "arrive" and x[3] == "home").size(), 7, "домой вернулись все")


# К врачу — раньше остальных, начатую проверку не прерывают; снятие зоны пропускает всех сразу.
func _test_priority_and_lift() -> void:
	var people := []
	var passes := {}
	for i in 5:
		people.append(_resident(0, 1))
		passes[i] = true
	var scene := _scene(people)
	scene.cordon = _cordon(passes, [0], 0, 9 * HOUR)
	var sim = Mobility.new(scene)
	sim.advance_to(9 * HOUR - 30)
	for x in [[4, 0], [3, 0], [2, 4], [1, 4], [0, 0]]:
		sim.trip_plan[x[0]] = sim.cordon.regime(0).plan("other", sim.planner.endpoint_building(0), sim.planner.endpoint_building(1), 0)
		sim.trip_which[x[0]] = x[1]
		sim.stage[x[0]] = 0
		sim.next_event[x[0]] = -1
		sim.trip_start[x[0]] = sim.now
	sim.log.clear()
	sim._reach_post(4, 0)
	sim.advance_to(sim.now + 5)
	for id in [3, 2, 0]:
		sim._reach_post(id, 0)
	var counts: Dictionary = sim.snapshot().counts
	same([counts.post, counts.values().reduce(func(a, b): return a + b)], [4, 5], "снимок с очередью у поста")
	sim.advance_to(9 * HOUR + 50)
	var passed: Array = sim.log.filter(func(x): return x[2] == "post_pass")
	same(passed.map(func(x): return [x[0] - 9 * HOUR, x[1]]), [[-21, 4], [-12, 2], [-3, 0], [0, 3]], "врач первым, снятие зоны")
	check(sim.posts[0].queue.is_empty() and sim.posts[0].serving == -1, "после снятия у поста никого")


# К врачу записались при кордоне, поехали после снятия: путь обычный, без объезда и поста.
func _test_clinic_after_lift() -> void:
	var scene := _scene([_resident(0, 1)])  # без пропуска, поэтому утром дома
	scene.cordon = _cordon({}, [0], 0, 9 * HOUR)
	var sim = Mobility.new(scene)
	var ends := [sim.planner.endpoint_building(0), sim.planner.endpoint_building(1)]
	var there: Dictionary = sim.route(0, "other", ends[0], ends[1], 0)
	var back: Dictionary = sim.route(0, "other", ends[1], ends[0], 0)
	check(there.has("legs") and back.has("legs"), "запись при кордоне — через пост")
	sim.set_errands([{"id": 0, "begin_s": 10 * HOUR, "depart_s": 10 * HOUR, "by_s": 11 * HOUR, "until_s": 11 * HOUR + 1800,
			"building": 1, "there": there, "back": back, "periods": [0, 0]}])
	sim.advance_to(DAY)
	var trips: Array = sim.log.filter(func(x): return x[0] >= 10 * HOUR and x[0] < 13 * HOUR)
	same(trips.map(func(x): return [x[0] - 10 * HOUR, x[2]]), [[0, "depart"], [1000, "arrive"], [HOUR + 1800, "depart"], [HOUR + 2800, "arrive"]], "к врачу после снятия")


# Зона, которую не задевает ни один путь, ничего не меняет.
func _test_far_zone() -> void:
	var scene: Dictionary = MobilityScene.load_file(scenes_dir.path_join("mobility_mini/scene.json")).scene
	var plain := Mobility.run_scene(scene)
	scene.cordon = {"rules": {"service_s": 9, "patience_s": 60, "passes": {}}, "posts": [],
			"zones": [{"polygon": [[9000.0, 0.0], [9500.0, 0.0], [9500.0, 500.0]], "from": 12 * HOUR, "to": 20 * HOUR}]}
	var out := Mobility.run_scene(scene)
	for key in ["log", "intervals", "plans"]:
		same(out[key] == plain[key], true, "зона в стороне меняет %s" % key)


# ---------- Указы ----------

func _test_decrees() -> void:
	var data: Dictionary = JSON.parse_string(FileAccess.get_file_as_string(scenes_dir.path_join("cordon_mini/scene.json"))).measures
	var mobility: Dictionary = MobilityScene.load_file(scenes_dir.path_join("mobility_mini/scene.json")).scene
	var north: Array = data.decrees[0].polygon
	var issue := func(t: int, posts := [14]) -> Dictionary: return {"time_s": t, "measure": "cordon", "action": "issue", "polygon": north, "posts": posts}
	var command := func(t: int, action: String, more := {}) -> Dictionary:
		var c := {"time_s": t, "measure": "cordon", "action": action, "decree": 0}
		c.merge(more)
		return c
	for bad in [issue.call(0, [7]), issue.call(0, [0]), issue.call(0, []), command.call(0, "move")]:
		data.decrees = [bad]
		check(Measures.parse(data, mobility).has("error"), "указ принят: %s" % [bad])
	data.budget.start = 4.3
	data.budget.income = 0
	data.decrees = [issue.call(HOUR), issue.call(2 * HOUR), command.call(DAY, "add_post", {"edge": 8}), command.call(DAY, "remove_post", {"post": 0}),
			command.call(2 * DAY + HOUR, "add_post", {"edge": 8}), command.call(2 * DAY + 2 * HOUR, "remove_post", {"post": 0}),
			command.call(2 * DAY + 8 * HOUR, "remove_post", {"post": 0})]
	var m := Measures.parse(data, mobility)
	check(not m.has("error"), "указы кордона: %s" % m.get("error", ""))
	var profiles := []
	profiles.resize(24)
	profiles.fill(5)
	var out := Measures.run(m, 3, profiles, 6 * DAY)
	same(out.log, [
			[HOUR, "issued", 0, "cordon", 1800], [2 * HOUR, "refused", 1, "cordon", 1800],
			[DAY, "post_added", 0, "cordon", 1300], [DAY, "post_removed", 0, "cordon", 1300],
			[2 * DAY, "in_force", 0, "cordon", 1100],
			[2 * DAY + HOUR, "refused", 0, "cordon", 1100], [2 * DAY + 2 * HOUR, "refused", 0, "cordon", 1100],
			[2 * DAY + 8 * HOUR, "refused", 0, "cordon", 1100],
	], "журнал кордона")
	same(out.cordon.zones.map(func(z): return [z.from, z.to]), [[2 * DAY, NEVER]], "сроки зоны")
	same(out.budget.map(func(x): return x[2]), [0, 200, 200, 200, 200], "содержание")


# ---------- Сцена ----------

func _test_scene() -> void:
	var dir := scenes_dir.path_join("cordon_mini")
	var loaded := Reference.load_file(dir.path_join("scene.json"))
	if loaded.has("error"):
		check(false, loaded.error)
		return
	var out := Reference.run_scene(loaded)
	same(out.violations, [], "нарушения")
	var spec: Dictionary = loaded.measures.cordon
	var mobility: Dictionary = MobilityScene.load_file(scenes_dir.path_join("mobility_mini/scene.json")).scene
	var kinds := {}
	for x in out.cordon:
		var name: String = x[2] + ("/" + x[3] if x[3] is String else "")
		kinds[name] = kinds.get(name, 0) + 1
	print("события кордона: ", kinds, ", заражений ", out.infections.size())
	for name in ["denied/pass", "post_pass", "post_cancel"]:
		check(kinds.get(name, 0) >= 1, "сцена: нет события %s" % name)
	var side := func(p: Array, t: int) -> int:
		for z in spec.zones.size():
			if spec.zones[z].from <= t and t < spec.zones[z].to and Geometry.inside(spec.zones[z].polygon, p):
				return z
		return -1
	var home := func(id: int) -> Array: return mobility.buildings[mobility.residents[id].home]
	var place := func(id: int) -> Array:
		var p: Dictionary = mobility.residents[id].place
		return mobility.buildings[p.building] if p.has("building") else mobility.gateways[p.gateway].pos
	# Каждая поездка, начатая при кордоне: проверок столько, сколько границ между началом и целью.
	var open := {}
	var checked := 0
	var through := 0
	for x in loaded.moves:
		var id: int = x[1]
		match x[2]:
			"depart":
				open[id] = {"t": x[0], "which": x[4], "passes": 0, "free": open.get(id, {}).get("free_at", -1) == x[0]}
				if x.size() > 5:
					open[id].clinic = mobility.buildings[x[5]]
			"free":
				open[id] = {"free_at": x[0]}
			"post_pass":
				open[id].passes += 1
			"arrive":
				var trip: Dictionary = open[id]
				var ends := [home.call(id), place.call(id)] if trip.which <= 1 else [home.call(id), trip.get("clinic", [])]
				if ends[1].is_empty():
					continue
				var a: int = side.call(ends[0], trip.t)
				var b: int = side.call(ends[1], trip.t)
				var borders := 0 if a == b else int(a >= 0) + int(b >= 0)
				check(trip.passes == (0 if trip.free else borders), "поездка %s жителя %d: границ %d" % [trip, id, borders])
				checked += int(borders > 0)
			"board":
				for z in spec.zones:
					if open[id].t < z.from or x[0] >= z.to:
						continue
					var stop := _stop_of(loaded.moves, mobility, x)
					check(stop.is_empty() or not Geometry.inside(z.polygon, stop), "закрытая остановка: %s" % [x])
	check(checked >= 30, "сцена: мало поездок через границу (%d)" % checked)
	# Метро проезжает закрытую станцию (1500, 0) второй зоны.
	for x in loaded.moves:
		if x[2] == "queue" and x[3] == 0 and x[0] > spec.zones[1].from and x[0] < spec.zones[1].to and x[4] == 0:
			through += 1
	check(through >= 1, "сцена: никто не проехал зону на метро")
	# Пост пропускает не чаще одного за service_s, кроме снятия зоны.
	var last := {}
	for x in out.cordon:
		if x[2] == "post_pass" and x[0] != spec.zones[spec.posts[x[3]].zone].to:
			check(x[0] - last.get(x[3], -NEVER) >= spec.rules.service_s, "пост %d пропустил слишком быстро: %s" % [x[3], x])
			last[x[3]] = x[0]
	for x in out.cordon:
		if x[2] == "denied" and x[3] == "pass":
			check(not spec.rules.passes.has(x[1]), "отказ при пропуске: %s" % [x])
	_test_expected(dir, out)


# Остановка посадки — из последней записи очереди.
func _stop_of(moves: Array, mobility: Dictionary, x: Array) -> Array:
	var at := []
	for y in moves:
		if y[0] > x[0]:
			break
		if y[1] == x[1] and y[2] == "queue":
			at = mobility.stops[mobility.routes[y[3]].stops[y[4]]].pos
	return at


func _test_expected(dir: String, out: Dictionary) -> void:
	var parts := []
	for key in KEYS:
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
