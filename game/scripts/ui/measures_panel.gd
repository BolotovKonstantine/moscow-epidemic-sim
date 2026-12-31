class_name MeasuresPanel
extends PanelContainer

# Решения мэра (#147) слева внизу: ввод и отмена масок, удалённой работы и кордона, рисование зоны и посты.
# Цена, срок вступления и состав зоны видны до подтверждения и приходят из ядра (снимок, measures.prices, и
# расчёт зоны). Панель только отдаёт указы клиенту: камера и открытая панель не меняют расчёт. Нет мер в
# сценарии или сессия не идёт — панель скрыта. Заголовок «Меры» её сворачивает.

const WIDTH := 330.0
const MARGIN := 8.0
const TOP_RESERVE := 60.0   # над панелью — свёрнутые слои
const PADDING := 8
const TEXT := Color("#2b2b2b")
const MUTED := Color("#6b655e")
const ERROR := Color("#8c1a1a")
const FONT_SIZE := 13

var collapsed := true
var draft: CordonDraft = null

var _client: SimSessionClient
var _map: MapView
var _header := Button.new()
var _scroll := ScrollContainer.new()
var _list := VBoxContainer.new()
var _places := {}            # вид мест → CheckBox
var _issue := {}             # мера → Button
var _price := {}             # мера → Label
var _boxes := {}             # мера → VBoxContainer с указами
var _rows := {}              # номер указа → {box, text, repeal, posts}
var _cordon_box := VBoxContainer.new()
var _editor := VBoxContainer.new()
var _editor_text := Label.new()
var _apply := Button.new()
var _undo := Button.new()
var _error := Label.new()


func _init() -> void:
	name = "MeasuresPanel"
	visible = false
	mouse_filter = Control.MOUSE_FILTER_STOP
	set_anchors_preset(Control.PRESET_BOTTOM_LEFT)
	offset_left = MARGIN
	offset_right = MARGIN + WIDTH
	offset_bottom = -MARGIN
	grow_vertical = Control.GROW_DIRECTION_BEGIN
	var panel := StyleBoxFlat.new()
	panel.bg_color = Color(1, 1, 1, 0.94)
	panel.set_content_margin_all(PADDING)
	panel.set_corner_radius_all(4)
	add_theme_stylebox_override("panel", panel)
	var column := VBoxContainer.new()
	_header.flat = true
	_header.alignment = HORIZONTAL_ALIGNMENT_LEFT
	_header.focus_mode = Control.FOCUS_NONE
	_header.add_theme_font_size_override("font_size", 14)
	for state in ["font_color", "font_hover_color", "font_pressed_color", "font_hover_pressed_color"]:
		_header.add_theme_color_override(state, TEXT)
	_header.pressed.connect(func(): set_collapsed(not collapsed))
	column.add_child(_header)
	_scroll.horizontal_scroll_mode = ScrollContainer.SCROLL_MODE_DISABLED
	_list.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	_list.add_theme_constant_override("separation", 4)
	_scroll.add_child(_list)
	column.add_child(_scroll)
	add_child(column)

	_section("masks", _list)
	for place: String in MayorPanel.PLACES:
		var box := CheckBox.new()
		box.text = _first_upper(MayorPanel.PLACES[place])
		box.focus_mode = Control.FOCUS_NONE
		box.button_pressed = true
		box.add_theme_font_size_override("font_size", FONT_SIZE)
		for state in ["font_color", "font_hover_color", "font_pressed_color", "font_hover_pressed_color"]:
			box.add_theme_color_override(state, TEXT)
		box.toggled.connect(func(_on: bool): sync())
		_places[place] = box
		_list.add_child(box)
	_issue_row("masks", _list, func(): _client.issue_decree("masks", places()))
	_section("remote", _list)
	_issue_row("remote", _list, func(): _client.issue_decree("remote"))
	_list.add_child(_cordon_box)
	_section("cordon", _cordon_box)
	_issue_row("cordon", _cordon_box, func(): start_draft())
	_editor.add_child(_label(_editor_text, TEXT))
	var buttons := HBoxContainer.new()
	buttons.add_child(_button(_apply, "", apply_draft))
	buttons.add_child(_button(_undo, "Убрать угол", _undo_point))
	buttons.add_child(_button(Button.new(), "Закрыть", cancel_draft))
	_editor.add_child(buttons)
	_cordon_box.add_child(_editor)
	_list.add_child(_label(_error, ERROR))
	set_collapsed(true)


