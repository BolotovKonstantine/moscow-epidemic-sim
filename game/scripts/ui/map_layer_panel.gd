class_name MapLayerPanel
extends PanelContainer

# Переключатель слоёв карты с легендой (#16): у каждого включённого слоя — только обозначения. Источники
# данных и сведения об оценках — в окне «Об игре» (AboutPanel). Цвета берутся из MapTheme, тексты — здесь.
# Слой без данных в наборе участков (пакеты до 0.4.0) недоступен. Заголовок «Слои» сворачивает панель,
# чтобы она не закрывала край карты. Слой «Жители сейчас» (#46) — снимок городской сессии: доступен, пока она идёт.

const WIDTH := 290.0
const MARGIN := 8.0
const TOP := 8.0
const BOTTOM_RESERVE := 110.0   # над отладочным оверлеем (F3)

const TITLES := {
	"functions": "Функции зданий", "population": "Население", "roads": "Дороги",
	"transit": "Транспорт", "facilities": "Учреждения", "zones": "Зоны 1 км",
	"boundary": "Границы", "people": "Жители сейчас",
}
const ROAD_NAMES := {"motorway": "магистраль", "trunk": "скоростная дорога", "primary": "главная", "secondary": "второстепенная",
	"tertiary": "районная", "residential": "местная", "pedestrian": "пешеходная", "service": "проезд"}
const TRANSIT_NAMES := {"subway": "метро", "train": "электричка", "tram": "трамвай и монорельс",
	"trolleybus": "троллейбус", "bus": "автобус и маршрутка"}
const FACILITY_NAMES := {"medical": "медицина", "education": "образование", "police": "полиция"}
const PERSON_NAMES := {"home": "дома", "place": "на работе или учёбе", "visit": "в гостях и магазинах",
	"outside": "вне региона", "walk": "пешком", "car": "на машине", "wait": "ждут транспорт", "ride": "в транспорте",
	"return": "возвращаются", "hospital": "в больнице", "post": "у постов кордона"}

var _map: MapView
var _boxes := {}     # слой → CheckBox
var _legends := {}   # слой → VBoxContainer
var _people_status := Label.new()   # «показаны не все» слоя «Жители сейчас»
var _people_moving := CheckBox.new()
var _disease_box := VBoxContainer.new()   # болезнь (#119): виден, если она есть в сценарии
var _disease := CheckBox.new()
var _disease_legend := VBoxContainer.new()
var _stage_labels := {}                   # стадия → Label с числом жителей
var _care := Label.new()
var _to_patient := Button.new()
var _list := VBoxContainer.new()
var _scroll := ScrollContainer.new()
var _header := Button.new()
var collapsed := false


func _init() -> void:
	name = "MapLayerPanel"
	mouse_filter = Control.MOUSE_FILTER_STOP
	set_anchors_preset(Control.PRESET_TOP_LEFT)
	offset_left = MARGIN
	offset_right = MARGIN + WIDTH
	offset_top = TOP
	var panel := StyleBoxFlat.new()
	panel.bg_color = Color(1, 1, 1, 0.92)
	panel.set_content_margin_all(8)
	panel.set_corner_radius_all(4)
	add_theme_stylebox_override("panel", panel)
	_scroll.horizontal_scroll_mode = ScrollContainer.SCROLL_MODE_DISABLED
	_list.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	_list.add_theme_constant_override("separation", 2)
	_scroll.add_child(_list)
	var column := VBoxContainer.new()
	_header.flat = true
	_header.alignment = HORIZONTAL_ALIGNMENT_LEFT
	_header.focus_mode = Control.FOCUS_NONE
	_header.tooltip_text = "Свернуть или развернуть панель слоёв"
	_header.add_theme_font_size_override("font_size", 14)
	for state in ["font_color", "font_hover_color", "font_pressed_color", "font_hover_pressed_color"]:
		_header.add_theme_color_override(state, Color("#2b2b2b"))
	_header.pressed.connect(func(): set_collapsed(not collapsed))
	column.add_child(_header)
	column.add_child(_scroll)
	add_child(column)
	set_collapsed(false)


