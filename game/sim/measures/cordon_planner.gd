extends "res://sim/mobility/mobility_planner.gd"

# Пути эталона при действующих кордонах (#140, docs/cordon.md): одно сочетание зон и открытых постов. Остановки
# зон закрыты так же, как внешние: рейс их проезжает. Рёбра дорог через границу убраны, пеший путь
# снаружи идёт вокруг зоны. Через границу — участки до поста и от него. Правила — tests/scenarios/README.md.

const Base := preload("res://sim/mobility/mobility_planner.gd")

var base: Base
var zones: Array      # выпуклые многоугольники против часовой стрелки
var open_posts: Array # {id, zone — номер в zones, pos, out, inner, outer, edge_s}
var service_s: int
var node_side: PackedInt32Array
var corners: Array = []     # вершины всех зон, если зон несколько
var corner_m: Array = []    # кратчайшие пути между ними в обход всех зон


func _init(base_value: Base, zones_value: Array, posts_value: Array, service_value: int) -> void:
	base = base_value
	zones = zones_value
	open_posts = posts_value
	service_s = service_value
	_join_corners()
	var closed: Dictionary = base.scene.duplicate()
	closed.stops = base.scene.stops.map(func(s):
		var copy: Dictionary = s.duplicate()
		copy.outside = s.outside or side(s.pos) >= 0
		return copy)
	super(closed)
	route_headway = base.route_headway
	for s in stop_transfers.size():
		stop_transfers[s] = stop_transfers[s].filter(func(x): return not _crosses_any(scene.stops[s].pos, scene.stops[x[0]].pos))
	for node in scene.road_nodes:
		node_side.append(side(node))
	for u in road_out.size():
		road_out[u] = road_out[u].filter(func(arc): return node_side[u] == node_side[arc[0]])


# ---------- Геометрия ----------

static func _turn(a: Array, b: Array, p: Array) -> float:
	return (b[0] - a[0]) * (p[1] - a[1]) - (b[1] - a[1]) * (p[0] - a[0])


# Выпуклая оболочка против часовой стрелки от наименьшей точки (x, y); лишние точки на сторонах убраны.
static func hull(points: Array) -> Array:
	var pts := points.duplicate()
	pts.sort()
	var chain := func(list: Array) -> Array:
		var out := []
		for p in list:
			while out.size() > 1 and _turn(out[-2], out[-1], p) <= 0.0:
				out.pop_back()
			out.append(p)
		out.pop_back()
		return out
	var back := pts.duplicate()
	back.reverse()
	return chain.call(pts) + chain.call(back)


static func area(polygon: Array) -> float:
	var sum := 0.0
	for i in polygon.size():
		var a: Array = polygon[i - 1]
		sum += a[0] * polygon[i][1] - polygon[i][0] * a[1]
	return sum / 2.0


# Внутри или на границе.
static func inside(polygon: Array, p: Array) -> bool:
	for i in polygon.size():
		if _turn(polygon[i - 1], polygon[i], p) < 0.0:
			return false
	return true


# Часть отрезка внутри многоугольника [t0, t1] или [] — касание границы не считается.
static func clip(polygon: Array, a: Array, b: Array) -> Array:
	var t0 := 0.0
	var t1 := 1.0
	for i in polygon.size():
		var from := _turn(polygon[i - 1], polygon[i], a)
		var to := _turn(polygon[i - 1], polygon[i], b)
		if from <= 0.0 and to <= 0.0:
			return []
		if from < 0.0:
			t0 = maxf(t0, from / (from - to))
		elif to < 0.0:
			t1 = minf(t1, from / (from - to))
	return [t0, t1] if t0 < t1 else []


# Кратчайший путь между внешними точками вокруг многоугольника — короткая из двух сторон оболочки.
static func around(polygon: Array, a: Array, b: Array) -> float:
	var ring := hull(polygon + [a, b])
	var from := ring.find(a)
	var to := ring.find(b)
	var one := 0.0
	var whole := 0.0
	var i := from
	while true:
		var next := (i + 1) % ring.size()
		var d := distance(ring[i], ring[next])
		whole += d
		i = next
		if i == from:
			break
	i = from
	while i != to:
		var next := (i + 1) % ring.size()
		one += distance(ring[i], ring[next])
		i = next
	return minf(one, whole - one)


# Номер зоны точки или NONE.
func side(p: Array) -> int:
	for z in zones.size():
		if inside(zones[z], p):
			return z
	return NONE


func _crosses_any(a: Array, b: Array) -> bool:
	return zones.any(func(z): return not clip(z, a, b).is_empty())


func walk_m(a: Array, b: Array) -> float:
	if side(a) != side(b):
		return INF
	var straight := distance(a, b)
	if side(a) != NONE or not _crosses_any(a, b):
		return straight
	if zones.size() == 1:
		return around(zones[0], a, b)
	var best := INF
	for i in corners.size():
		if _crosses_any(a, corners[i]):
			continue
		for j in corners.size():
			if not _crosses_any(corners[j], b):
				best = minf(best, distance(a, corners[i]) + corner_m[i][j] + distance(corners[j], b))
	return best


# Пути между вершинами зон: прямая, если она не задевает ни одной зоны, иначе через другие вершины.
func _join_corners() -> void:
	if zones.size() < 2:
		return
	for z in zones:
		corners.append_array(z)
	for u in corners:
		corner_m.append(corners.map(func(v): return INF if _crosses_any(u, v) else distance(u, v)))
	for k in corners.size():
		for i in corners.size():
			for j in corners.size():
				corner_m[i][j] = minf(corner_m[i][j], corner_m[i][k] + corner_m[k][j])