static func _first_upper(text: String) -> String:
	return text.left(1).to_upper() + text.substr(1)


func _label(label: Label, color: Color) -> Label:
	label.add_theme_font_size_override("font_size", FONT_SIZE)
	label.add_theme_color_override("font_color", color)
	label.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
	label.custom_minimum_size.x = WIDTH - 2.0 * PADDING - 12.0
	return label


func _button(button: Button, text: String, action: Callable) -> Button:
	button.text = text
	button.focus_mode = Control.FOCUS_NONE
	button.add_theme_font_size_override("font_size", FONT_SIZE)
	button.pressed.connect(action)
	return button


func _section(measure: String, parent: Control) -> void:
	var title := _label(Label.new(), TEXT)
	title.text = MayorPanel.MEASURES[measure]
	title.add_theme_font_size_override("font_size", 14)
	parent.add_child(title)
	_boxes[measure] = VBoxContainer.new()
	parent.add_child(_boxes[measure])


func _issue_row(measure: String, parent: Control, action: Callable) -> void:
	_price[measure] = _label(Label.new(), MUTED)
	parent.add_child(_price[measure])
	_issue[measure] = _button(Button.new(), "", action)
	_issue[measure].size_flags_horizontal = Control.SIZE_SHRINK_BEGIN
	parent.add_child(_issue[measure])


func bind(client: SimSessionClient, map: MapView) -> void:
	_client = client
	_map = map
	client.snapshot_received.connect(func(snapshot: Dictionary):
		_map.cordons.show_snapshot(snapshot)
		sync())
	client.status_changed.connect(func(_status: Dictionary): _on_status())
	client.commands_changed.connect(sync)
	client.cordon_previewed.connect(_on_preview)
	sync()


func set_collapsed(value: bool) -> void:
	collapsed = value
	_header.text = "▸ Меры" if collapsed else "▾ Меры"
	_scroll.visible = not collapsed
	if collapsed and draft != null:
		cancel_draft()
	sync()


func _on_status() -> void:
	if not _client.is_ready():
		cancel_draft()
		_map.cordons.show_snapshot({})
	sync()


## Выбранные виды мест для масок.
func places() -> PackedStringArray:
	var out := PackedStringArray()
	for place: String in _places:
		if _places[place].button_pressed:
			out.append(place)
	return out


func _measures() -> Dictionary:
	return _client.snapshot.get("measures", {}) if _client != null and _client.is_ready() else {}


## Подписи, цены и доступность кнопок по последнему снимку.
func sync() -> void:
	var measures := _measures()
	visible = not measures.is_empty()
	if not visible:
		return
	if collapsed:
		_fit()
		return
	var prices: Dictionary = measures.prices
	var count := places().size()
	_price.masks.text = price_text(prices.masks.daily * count, prices.masks.from)
	_offer("masks", "Ввести", prices.masks.intro * count, measures, count > 0)
	_price.remote.text = price_text(prices.remote.daily, prices.remote.from)
	_offer("remote", "Ввести", prices.remote.intro, measures)
	var standing := {}   # мера → указ, который не отменяется
	for d: Dictionary in measures.decrees:
		if not d.ending:
			standing[d.measure] = d
	_show_offer("masks", not standing.has("masks") or PackedStringArray(standing.masks.places) != places())
	_show_offer("remote", not standing.has("remote"))
	_cordon_box.visible = prices.has("cordon")
	_sync_rows(measures.decrees)
	if _cordon_box.visible:
		_sync_cordon(measures)
	_error.text = String(_client.status.get("decree_error", ""))
	if _client.waiting and _client.speed_index == 0 and not _client.over():
		_error.text = "Указ вступит в очередь, когда пойдёт время"
	_error.visible = not _error.text.is_empty()
	_fit()


## Кнопка ввода с ценой; недоступна, пока прежний указ в очереди, нет денег или нечего вводить.
func _offer(measure: String, verb: String, price: int, measures: Dictionary, possible := true) -> void:
	var button: Button = _issue[measure]
	button.text = "%s за %s" % [verb, SessionPanel.number(price)]
	button.disabled = _client.closed() or not possible or price > int(measures.money)
	button.tooltip_text = "Не хватает денег" if price > int(measures.money) else ""


## Такой же указ уже есть — вводить нечего.
func _show_offer(measure: String, value: bool) -> void:
	_price[measure].visible = value
	_issue[measure].visible = value


