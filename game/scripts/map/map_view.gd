class_name MapView
extends Node2D

# Карта города из набора участков (#12, #14): обзор региона загружен всегда, подробные участки
# уровня текущего масштаба подгружает MapTileStreamer по видимой области с запасом и ограниченным
# кешем. Камера с панорамированием и зумом. 1 единица сцены = 1 м плоскости карты, ось Y вниз.
# Выбор здания (#15): клик без перетаскивания на уровне подробности 2 выбирает здание из
# загруженных участков 2 км (правило попадания — MapPick); выбор хранит копию контура и значений
# карточки и переживает выгрузку участка.
# Слои (#16): set_layer переключает слои по данным пакета без перезагрузки участков — режим общего
# материала зданий, видимость классов линий, узлы линий маршрутов и слои обзора (MapDataOverlay).
# Жители сейчас (#46) — слой people (MapPeopleLayer): точки снимка городской сессии вблизи и агрегаты
# участков 2 км на общем виде; доступен, пока идёт сессия; вид карты меняет только запрос снимка.

signal view_changed(meters_per_pixel: float, level: int)
signal tiles_changed
signal selection_changed(selection: Dictionary)   # {} — выбор снят
signal person_changed(id: int, candidates: PackedInt32Array)   # выбранный житель (#47); -1 — выбор снят
signal layers_changed

# Слои в порядке переключателя; functions и population перекрашивают здания и исключают друг друга.
const LAYER_NAMES := ["functions", "population", "roads", "transit", "facilities", "zones", "boundary", "people"]
const ROAD_CLASSES := ["service", "pedestrian", "residential", "tertiary", "secondary", "primary", "trunk", "motorway"]
const BOUNDARY_CLASSES := ["boundary_moscow", "boundary_region"]

const ZOOM_STEP := 1.25
const PAN_GESTURE_PX := 10.0   # пикселей на единицу delta жеста прокрутки трекпада
const FIT_MARGIN := 1.05
const BBOX_TOLERANCE_M := 1.0   # охват в заголовке считается в float64, вершины — во float32
const OVERVIEW := Vector3i.ZERO
const CLICK_SLOP_PX := 6.0   # нажатие, сдвинутое дальше, — перетаскивание, а не выбор

var index: MapIndex
var streamer: MapTileStreamer
var meters_per_pixel := 1.0
var max_meters_per_pixel := 500.0
var region_rect := Rect2()
var load_stats: Dictionary = {}   # загрузка обзора: usec, static_bytes, tiles, errors
var selection: Dictionary = {}    # выбранное здание: {id, attributes, outlines, area_m2}; {} — нет
var person_id := -1               # выбранный житель (#47) или -1; выбор здания и жителя взаимоисключающие
var person_candidates := PackedInt32Array()   # жители под последним кликом (перекрывающиеся точки)
var layers := {"functions": false, "population": false, "roads": true, "transit": false, "facilities": false,
	"zones": false, "boundary": true, "people": true}
var overlay := MapDataOverlay.new()
var people := MapPeopleLayer.new()
var cordons := MapCordonLayer.new()

var click_tool := Callable()      # рисование зоны (#147): клик по карте получает он (точка карты), а не выбор

var _line_style: MapLineStyle
var _transit_style: MapLineStyle
var _building_style: MapBuildingStyle
var _transit_lines := false   # хоть в одном участке индекса есть линии маршрутов (MapIndex: counts.transit)
var _style: Dictionary = {}
var _views: Dictionary = {}   # Vector3i(уровень, x, y) → MapTileView: обзор и загруженные участки
var _camera := Camera2D.new()
var _label_canvas := CanvasLayer.new()
var _labels := MapLabelLayer.new()
var _dragging := false
var _press_position := Vector2.ZERO
var _press_moved := false
var _left_pressed := false   # нажатие левой кнопки началось на карте (не на карточке)
var _highlight := SelectionHighlight.new()