func _ready() -> void:
	get_viewport().size_changed.connect(_fit)
	_fit()


## Привязать к карте: переключатели по MapView.LAYER_NAMES, недоступные слои выключены.
func bind(map: MapView) -> void:
	_map = map
	for layer: String in MapView.LAYER_NAMES:
		var box := CheckBox.new()
		box.text = TITLES[layer]
		box.add_theme_font_size_override("font_size", 13)
		box.add_theme_color_override("font_color", Color("#2b2b2b"))
		box.add_theme_color_override("font_hover_color", Color("#000000"))
		box.add_theme_color_override("font_pressed_color", Color("#2b2b2b"))
		box.add_theme_color_override("font_hover_pressed_color", Color("#000000"))
		box.add_theme_color_override("font_disabled_color", Color("#9a948c"))
		box.focus_mode = Control.FOCUS_NONE
		_set_available(box, layer)
		box.toggled.connect(func(on: bool): _map.set_layer(layer, on))
		_list.add_child(box)
		_boxes[layer] = box
		var legend := _legend(layer)
		_list.add_child(legend)
		_legends[layer] = legend
	map.layers_changed.connect(sync)
	map.people.status_changed.connect(_sync_people)
	sync()


## Свернуть панель до заголовка (слои остаются включёнными) или развернуть.
func set_collapsed(value: bool) -> void:
	collapsed = value
	_header.text = ("▸ Слои" if collapsed else "▾ Слои")
	_scroll.visible = not collapsed
	_fit()


## Переключатели и легенды по состоянию карты (слои могли переключиться программно).
func sync() -> void:
	for layer: String in _boxes:
		var on: bool = _map.layers[layer]
		_boxes[layer].set_pressed_no_signal(on)
		_legends[layer].visible = on
	_sync_people()
	_fit()


func _set_available(box: CheckBox, layer: String) -> void:
	var available := _map.layer_available(layer)
	box.disabled = not available
	box.tooltip_text = "" if available else ("Сначала запустите город" if layer == "people"
		else "Нет данных")


## Доступность слоя «Жители сейчас» и предупреждение о пределе точек.
func _sync_people() -> void:
	if not _boxes.has("people"):
		return
	_set_available(_boxes.people, "people")
	var people := _map.people
	_legends.people.visible = _map.layers.people and people.available()
	# Предупреждение — только когда показаны не все: без него игрок примет часть точек за всех жителей.
	_people_status.visible = people.available() and people.points_mode and people.window_points > people.shown_points
	_people_status.text = "Показаны не все, приблизьте карту"
	_sync_disease()


## Отладочный показ болезни: переключатель — при болезни в сценарии, числа и переход к нулевому пациенту —
## когда снимок их содержит.
func _sync_disease() -> void:
	var client := _map.people.client
	var snap := client.snapshot if client != null else {}
	var shown: bool = snap.get("disease_shown", false)
	var changed: bool = _disease_box.visible != snap.get("has_disease", false) or _disease_legend.visible != shown
	_disease_box.visible = snap.get("has_disease", false)
	_disease_legend.visible = shown
	if client != null:
		_disease.set_pressed_no_signal(client.show_disease)
	if shown:
		for stage: String in _stage_labels:
			_stage_labels[stage].text = "%s — %s" % [PersonCard.STAGES[stage], _number(int(snap.stages[stage]))]
		var care: Dictionary = snap.get("care", {})
		_care.visible = not care.is_empty()
		if _care.visible:
			_care.text = "Врач: выявлено %s, ждут приёма %s, результата %s" % [_number(int(snap.detected)), _number(int(care.booked)),
				_number(int(care.tested))]
			var beds: Dictionary = snap.get("beds", {})
			if not beds.is_empty():
				_care.text += "\nБольницы: занято коек %s из %s, ждут койку %s" % [_number(int(beds.busy)), _number(int(beds.total)),
					_number(int(beds.waiting))]
	if changed:
		_fit()