func cell_usable(center: Array, origin: Array) -> bool:
	return side(center) == side(origin) and (side(origin) != NONE or not _crosses_any(center, origin))


# ---------- Путь ----------

# Узел дороги по ту же сторону границы, что и точка: правило attach среди таких узлов.
func _side_node(pt: Array) -> int:
	var best := [NONE, NONE]
	var far := [INF, INF]
	for i in scene.road_nodes.size():
		if node_side[i] != side(pt):
			continue
		var d := distance(pt, scene.road_nodes[i])
		for k in [0, 1]:
			if d < far[k] and (k == 1 or main_component[i]):
				far[k] = d
				best[k] = i
	return best[0] if far[0] <= params.attach_radius_m else best[1]


func _end(e: Dictionary) -> Dictionary:
	var out := e.duplicate()
	if e.node != NONE and node_side[e.node] != side(e.pos):
		out.node = _side_node(e.pos)
	return out


# Прежний путь остаётся, если не задевает ни одну зону; иначе — новый. {"mode": "none"} — пути нет.
func plan(profile: String, from: Dictionary, to: Dictionary, q: int) -> Dictionary:
	var a := side(from.pos)
	var b := side(to.pos)
	if a != b:
		return _through_posts(profile, _end(from), _end(to), a, b, q)
	var old := base.choose(profile, from, to, q)
	return choose(profile, _end(from), _end(to), q) if _touched(old, from, to) else old


func _touched(p: Dictionary, from: Dictionary, to: Dictionary) -> bool:
	match p.mode:
		"car":
			var parking: int = (params.parking_s if from.parking else 0) + (params.parking_s if to.parking else 0)
			return road_time(_end(from).node, _end(to).node) + parking != p.time_s
		"walk":
			return _crosses_any(from.pos, to.pos) and side(from.pos) == NONE
		"transit":
			var at: Array = from.pos
			for ride in p.rides:
				for i in [ride.board, ride.alight]:
					var stop: Dictionary = scene.stops[scene.routes[ride.route].stops[i]]
					if side(stop.pos) != NONE or (i == ride.board and _crosses_any(at, stop.pos)):
						return true
					at = stop.pos
			return _crosses_any(at, to.pos)
	return false


# Через пост зоны начала и пост зоны цели; машина, если доедет, иначе пешком в зоне и любым видом снаружи.
# Наименьшая сумма времён, при равенстве — меньшие номера постов.
func _through_posts(profile: String, from: Dictionary, to: Dictionary, a: int, b: int, q: int) -> Dictionary:
	var exits := open_posts.filter(func(p): return p.zone == a) if a != NONE else [{}]
	var entries := open_posts.filter(func(p): return p.zone == b) if b != NONE else [{}]
	for car in ([true, false] if profile == "car" else [false]):
		var best := {"mode": "none"}
		for x in exits:
			for y in entries:
				var legs := _car_legs(from, to, x, y) if car else _foot_legs(from, to, x, y, q)
				if legs.is_empty():
					continue
				var passed := [x, y].filter(func(p): return not p.is_empty()).map(func(p): return p.id)
				var time: int = legs.reduce(func(sum, leg): return sum + leg.time_s, 0) + passed.size() * service_s
				if best.mode == "none" or time < best.time_s:
					best = {"mode": "cordon", "time_s": time, "legs": legs, "posts": passed}
		if best.mode != "none":
			return best
	return {"mode": "none"}


# Ребро поста проезжается половинами: до поста и после него.
func _car_legs(from: Dictionary, to: Dictionary, x: Dictionary, y: Dictionary) -> Array:
	var legs := []
	var node: int = from.node
	var extra: int = params.parking_s if from.parking else 0
	for step in [[x, "inner", "outer"], [y, "outer", "inner"]]:
		if step[0].is_empty():
			continue
		var post: Dictionary = step[0]
		var drive := road_time(node, post[step[1]])
		if drive == NONE:
			return []
		legs.append({"mode": "car", "time_s": extra + drive + post.edge_s / 2, "to": {"pos": post.pos}})
		node = post[step[2]]
		extra = post.edge_s - post.edge_s / 2
	var last := road_time(node, to.node)
	if last == NONE:
		return []
	legs.append({"mode": "car", "time_s": extra + last + (params.parking_s if to.parking else 0), "to": to})
	return legs


func _foot_legs(from: Dictionary, to: Dictionary, x: Dictionary, y: Dictionary, q: int) -> Array:
	var legs := []
	var start := from
	if not x.is_empty():
		start = _outside(x)
		legs.append(_inner_walk(from.pos, {"pos": x.pos}))
	var end := to if y.is_empty() else _outside(y)
	var middle := choose("other", start, end, q)
	middle.to = end
	legs.append(middle)
	if not y.is_empty():
		legs.append(_inner_walk(y.pos, to))
	return [] if legs.any(func(leg): return leg.mode == "none") else legs


# Точка поста лежит на границе, поэтому снаружи пеший путь начинается на метр дальше по улице.
func _outside(post: Dictionary) -> Dictionary:
	return {"pos": post.out, "node": NONE, "parking": false}


func _inner_walk(a: Array, to: Dictionary) -> Dictionary:
	var time := walk_s(distance(a, to.pos))
	return {"mode": "walk" if time <= params.walk_fallback_max_s else "none", "time_s": time, "to": to}