func _init() -> void:
	_camera.name = "Camera"
	add_child(_camera)
	_label_canvas.name = "LabelCanvas"
	_labels.name = "Labels"
	_label_canvas.add_child(_labels)
	add_child(_label_canvas)
	overlay.name = "DataOverlay"
	overlay.z_index = (MapTile.MAX_LEVEL + 1) * MapTileView.LEVEL_Z_STEP   # над всеми участками
	add_child(overlay)
	people.z_index = overlay.z_index   # агрегаты — как заливка зон, точки — под остановками и учреждениями
	add_child(people)
	cordons.z_index = people.z_index
	add_child(cordons)
	# Остановка или замена сессии: выбор жителя снимается и на карте, и в карточке.
	people.selection_reset.connect(_on_selection_reset)
	people.person_located.connect(_on_person_located)
	_highlight.name = "Selection"
	_highlight.z_index = (MapTile.MAX_LEVEL + 2) * MapTileView.LEVEL_Z_STEP   # над участками и слоями обзора
	add_child(_highlight)


func _ready() -> void:
	_camera.make_current()
	get_viewport().size_changed.connect(_on_viewport_resized)


func _process(_delta: float) -> void:
	if streamer != null and streamer.poll():
		_apply_visibility()
		tiles_changed.emit()


func _exit_tree() -> void:
	if streamer != null:
		streamer.wait_all()


## Окно изменило размер: пересчитать предел отдаления под новый размер, заново ограничить камеру
## и разложить подписи.
func _on_viewport_resized() -> void:
	if _views.is_empty():
		return
	_update_zoom_limit()
	_set_scale(meters_per_pixel)
	_clamp_camera()
	_view_moved()


## Открыть набор участков и загрузить обзор региона; подробные участки подгружаются по камере.
## Возвращает пустую строку или текст ошибки (игра не падает). cache_limit — байт на кеш участков.
func load_map(map_dir: String, cache_limit := MapTileStreamer.DEFAULT_LIMIT_MB << 20) -> String:
	var started := Time.get_ticks_usec()
	var static_before := OS.get_static_memory_usage()
	index = MapIndex.open(map_dir)
	if not index.error.is_empty():
		return index.error
	_line_style = MapLineStyle.make(index.classes.get("line", []))
	_transit_style = MapLineStyle.make(index.classes.get("transit", []), MapTheme.transit_style)
	if _line_style == null or _transit_style == null:
		return "Классов линий больше, чем поддерживает шейдер"
	if index.classes.get("building", []).size() > MapBuildingStyle.MAX_CLASSES:
		return "Классов зданий больше, чем поддерживает шейдер"
	_building_style = MapBuildingStyle.make(index.classes.get("building", []))
	_transit_lines = index.tiles.any(func(entry): return entry.transit_lines > 0)
	var palette := PackedColorArray()
	for cls_name: String in index.classes.get("area", []):
		palette.append(MapTheme.area_color(cls_name))
	_labels.set_classes(index.classes.get("label", []))
	_style = {"line_casing": _line_style.casing, "line_fill": _line_style.fill, "bridge_casing": _line_style.bridge_casing,
		"transit_casing": _transit_style.casing,
		"transit_fill": _transit_style.fill, "building": _building_style.material}
	var tile := index.load_tile(index.tiles_of_level(0)[0])
	var problem := tile.error
	if problem.is_empty():
		var attached: Variant = _attach(tile, MapTileView.prepare(tile, palette))
		problem = attached if attached is String else ""
	if problem.is_empty():
		overlay.build(tile)   # слои обзора (#16) — часть обязательной загрузки, входят в замер
	load_stats = {
		"usec": Time.get_ticks_usec() - started,
		"static_bytes": OS.get_static_memory_usage() - static_before,
		"tiles": _views.size(),
		"errors": PackedStringArray() if problem.is_empty() else PackedStringArray([problem]),
	}
	if not problem.is_empty():
		# Без обзора нет ни границ региона для камеры, ни подложки: подробные участки не показываем.
		return "Обзор региона не загружен\n" + problem
	# Охват — из заголовка обзора, защищённого SHA256 (с индексом он сверен при загрузке).
	region_rect = tile.bbox   # у обзора охват обязателен (MapTile)
	streamer = MapTileStreamer.new(index, palette, cache_limit, _attach, _detach)
	fit_region()
	return ""


