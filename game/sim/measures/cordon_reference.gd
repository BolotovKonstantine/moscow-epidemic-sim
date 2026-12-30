extends RefCounted

# Кордоны сцены во времени (#140, docs/cordon.md): какие зоны и посты действуют, кому можно на работу и
# какой планировщик строит пути. Движение и очереди постов — mobility_reference.gd. Вход собирает
# measures_reference.gd из указов: {rules: {service_s, patience_s, passes: {житель: true}}, zones: [{polygon, from,
# to}], posts: [{zone, edge, from, to}]}; пост берёт новые поездки в [from, to), стоит до снятия зоны.

const Planner := preload("res://sim/measures/cordon_planner.gd")

var rules: Dictionary
var zones: Array
var posts: Array = []    # с точкой на границе и узлами ребра
var changes: Array = []  # времена, когда меняются зоны или посты
var _planner
var _regimes := {}


func _init(planner, spec: Dictionary) -> void:
	_planner = planner
	rules = spec.rules
	zones = spec.zones
	var times := {}
	for z in zones:
		times[z.from] = true
		times[z.to] = true
	for i in spec.posts.size():
		var post: Dictionary = spec.posts[i].duplicate()
		post.id = i
		post.merge(crossing(planner.scene, zones[post.zone].polygon, post.edge))
		posts.append(post)
		for t in [post.from, post.to]:
			if t > zones[post.zone].from and t < zones[post.zone].to:
				times[t] = true
	changes = times.keys()
	changes.sort()


# Пересечение двусторонней улицы с границей: точка, метр наружу, узлы и время ребра; {} — поста тут быть не может.
static func crossing(scene: Dictionary, polygon: Array, edge: int) -> Dictionary:
	if edge < 0 or edge >= scene.road_edges.size() or scene.road_edges[edge].oneway:
		return {}
	var e: Dictionary = scene.road_edges[edge]
	var a: Array = scene.road_nodes[e.from]
	var b: Array = scene.road_nodes[e.to]
	if Planner.inside(polygon, a) == Planner.inside(polygon, b):
		return {}
	var inner: int = e.from if Planner.inside(polygon, a) else e.to
	var outer: int = e.to if inner == e.from else e.from
	var p: Array = scene.road_nodes[inner]
	var q: Array = scene.road_nodes[outer]
	var part := Planner.clip(polygon, p, q)
	var u: float = part[1] if not part.is_empty() else 0.0
	var out := minf(1.0, u + 1.0 / Planner.distance(p, q))
	var at := func(k: float) -> Array: return [p[0] + (q[0] - p[0]) * k, p[1] + (q[1] - p[1]) * k]
	return {"pos": at.call(u), "out": at.call(out), "inner": inner, "outer": outer,
			"edge_s": Planner.travel_s(e.length_m, e.speed_kmh)}


func active(t: int) -> bool:
	return zones.any(func(z): return z.from <= t and t < z.to)


# Планировщик действующего сочетания зон и постов; null — кордонов нет.
func regime(t: int):
	var numbers := range(zones.size()).filter(func(i): return zones[i].from <= t and t < zones[i].to)
	if numbers.is_empty():
		return null
	var open := posts.filter(func(p): return numbers.has(p.zone) and p.from <= t and t < p.to)
	var key := [numbers, open.map(func(p): return p.id)]
	if not _regimes.has(key):
		_regimes[key] = Planner.new(_planner, numbers.map(func(i): return zones[i].polygon), open.map(func(p):
			var copy: Dictionary = p.duplicate()
			copy.zone = numbers.find(p.zone)
			return copy), rules.service_s)
	return _regimes[key]


# На работу через границу — по пропуску; место на своей стороне доступно всем.
func may_work(planner, id: int, ends: Array) -> bool:
	return planner.side(ends[0].pos) == planner.side(ends[1].pos) or rules.passes.has(id)
