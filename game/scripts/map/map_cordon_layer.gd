class_name MapCordonLayer
extends Node2D

# Кордоны на карте (#147): зоны и посты действующих и готовящихся указов из снимка и зона, которую мэр рисует
# (CordonDraft). Только показ: границы и посты приходят из ядра. Толщина и размеры — в пикселях.

var decrees: Array = []        # кордоны снимка: {polygon, posts, active}
var draft: CordonDraft = null  # рисуемая зона; null — нет
var _mpp := 1.0


func _init() -> void:
	name = "Cordons"


func show_snapshot(snapshot: Dictionary) -> void:
	var list: Array = (snapshot.get("measures", {}) as Dictionary).get("decrees", [])
	var next := list.filter(func(d): return d.measure == "cordon")
	if next.is_empty() and decrees.is_empty():
		return
	decrees = next
	queue_redraw()


func show_draft(value: CordonDraft) -> void:
	draft = value
	queue_redraw()


func set_meters_per_pixel(mpp: float) -> void:
	_mpp = mpp
	if draft != null or not decrees.is_empty():
		queue_redraw()


func _draw() -> void:
	for d: Dictionary in decrees:
		if draft != null and draft.decree == int(d.index):
			continue
		_zone(d.polygon, MapTheme.CORDON, d.active)
		for p: Dictionary in d.posts:
			if not p.removed or p.waiting > 0:
				_mark(p.position, MapTheme.CORDON_POST_PX, MapTheme.CORDON if p.working else MapTheme.POINT_OUTLINE, MapTheme.CORDON)
	if draft == null:
		return
	_zone(draft.polygon, MapTheme.CORDON_DRAFT, true)
	for i in draft.streets.size():
		if not draft.posts.has(i):
			_mark(draft.streets[i].position, MapTheme.CORDON_STREET_PX, MapTheme.POINT_OUTLINE, MapTheme.CORDON_DRAFT)
	for i: int in draft.posts:
		_mark(draft.streets[i].position, MapTheme.CORDON_POST_PX, MapTheme.CORDON_DRAFT, MapTheme.POINT_OUTLINE)
	if draft.decree < 0:
		for p in draft.points:
			var half := MapTheme.CORDON_POINT_PX * _mpp
			draw_rect(Rect2(p - Vector2(half, half), Vector2(half, half) * 2.0), MapTheme.CORDON_DRAFT)


func _zone(polygon: PackedVector2Array, color: Color, solid: bool) -> void:
	if polygon.size() < 2:
		return
	if polygon.size() > 2:
		draw_colored_polygon(polygon, Color(color, MapTheme.CORDON_FILL_ALPHA))
	var width := MapTheme.CORDON_WIDTH_PX * _mpp
	for i in polygon.size():
		var a := polygon[i]
		var b := polygon[(i + 1) % polygon.size()]
		if solid:
			draw_line(a, b, color, width)
		else:
			draw_dashed_line(a, b, color, width, 8.0 * _mpp)


func _mark(at: Vector2, radius_px: float, fill: Color, outline: Color) -> void:
	draw_circle(at, (radius_px + 1.5) * _mpp, outline)
	draw_circle(at, radius_px * _mpp, fill)