## Обзор и загруженные участки: обзор первым, затем по уровню и номеру.
func tile_views() -> Array[MapTileView]:
	var keys := _views.keys()
	keys.sort()
	var result: Array[MapTileView] = []
	for key: Vector3i in keys:
		result.append(_views[key])
	return result


func tile_view(key: Vector3i) -> MapTileView:
	return _views.get(key)


func label_layer() -> MapLabelLayer:
	return _labels


## Есть ли в наборе данные слоя (в участках пакетов до 0.4.0 нет зон, остановок, учреждений и маршрутов).
## Население доступно всегда, как функции: здания без данных о жителях показываются «нет данных».
func layer_available(name: String) -> bool:
	match name:
		"transit":   # остановки и линии маршрутов необязательны независимо друг от друга
			return overlay.has_layer("transit") or _transit_lines
		"facilities", "zones":
			return overlay.has_layer(name)
		"people":
			return people.available()
	return index != null


## Включить или выключить слой; функции и население зданий исключают друг друга.
func set_layer(name: String, on: bool) -> void:
	if not layers.has(name):
		push_error("Неизвестный слой карты %s" % name)
		return
	layers[name] = on
	if name == "people":
		people.set_enabled(on)
	if on and name == "functions":
		layers.population = false
	elif on and name == "population":
		layers.functions = false
	_apply_layers()
	layers_changed.emit()


func building_style() -> MapBuildingStyle:
	return _building_style


func line_style() -> MapLineStyle:
	return _line_style


## Применить слои: только параметры материалов и видимость узлов, участки не перезагружаются.
## Население — по зонам на общем и среднем виде (уровни 0–1: в участках 8 км нет мелких домов),
## по зданиям вблизи (уровень 2).
func _apply_layers() -> void:
	if _building_style == null:
		return
	var level := level_for(meters_per_pixel)
	var mode := MapBuildingStyle.Mode.PLAIN
	if layers.functions:
		mode = MapBuildingStyle.Mode.FUNCTIONS
	elif layers.population and level == 2:
		mode = MapBuildingStyle.Mode.POPULATION
	if mode != _building_style.mode:
		_building_style.set_mode(mode)
	# Без проверки по одному классу: в таблице индекса может не быть любого из них.
	_line_style.set_classes_visible(ROAD_CLASSES, layers.roads)
	_line_style.set_classes_visible(BOUNDARY_CLASSES, layers.boundary)
	for view: MapTileView in _views.values():
		for node in view.transit_nodes:
			node.visible = layers.transit
	_set_visible(overlay.zone_fill, layers.population and level < 2)
	_set_visible(overlay.zone_outline, layers.zones)
	_set_visible(overlay.stations, layers.transit and meters_per_pixel <= MapTheme.STATION_MAX_MPP)
	_set_visible(overlay.stops, layers.transit and meters_per_pixel <= MapTheme.STOP_MAX_MPP)
	_set_visible(overlay.facilities, layers.facilities)


static func _set_visible(node: CanvasItem, shown: bool) -> void:
	if node != null and node.visible != shown:
		node.visible = shown


## Загрузить нужные для текущего вида участки сразу, в этом потоке (тесты и скриншоты).
func load_visible_now() -> void:
	if streamer != null and streamer.poll(true):
		_apply_visibility()
		tiles_changed.emit()


func level_for(mpp: float) -> int:
	for level: int in [2, 1]:
		if mpp <= MapTheme.LEVEL_MAX_MPP[level]:
			return level
	return 0