func _disease_section(margin: float) -> VBoxContainer:
	_disease_box.add_theme_constant_override("separation", 1)
	_disease_box.visible = false
	_disease.text = "показать болезнь"
	_disease.focus_mode = Control.FOCUS_NONE
	_disease.add_theme_font_size_override("font_size", 12)
	_dark_text(_disease)
	_disease.toggled.connect(func(on: bool): _map.people.client.set_show_disease(on))
	_disease_box.add_child(_indented(_disease, margin))
	_disease_legend.add_theme_constant_override("separation", 1)
	_disease_legend.visible = false
	for stage: String in SimSessionClient.STAGES:
		_stage_labels[stage] = _row(_disease_legend, [MapTheme.STAGE_COLORS[stage]], PersonCard.STAGES[stage], margin)
	_care.add_theme_font_size_override("font_size", 12)
	_care.add_theme_color_override("font_color", Color("#333333"))
	_care.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	_care.custom_minimum_size = Vector2(WIDTH - 24 - margin, 0)
	_disease_legend.add_child(_indented(_care, margin))
	_to_patient.text = "Показать нулевого пациента"
	_to_patient.focus_mode = Control.FOCUS_NONE
	_to_patient.add_theme_font_size_override("font_size", 12)
	_to_patient.pressed.connect(func(): _map.focus_person(int(_map.people.client.snapshot.get("patient_zero", -1))))
	_disease_legend.add_child(_indented(_to_patient, margin))
	_disease_box.add_child(_disease_legend)
	return _disease_box


## Тёмный текст во всех состояниях: у включённого или наведённого флажка цвет темы — белый, на белой панели не виден.
static func _dark_text(box: CheckBox) -> void:
	for state in ["font_color", "font_hover_color", "font_pressed_color", "font_hover_pressed_color"]:
		box.add_theme_color_override(state, Color("#333333"))


static func _indented(node: Control, margin: float) -> HBoxContainer:
	var row := HBoxContainer.new()
	var spacer := Control.new()
	spacer.custom_minimum_size = Vector2(margin, 0)
	row.add_child(spacer)
	row.add_child(node)
	return row


## Текст легенды слоя (для тестов): все подписи через перевод строки.
func legend_text(layer: String) -> String:
	var parts := PackedStringArray()
	for node in _legends[layer].find_children("*", "Label", true, false):
		parts.append((node as Label).text)
	return "\n".join(parts)


func _fit() -> void:
	var viewport := get_viewport_rect().size if is_inside_tree() else Vector2(1280, 720)
	var available := maxf(120.0, viewport.y - TOP - BOTTOM_RESERVE - _header.get_combined_minimum_size().y - 16.0)
	_scroll.custom_minimum_size = Vector2(WIDTH - 16, minf(_list.get_combined_minimum_size().y, available))
	if collapsed:
		offset_right = offset_left + _header.get_combined_minimum_size().x + 16
	else:
		offset_right = offset_left + WIDTH
	reset_size()