static func price_text(daily: int, from: int) -> String:
	return "%s в сутки, с суток %d, %02d:%02d" % [SessionPanel.number(daily), from / 86400 + 1, from % 86400 / 3600, from % 3600 / 60]


## Указ строкой: места, срок, оценка соблюдения, посты и расход.
static func decree_text(d: Dictionary) -> String:
	var parts := PackedStringArray()
	if d.has("places"):
		parts.append(", ".join(PackedStringArray(d.places.map(func(p): return MayorPanel.PLACES[p]))))
	if not d.active:
		parts.append("с суток %d, %02d:%02d" % [d.from / 86400 + 1, d.from % 86400 / 3600, d.from % 3600 / 60])
	elif d.ending:
		parts.append("до полуночи")
	if d.has("compliance"):
		parts.append("соблюдают около %d%%" % roundi(d.compliance * 100.0))
	if d.has("posts"):
		var waiting := 0
		var passed := 0
		var longest := 0
		for p: Dictionary in d.posts:
			waiting += p.waiting
			passed += p.passed
			longest = maxi(longest, p.max_wait_s)
		if d.active:
			parts.append("на постах ждут %s, прошли сегодня %s, дольше всего %d мин" % [SessionPanel.number(waiting),
				SessionPanel.number(passed), longest / 60])
			parts.append("за сутки отменено поездок %s, потеряно часов %s" % [SessionPanel.number(d.cancelled_day), SessionPanel.number(d.lost_h_day)])
	parts.append("%s в сутки, всего %s" % [SessionPanel.number(d.daily_cost), SessionPanel.number(d.spent)])
	return " · ".join(parts)


## Строки указов: узлы создаются для нового номера, текст обновляется каждый снимок.
func _sync_rows(decrees: Array) -> void:
	var seen := {}
	for d: Dictionary in decrees:
		var index := int(d.index)
		seen[index] = true
		if not _rows.has(index):
			_rows[index] = _make_row(index, d.measure)
		var row: Dictionary = _rows[index]
		row.text.text = decree_text(d)
		row.repeal.disabled = _client.closed() or d.ending
		if row.has("posts"):
			row.posts.disabled = _client.closed() or d.ending or draft != null
	for index: int in _rows.keys():
		if not seen.has(index):
			_rows[index].box.queue_free()
			_rows.erase(index)
			if draft != null and draft.decree == index:
				cancel_draft()


func _make_row(index: int, measure: String) -> Dictionary:
	var row := {"box": VBoxContainer.new(), "text": _label(Label.new(), TEXT), "repeal": Button.new()}
	row.box.add_child(row.text)
	var buttons := HBoxContainer.new()
	buttons.add_child(_button(row.repeal, "Отменить", func(): _client.repeal_decree(measure, index)))
	if measure == "cordon":
		row.posts = Button.new()
		buttons.add_child(_button(row.posts, "Посты", func(): edit_posts(index)))
	row.box.add_child(buttons)
	_boxes[measure].add_child(row.box)
	return row


func _sync_cordon(measures: Dictionary) -> void:
	var prices: Dictionary = measures.prices.cordon
	var zones: int = measures.decrees.filter(func(d): return d.measure == "cordon" and not d.ending).size()
	_issue.cordon.visible = draft == null
	_price.cordon.visible = false
	_issue.cordon.text = "Новая зона"
	_issue.cordon.disabled = _client.closed() or zones >= int(prices.max_zones)
	_editor.visible = draft != null
	if draft == null:
		return
	_undo.visible = draft.decree < 0
	_undo.disabled = draft.points.is_empty()
	if draft.decree >= 0:
		_sync_posts(measures, prices)
		return
	var p := draft.preview
	var lines := PackedStringArray()
	if p.is_empty():
		lines.append("Отметьте углы зоны на карте" if draft.points.size() < 3 else "…")
	else:
		if not p.ok:
			lines.append(p.message)
		lines.append("%s км², жителей %s, закроется остановок %d" % [("%.2f" % p.area_km2).replace(".", ","),
			SessionPanel.number(p.persons), p.stops])
		lines.append("Постов %d из %d, улиц через границу %d" % [draft.posts.size(), prices.max_posts, draft.streets.size()])
		lines.append(price_text(prices.daily + prices.post_daily * draft.posts.size(), prices.from))
	_editor_text.text = "\n".join(lines)
	var price: int = prices.intro + prices.post_intro * draft.posts.size()
	_apply.text = "Ввести за %s" % SessionPanel.number(price)
	_apply.disabled = _client.closed() or p.is_empty() or not p.ok or draft.posts.is_empty() or price > int(measures.money)
	_apply.tooltip_text = "Не хватает денег" if price > int(measures.money) else ""