## Видимая область плоскости карты.
func view_rect() -> Rect2:
	var size := _view_size() * meters_per_pixel
	return Rect2(_camera.position - size / 2.0, size)


func fit_region() -> void:
	var fit := _update_zoom_limit()
	_camera.position = region_rect.get_center()
	_set_scale(fit)
	_clamp_camera()
	_view_moved()


## Показать точку плоскости карты при заданном масштабе (тесты, скриншоты, облёт замера). Если масштаб
## не меняется, участки не перестилизуются — как при обычном сдвиге (pan_pixels).
func look_at_point(map_point: Vector2, mpp: float) -> void:
	_camera.position = map_point
	if clampf(mpp, MapTheme.MIN_MPP, max_meters_per_pixel) != meters_per_pixel:
		_set_scale(mpp)
	_view_moved()


## Точка плоскости карты (м) под точкой экрана.
func screen_to_map(screen_point: Vector2) -> Vector2:
	return _camera.position + (screen_point - _view_size() / 2.0) * meters_per_pixel


## Изменить масштаб в factor раз, оставив точку карты под screen_point на месте.
func zoom_at(screen_point: Vector2, factor: float) -> void:
	var anchor := screen_to_map(screen_point)
	_set_scale(meters_per_pixel * factor)
	_camera.position = anchor - (screen_point - _view_size() / 2.0) * meters_per_pixel
	_clamp_camera()
	_view_moved()


func pan_pixels(delta: Vector2) -> void:
	_camera.position += delta * meters_per_pixel
	_clamp_camera()
	_view_moved()


## Здание под точкой плоскости карты среди загруженных участков 2 км: {id, attributes, outlines,
## area_m2} или {} — здания нет. Здание выступает за край участка, поэтому проверяются все участки,
## чей охват зданий содержит точку; при наложении — правило MapPick (площадь, затем ID).
func building_at(map_point: Vector2) -> Dictionary:
	var best: Dictionary = {}
	for key: Vector3i in _views:
		var pick: MapPick = _views[key].pick
		if key.x != 2 or pick == null:
			continue
		var row := pick.building_at(map_point)
		if row < 0:
			continue
		var area := pick.area_of(row)
		var id := pick.building_id(row)
		if best.is_empty() or area < best.area_m2 or (area == best.area_m2 and id < best.id):
			best = {"id": id, "attributes": pick.attributes(row), "outlines": pick.outlines(row), "area_m2": area}
	return best


## Клик без перетаскивания: инструменту карты, если он включён, иначе — выбор здания или жителя.
func click_at(map_point: Vector2) -> void:
	if click_tool.is_valid():
		click_tool.call(map_point)
	else:
		select_at(map_point)


## Клик по точке плоскости карты. Выбирать можно только на уровне подробности 2 (иначе клик
## выбор не меняет). Пока не подключён хоть один участок 2 км, чей охват по индексу содержит точку
## (здание соседнего участка может выступать за край; такие участки нужны загрузчику, см.
## MapTileStreamer.tiles_in), клик ничего не меняет: иначе промах снял бы выбор, а победитель
## наложения зависел бы от порядка загрузки. Участок с ошибкой загрузки не ждём. Промах по
## подключённым участкам снимает выбор. Возвращает true, если выбор изменён.
func select_at(map_point: Vector2) -> bool:
	if level_for(meters_per_pixel) < 2:
		return false
	# Жители (#47): точка жителя под курсором важнее здания под ней.
	if people.enabled and people.points_mode:
		var hit_people := people.people_at(map_point, MapTheme.PERSON_PICK_PX * meters_per_pixel)
		if not hit_people.is_empty():
			return select_person_among(hit_people)
	if streamer != null:
		var size: float = MapTile.LEVEL_TILE_M[2]
		var cell := Vector2i(floori(map_point.x / size), floori(map_point.y / size))
		var reach := streamer.reach(2)
		for dy in range(-reach, reach + 1):
			for dx in range(-reach, reach + 1):
				var key := Vector3i(2, cell.x + dx, cell.y + dy)
				var bounds: Variant = streamer.entry_bounds(key)
				if bounds != null and not streamer.is_loaded(key) and not streamer.is_failed(key) \
						and (bounds as Rect2).grow(BBOX_TOLERANCE_M).has_point(map_point):
					return false
	var hit := building_at(map_point)
	if hit.is_empty() and person_id >= 0:
		set_person(-1)
		set_selection(hit)
		return true
	if hit.get("id") == selection.get("id"):
		return false
	set_selection(hit)
	return true


