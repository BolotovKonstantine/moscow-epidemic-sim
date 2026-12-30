class_name CordonDraft
extends RefCounted

# Зона, которую рисует мэр (#147), или посты действующего кордона (decree >= 0), которые он меняет. Точки
# ставит игрок, а границу, жителей и улицы для постов считает ядро (SimSession.request_cordon_preview).
# Здесь только выбор улиц.

const MAX_POINTS := 16
const DEFAULT_POSTS := 4   # game_setting: столько постов отмечено сразу

var decree := -1                     # номер кордона, чьи посты меняют; -1 — новая зона
var points := PackedVector2Array()
var polygon := PackedVector2Array()  # граница: из ответа ядра, до него — точки
var streets: Array = []              # {inner, outer, position, edge_s} из ответа ядра
var posts: Array[int] = []           # номера выбранных улиц
var standing := {}                   # улица Vector2i(inner, outer) → номер поста действующего кордона
var working := {}                    # номера постов, которые уже пропускают
var preview := {}                    # последний ответ ядра; {} — ещё не пришёл


func add_point(at: Vector2) -> bool:
	if decree >= 0 or points.size() >= MAX_POINTS:
		return false
	if polygon.size() > 2 and Geometry2D.is_point_in_polygon(at, polygon):
		return false   # граница от точки внутри не изменится
	points.append(at)
	_changed()
	return true


func remove_last_point() -> void:
	if decree < 0 and not points.is_empty():
		points.remove_at(points.size() - 1)
		_changed()


func _changed() -> void:
	preview = {}
	streets = []
	posts = []
	polygon = Geometry2D.convex_hull(points) if points.size() > 2 else points.duplicate()
	if polygon.size() > 3 and polygon[0] == polygon[-1]:
		polygon.remove_at(polygon.size() - 1)   # Godot повторяет первую точку


## Ответ ядра: граница, улицы и посты по умолчанию (у действующего кордона — его посты).
func show_preview(value: Dictionary, max_posts: int) -> void:
	preview = value
	polygon = value.polygon
	streets = value.streets
	posts = []
	if decree < 0:
		posts = spread_posts(streets, mini(DEFAULT_POSTS, max_posts))
		return
	for i in streets.size():
		if standing.has(street(i)):
			posts.append(i)


func street(i: int) -> Vector2i:
	return Vector2i(streets[i].inner, streets[i].outer)


## Ближайшая к точке улица не дальше radius_m; -1 — нет.
func street_at(at: Vector2, radius_m: float) -> int:
	var best := -1
	var distance := radius_m
	for i in streets.size():
		var d: float = at.distance_to(streets[i].position)
		if d <= distance:
			best = i
			distance = d
	return best


## Поставить или снять пост на улице; false — больше max_posts нельзя.
func toggle_post(i: int, max_posts: int) -> bool:
	if posts.has(i):
		posts.erase(i)
		return true
	if posts.size() >= max_posts:
		return false
	posts.append(i)
	return true


func post_streets() -> PackedInt32Array:
	var out := PackedInt32Array()
	for i in posts:
		out.append_array(PackedInt32Array([streets[i].inner, streets[i].outer]))
	return out


## Посты действующего кордона: какие улицы добавить и какие номера снять.
func added() -> Array[Vector2i]:
	var out: Array[Vector2i] = []
	for i in posts:
		if not standing.has(street(i)):
			out.append(street(i))
	return out


func removed() -> Array[int]:
	var kept := {}
	for i in posts:
		kept[street(i)] = true
	var out: Array[int] = []
	for key: Vector2i in standing:
		if not kept.has(key):
			out.append(standing[key])
	return out


## Последний пропускающий пост снять нельзя: новые ещё готовятся.
func keeps_working() -> bool:
	var gone := removed()
	return gone.is_empty() or working.keys().any(func(number): return not gone.has(number))


## Команды по порядку: улица Vector2i — добавить пост, номер int — снять. Постов никогда не больше max_posts.
func changes(max_posts: int) -> Array:
	var out := []
	var add := added()
	var remove := removed()
	var count := standing.size()
	while not add.is_empty() or not remove.is_empty():
		if not add.is_empty() and (count < max_posts or remove.is_empty()):
			out.append(add.pop_front())
			count += 1
		else:
			out.append(remove.pop_front())
			count -= 1
	return out


## Посты по всей границе: каждый следующий — на улице, самой далёкой от уже выбранных.
static func spread_posts(list: Array, count: int) -> Array[int]:
	var out: Array[int] = []
	while out.size() < mini(count, list.size()):
		var best := 0
		var far := -1.0
		for i in list.size():
			var nearest := INF
			for j in out:
				nearest = minf(nearest, (list[i].position as Vector2).distance_to(list[j].position))
			if not out.has(i) and nearest > far:
				best = i
				far = nearest
		out.append(best)
	return out
