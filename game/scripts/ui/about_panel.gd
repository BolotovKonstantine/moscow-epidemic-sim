class_name AboutPanel
extends Control

# Окно «Об игре»: управление, что в игре вымышлено и оценено, источники данных с лицензиями. Открывается
# кнопкой «i» в правом нижнем углу; закрывается кнопкой, Esc или щелчком мимо. Здесь, а не на карте, стоит
# атрибуция OSM: руководство OSMF разрешает играм указывать источник на странице сведений или в меню
# (docs/data.md, «Использование карты»). Убирать её или кнопку совсем нельзя — этого требует ODbL.

const WIDTH := 520.0
const MARGIN := 8.0
const OSM_URL := "https://www.openstreetmap.org/copyright"
const TEXT := Color("#2b2b2b")
const CONTROLS := [
	["Масштаб", "колесо, щипок, + и −"], ["Сдвиг карты", "перетаскивание"], ["Весь регион", "0"],
	["Житель или здание", "щелчок вблизи"], ["Снять выбор", "Esc"], ["Слои", "1–8"], ["Пауза", "пробел"],
]
const NOTES := "Инфекция вымышлена, все жители синтетические. Число жителей зданий, часть функций зданий и этажности, " \
	+ "положение остановок и учреждений — оценки по открытым данным 2020–2021 годов; здания с оценённой функцией на карте светлее. " \
	+ "Метро показано схемой. Поездки, контакты и работа врачей — модель, а не наблюдения."

var _button := Button.new()
var _overlay := Control.new()
var _text := RichTextLabel.new()


func _init() -> void:
	name = "AboutPanel"
	set_anchors_preset(Control.PRESET_FULL_RECT)
	mouse_filter = Control.MOUSE_FILTER_IGNORE
	_overlay.set_anchors_preset(Control.PRESET_FULL_RECT)
	_overlay.visible = false
	_overlay.gui_input.connect(func(event: InputEvent):
		if event is InputEventMouseButton and event.pressed and event.button_index == MOUSE_BUTTON_LEFT:
			close())
	var center := CenterContainer.new()
	center.set_anchors_preset(Control.PRESET_FULL_RECT)
	center.mouse_filter = Control.MOUSE_FILTER_IGNORE
	var panel := PanelContainer.new()
	var style := StyleBoxFlat.new()
	style.bg_color = Color(1, 1, 1, 0.97)
	style.set_content_margin_all(16)
	style.set_corner_radius_all(6)
	panel.add_theme_stylebox_override("panel", style)
	var column := VBoxContainer.new()
	column.add_theme_constant_override("separation", 10)
	_text.bbcode_enabled = true
	_text.fit_content = true
	_text.scroll_active = false
	_text.custom_minimum_size.x = WIDTH
	_text.add_theme_color_override("default_color", TEXT)
	_text.add_theme_font_size_override("normal_font_size", 13)
	_text.add_theme_font_size_override("bold_font_size", 15)
	_text.meta_clicked.connect(func(meta: Variant): OS.shell_open(str(meta)))
	column.add_child(_text)
	var done := Button.new()
	done.text = "Закрыть"
	done.focus_mode = Control.FOCUS_NONE
	done.size_flags_horizontal = Control.SIZE_SHRINK_END
	done.pressed.connect(close)
	column.add_child(done)
	panel.add_child(column)
	center.add_child(panel)
	_overlay.add_child(center)
	add_child(_overlay)
	_button.text = "i"
	_button.tooltip_text = "Об игре"
	_button.focus_mode = Control.FOCUS_NONE
	_button.set_anchors_and_offsets_preset(Control.PRESET_BOTTOM_RIGHT)
	_button.offset_left = -MARGIN - 28.0
	_button.offset_top = -MARGIN - 28.0
	_button.offset_right = -MARGIN
	_button.offset_bottom = -MARGIN
	_button.pressed.connect(func(): _overlay.visible = not _overlay.visible)
	add_child(_button)
	set_sources(PackedStringArray([MapIndex.OSM_CREDIT]))


## Строки атрибуции из индекса карты; повторы убираются (пакет 0.8.0 пишет строку на каждую таблицу переписи).
func set_sources(attribution: PackedStringArray) -> void:
	_text.text = about_text(attribution)


func is_open() -> bool:
	return _overlay.visible


func close() -> void:
	_overlay.visible = false


## Текст окна в BBCode (отдельно от узла — для тестов).
static func about_text(attribution: PackedStringArray) -> String:
	var lines := PackedStringArray(["[b]Moscow Epidemic Sim[/b]", "", "[b]Управление[/b]"])
	for item: Array in CONTROLS:
		lines.append("[color=#6b6b6b]%s:[/color] %s" % item)
	lines.append_array(["", "[b]О данных[/b]", NOTES, "", "[b]Источники[/b]"])
	var seen := {}
	for line in attribution:
		if seen.has(line):
			continue
		seen[line] = true
		var safe := line.replace("[", "[lb]")
		lines.append("[url=%s][color=#1f5fbf]%s[/color][/url]" % [OSM_URL, safe] if line == MapIndex.OSM_CREDIT else safe)
	return "\n".join(lines)