## Клик по точкам жителей (ID по расстоянию, затем по ID): первый из них, а повторный клик по тому же
## месту — следующий из перекрывающихся по кругу.
func select_person_among(candidates: PackedInt32Array) -> bool:
	var index := 0
	if candidates == person_candidates:
		index = (candidates.find(person_id) + 1) % candidates.size()
	set_person(candidates[index], candidates)
	return true


func _on_selection_reset() -> void:
	if person_id >= 0:
		set_person(-1)


## Выбрать жителя по ID (-1 — снять): выбор здания снимается, сессия получает ID (журнал и маршрут).
func set_person(id: int, candidates := PackedInt32Array()) -> void:
	person_id = id
	person_candidates = candidates if id >= 0 else PackedInt32Array()
	if id >= 0 and not selection.is_empty():
		set_selection({})
	if people.client != null:
		people.client.select_person(id)
	people.show_selected()
	person_changed.emit(person_id, person_candidates)


## Выбрать жителя по ID и показать его на карте, когда ядро сообщит положение (ссылки карточки, #119).
func focus_person(id: int) -> void:
	set_person(id)
	people.locate(id)


func _on_person_located(at: Vector2) -> void:
	look_at_point(at, minf(meters_per_pixel, MapTheme.PERSON_FOCUS_MPP))


## Выбрать здание (результат building_at) или снять выбор ({}).
func set_selection(value: Dictionary) -> void:
	if not value.is_empty() and person_id >= 0:
		set_person(-1)
	selection = value
	_highlight.outlines = value.get("outlines", [] as Array[PackedVector2Array])
	_highlight.queue_redraw()
	selection_changed.emit(selection)


func _set_scale(mpp: float) -> void:
	meters_per_pixel = clampf(mpp, MapTheme.MIN_MPP, max_meters_per_pixel)
	_camera.zoom = Vector2.ONE / meters_per_pixel
	_line_style.set_meters_per_pixel(meters_per_pixel)
	_transit_style.set_meters_per_pixel(meters_per_pixel)
	overlay.set_meters_per_pixel(meters_per_pixel)
	for view: MapTileView in _views.values():
		_style_view(view)
	_apply_layers()
	_highlight.set_meters_per_pixel(meters_per_pixel)
	cordons.set_meters_per_pixel(meters_per_pixel)
	view_changed.emit(meters_per_pixel, level_for(meters_per_pixel))


func _style_view(view: MapTileView) -> void:
	view.building_outline.visible = meters_per_pixel <= MapTheme.BUILDING_OUTLINE_MAX_MPP
	view.set_line_margin(_line_style.max_displacement_m(meters_per_pixel), _transit_style.max_displacement_m(meters_per_pixel))
	for node in view.transit_nodes:
		node.visible = layers.transit


## Вид изменился: заказать участки видимой области (с запасом) и разложить подписи.
func _view_moved() -> void:
	if streamer != null:
		var rect := view_rect()
		var level := level_for(meters_per_pixel)
		streamer.want(streamer.tiles_in(rect.grow_individual(
			rect.size.x * MapTileStreamer.PREFETCH, rect.size.y * MapTileStreamer.PREFETCH,
			rect.size.x * MapTileStreamer.PREFETCH, rect.size.y * MapTileStreamer.PREFETCH), level))
		_apply_visibility()
	people.update_view(view_rect(), meters_per_pixel)
	_labels.update_view(_camera.position, meters_per_pixel, level_for(meters_per_pixel), _view_size())