func _legend(layer: String) -> VBoxContainer:
	var box := VBoxContainer.new()
	box.add_theme_constant_override("separation", 1)
	box.visible = false
	var margin := 26.0
	match layer:
		"functions":
			for cls: String in MapTheme.BUILDING_FUNCTION:
				var color: Color = MapTheme.BUILDING_FUNCTION[cls]
				_row(box, [color], BuildingCard.FUNCTION_NAMES[cls], margin)
		"population":
			_note(box, "Жителей на км²", margin)
			_ramp(box, MapTheme.ZONE_DENSITY_BREAKS, margin)
			_note(box, "Вблизи — жителей в здании", margin)
			_ramp(box, MapTheme.BUILDING_RESIDENTS_BREAKS, margin)
			_row(box, [MapTheme.NO_DATA], "нет данных", margin)
		"roads":
			for cls: String in ["motorway", "trunk", "primary", "secondary", "tertiary", "residential", "pedestrian", "service"]:
				var style := MapTheme.line_style(cls)
				_row(box, [style[0], style[1]], ROAD_NAMES[cls], margin)
		"transit":
			for cls: String in ["subway", "train", "tram", "trolleybus", "bus"]:
				_row(box, [MapTheme.transit_style(cls)[0]], TRANSIT_NAMES[cls], margin)
		"facilities":
			for group: String in MapTheme.FACILITY_COLORS:
				_row(box, [MapTheme.FACILITY_COLORS[group]], FACILITY_NAMES[group], margin)
		"zones":
			_row(box, [Color(MapTheme.ZONE_OUTLINE, 1.0)], "граница зоны", margin)
		"boundary":
			_row(box, [MapTheme.line_style("boundary_region")[0]], "регион", margin)
			_row(box, [MapTheme.line_style("boundary_moscow")[0]], "Москва", margin)
		"people":
			_people_status.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
			_people_status.custom_minimum_size = Vector2(WIDTH - 24 - margin, 0)
			_people_status.add_theme_font_size_override("font_size", 11)
			_people_status.add_theme_color_override("font_color", Color("#2b2b2b"))
			var status_row := HBoxContainer.new()
			var spacer := Control.new()
			spacer.custom_minimum_size = Vector2(margin, 0)
			status_row.add_child(spacer)
			status_row.add_child(_people_status)
			box.add_child(status_row)
			box.add_child(_disease_section(margin))
			for where: String in SimSessionClient.WHEREABOUTS:
				_row(box, [MapTheme.PERSON_COLORS[where]], PERSON_NAMES[where], margin)
			_note(box, "Издалека — жителей на км²", margin)
			_ramp(box, MapTheme.PEOPLE_DENSITY_BREAKS, margin, MapTheme.PEOPLE_COLORS)
			_people_moving.text = "только в пути"
			_people_moving.focus_mode = Control.FOCUS_NONE
			_people_moving.add_theme_font_size_override("font_size", 12)
			_dark_text(_people_moving)
			_people_moving.toggled.connect(func(on: bool): _map.people.set_only_moving(on))
			box.add_child(_indented(_people_moving, margin))
	return box


func _ramp(box: VBoxContainer, breaks: Array, margin: float, colors: Array = MapTheme.POPULATION_COLORS) -> void:
	for i in breaks.size():
		var low: float = breaks[i]
		var text := ("%s+" % _number(low)) if i == breaks.size() - 1 else \
			(_number(low) if breaks[i + 1] - low <= 1.0 else "%s–%s" % [_number(low), _number(breaks[i + 1] - 1.0)])
		_row(box, [colors[i]], text, margin)


static func _number(value: float) -> String:
	var text := str(int(value))
	var out := ""
	while text.length() > 3:   # разряды через неразрывный пробел: 10 000
		out = " " + text.right(3) + out
		text = text.left(text.length() - 3)
	return text + out


func _row(box: VBoxContainer, colors: Array, text: String, margin: float) -> Label:
	var row := HBoxContainer.new()
	row.add_theme_constant_override("separation", 6)
	var spacer := Control.new()
	spacer.custom_minimum_size = Vector2(margin, 0)
	row.add_child(spacer)
	for color: Color in colors:
		var swatch := ColorRect.new()
		swatch.color = color
		swatch.custom_minimum_size = Vector2(16, 12)
		swatch.size_flags_vertical = Control.SIZE_SHRINK_CENTER
		row.add_child(swatch)
	var label := Label.new()
	label.text = text
	label.add_theme_font_size_override("font_size", 12)
	label.add_theme_color_override("font_color", Color("#333333"))
	row.add_child(label)
	box.add_child(row)
	return label


func _note(box: VBoxContainer, text: String, margin: float) -> void:
	var label := Label.new()
	label.text = text
	label.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	label.custom_minimum_size = Vector2(WIDTH - 24 - margin, 0)
	label.add_theme_font_size_override("font_size", 11)
	label.add_theme_color_override("font_color", Color("#555555"))
	var row := HBoxContainer.new()
	var spacer := Control.new()
	spacer.custom_minimum_size = Vector2(margin, 0)
	row.add_child(spacer)
	row.add_child(label)
	box.add_child(row)