func _sync_posts(measures: Dictionary, prices: Dictionary) -> void:
	var added := draft.added().size()
	var removed := draft.removed().size()
	var price: int = prices.new_post * added
	var lines := PackedStringArray(["Постов %d из %d" % [draft.posts.size(), prices.max_posts]])
	if added > 0:
		var from: int = prices.new_post_from
		for d: Dictionary in measures.decrees:
			if int(d.index) == draft.decree:
				from = maxi(from, d.from)
		lines.append("Новых %d, работают с суток %d, %02d:%02d" % [added, from / 86400 + 1, from % 86400 / 3600, from % 3600 / 60])
	if removed > 0:
		lines.append("Снять %d" % removed)
	if not draft.keeps_working():
		lines.append("Оставьте хотя бы один работающий пост, пока новые готовятся")
	_editor_text.text = "\n".join(lines)
	_apply.text = "Применить" if added == 0 else "Применить за %s" % SessionPanel.number(price)
	_apply.disabled = _client.closed() or added + removed == 0 or not draft.keeps_working() or price > int(measures.money)
	_apply.tooltip_text = "Не хватает денег" if price > int(measures.money) else ""


# ---------- Зона и посты ----------

func start_draft() -> void:
	_open_draft(CordonDraft.new())


func edit_posts(index: int) -> void:
	for d: Dictionary in _measures().get("decrees", []):
		if int(d.index) == index:
			var value := CordonDraft.new()
			value.decree = index
			value.polygon = d.polygon
			for p: Dictionary in d.posts:
				if not p.removed:
					value.standing[Vector2i(p.inner, p.outer)] = int(p.number)
					if p.working or not d.active:
						value.working[int(p.number)] = true
			_open_draft(value)
			_client.preview_cordon(d.polygon, index)


func _open_draft(value: CordonDraft) -> void:
	draft = value
	_map.click_tool = _on_map_click
	_map.cordons.show_draft(draft)
	sync()


func cancel_draft() -> void:
	if draft == null:
		return
	draft = null
	_map.click_tool = Callable()
	_map.cordons.show_draft(null)
	sync()


## Клик по карте при рисовании: улица или пост рядом — поставить или снять пост, иначе — новый угол зоны.
func _on_map_click(at: Vector2) -> void:
	var street := draft.street_at(at, MapTheme.CORDON_PICK_PX * _map.meters_per_pixel)
	if street >= 0:
		draft.toggle_post(street, int(_measures().prices.cordon.max_posts))
	elif draft.add_point(at):
		_ask_preview()
	_map.cordons.show_draft(draft)
	sync()


func _undo_point() -> void:
	draft.remove_last_point()
	_ask_preview()
	_map.cordons.show_draft(draft)
	sync()


func _ask_preview() -> void:
	if draft.points.size() >= 3:
		_client.preview_cordon(draft.points)


func _on_preview(preview: Dictionary) -> void:
	if draft == null or (draft.decree < 0 and draft.points.size() < 3):
		return
	draft.show_preview(preview, int(_measures().prices.cordon.max_posts))
	_map.cordons.show_draft(draft)
	sync()


func apply_draft() -> void:
	if draft.decree < 0:
		_client.issue_cordon(draft.points, draft.post_streets())
	else:
		for change in draft.changes(int(_measures().prices.cordon.max_posts)):
			if change is Vector2i:
				_client.add_cordon_post(draft.decree, change.x, change.y)
			else:
				_client.remove_cordon_post(draft.decree, change)
	cancel_draft()


func _ready() -> void:
	get_viewport().size_changed.connect(_fit)
	_list.minimum_size_changed.connect(_fit, CONNECT_DEFERRED)   # перенос строк меняет высоту позже текста
	_fit()


## Высота — по содержимому, но не выше окна; дальше — прокрутка.
func _fit() -> void:
	if not is_inside_tree():
		return
	var room := get_viewport_rect().size.y - TOP_RESERVE - 2.0 * MARGIN - _header.get_combined_minimum_size().y - 2.0 * PADDING
	_scroll.custom_minimum_size.y = minf(_list.get_combined_minimum_size().y, maxf(room, 80.0))
	reset_size()
	offset_bottom = -MARGIN
	offset_top = offset_bottom - get_combined_minimum_size().y