## Видны обзор и участки текущего уровня; участок 8 км под уровнем 2 — только пока какой-то из
## нужных участков 2 км внутри него ещё не подключён (вместо пустого места — грубая геометрия).
func _apply_visibility() -> void:
	var level := level_for(meters_per_pixel)
	var covering := {}
	if level == 2 and streamer != null:
		var ratio := int(MapTile.LEVEL_TILE_M[1] / MapTile.LEVEL_TILE_M[2])
		for key in streamer.missing():
			covering[Vector3i(1, floori(float(key.y) / ratio), floori(float(key.z) / ratio))] = true
	for key: Vector3i in _views:
		var view: MapTileView = _views[key]
		view.visible = key.x == 0 or key.x == level or (key.x < level and covering.has(key))


## Подключить подготовленный участок: узлы, проверка охвата, подписи. Возвращает узел или текст ошибки.
func _attach(tile: MapTile, prepared: Dictionary) -> Variant:
	var view := MapTileView.new()
	view.setup(tile, prepared, _style)
	# По охвату ограничивается камера и выбираются участки: он должен совпадать с геометрией.
	# Слои данных (#16) пока не рисуются, но входят в охват заголовка: сверяем со всей геометрией.
	var bounds: Variant = view.geometry_bounds()
	var data: Variant = tile.data_bounds()
	if data != null:
		bounds = data if bounds == null else (bounds as Rect2).merge(data)
	var problem := _bbox_problem(tile.bbox if tile.bbox_declared else null, bounds)
	if not problem.is_empty():
		view.free()
		return "%s: %s" % [tile.path.get_file(), problem]
	var key := MapLabelLayer.tile_key(tile)
	add_child(view)
	_views[key] = view
	_labels.add_tile(tile)
	if _line_style != null:
		_style_view(view)
	view.visible = false   # видимость решает _apply_visibility после подключения
	if key == OVERVIEW:
		view.visible = true
	return view


func _detach(key: Vector3i) -> void:
	var view: MapTileView = _views.get(key)
	if view == null:
		return
	_views.erase(key)
	_labels.remove_tile(key)
	view.free()


## Охват должен совпадать с геометрией: и не меньше (камера не дойдёт до края), и не больше
## (обзор отдалится на пустоту); заявленный охват без геометрии — тоже ошибка. "" — всё верно.
static func _bbox_problem(bbox: Variant, geometry: Variant) -> String:
	if geometry == null:
		return "" if bbox == null else "охват %s заявлен, а геометрии нет" % bbox
	var mesh_bounds: Rect2 = geometry
	if bbox == null:
		return "геометрия %s есть, а охват не заявлен" % mesh_bounds
	var declared: Rect2 = bbox
	if _encloses(declared.grow(BBOX_TOLERANCE_M), mesh_bounds) and _encloses(mesh_bounds.grow(BBOX_TOLERANCE_M), declared):
		return ""
	return "охват %s не совпадает с геометрией %s" % [declared, mesh_bounds]


## Прямоугольник покрывает другой по краям; в отличие от Rect2.encloses, работает и для вырожденной
## геометрии (одна горизонтальная или вертикальная линия даёт охват нулевой площади).
static func _encloses(outer: Rect2, inner: Rect2) -> bool:
	return inner.position.x >= outer.position.x and inner.position.y >= outer.position.y \
		and inner.end.x <= outer.end.x and inner.end.y <= outer.end.y


## Масштаб, при котором регион целиком в окне; предел отдаления — в полтора раза больше. Возвращает масштаб.
func _update_zoom_limit() -> float:
	var view_size := _view_size()
	var fit := maxf(region_rect.size.x / view_size.x, region_rect.size.y / view_size.y) * FIT_MARGIN
	max_meters_per_pixel = fit * 1.5
	return fit


func _view_size() -> Vector2:
	var size := get_viewport_rect().size if is_inside_tree() else Vector2.ZERO
	return size if size.x > 0.0 and size.y > 0.0 else Vector2(1280, 720)


## Окно не уходит за регион: центр камеры ограничен с запасом в половину окна, а по оси, где окно
## шире региона, камера стоит по центру региона.
func _clamp_camera() -> void:
	var half := _view_size() / 2.0 * meters_per_pixel
	var position := _camera.position
	for axis in 2:
		var low := region_rect.position[axis] + half[axis]
		var high := region_rect.end[axis] - half[axis]
		position[axis] = region_rect.get_center()[axis] if low > high else clampf(position[axis], low, high)
	_camera.position = position


func _unhandled_input(event: InputEvent) -> void:
	if index == null or _views.is_empty():
		return
	if event is InputEventMouseButton:
		match event.button_index:
			MOUSE_BUTTON_WHEEL_UP:
				zoom_at(event.position, 1.0 / _wheel_factor(event))
			MOUSE_BUTTON_WHEEL_DOWN:
				zoom_at(event.position, _wheel_factor(event))
			MOUSE_BUTTON_LEFT:
				_dragging = event.pressed
				if event.pressed:
					_press_position = event.position
					_press_moved = false
					_left_pressed = true
				elif _left_pressed and not _press_moved:
					click_at(screen_to_map(event.position))
				if not event.pressed:
					_left_pressed = false
			MOUSE_BUTTON_MIDDLE, MOUSE_BUTTON_RIGHT:
				_dragging = event.pressed
	elif event is InputEventMouseMotion and _dragging:
		# Отпускание над карточкой до карты не доходит: без нажатых кнопок перетаскивание закончено.
		if event.button_mask == 0:
			_dragging = false
			_left_pressed = false
			return
		_press_moved = _press_moved or event.position.distance_to(_press_position) > CLICK_SLOP_PX
		pan_pixels(-event.relative)
	elif event is InputEventPanGesture:
		# Трекпад: прокрутка двумя пальцами двигает карту, с Ctrl/Cmd — меняет масштаб.
		if event.ctrl_pressed or event.meta_pressed:
			zoom_at(event.position, pow(ZOOM_STEP, event.delta.y * 0.25))
		else:
			pan_pixels(event.delta * PAN_GESTURE_PX)
	elif event is InputEventMagnifyGesture:
		zoom_at(event.position, 1.0 / event.factor)
	elif event is InputEventKey and event.pressed:
		var center := _view_size() / 2.0
		match event.keycode:
			KEY_EQUAL, KEY_PLUS, KEY_KP_ADD:
				zoom_at(center, 1.0 / ZOOM_STEP)
			KEY_MINUS, KEY_KP_SUBTRACT:
				zoom_at(center, ZOOM_STEP)
			KEY_0:
				fit_region()


func _wheel_factor(event: InputEventMouseButton) -> float:
	return pow(ZOOM_STEP, event.factor if event.factor > 0.0 else 1.0)


## Контур выбранного здания: обводка с белой подложкой постоянной ширины в пикселях. Заливки нет:
## в участке только внешние кольца, и заливка закрыла бы внутренний двор.
class SelectionHighlight extends Node2D:
	var outlines: Array[PackedVector2Array] = []
	var _mpp := 1.0

	func set_meters_per_pixel(mpp: float) -> void:
		_mpp = mpp
		if not outlines.is_empty():
			queue_redraw()

	func _draw() -> void:
		for ring in outlines:
			var closed := ring.duplicate()
			closed.append(ring[0])
			draw_polyline(closed, MapTheme.SELECTION_HALO, (MapTheme.SELECTION_WIDTH_PX + 2.0 * MapTheme.SELECTION_HALO_PX) * _mpp)
			draw_polyline(closed, MapTheme.SELECTION, MapTheme.SELECTION_WIDTH_PX * _mpp)
