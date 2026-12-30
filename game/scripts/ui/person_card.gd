class_name PersonCard
extends PanelContainer

# Карточка выбранного жителя справа (#47): профиль, место, текущее положение, маршрут текущей или следующей
# поездки и журнал — всё из снимка ядра (SimSessionClient, поле selected). В карточке только то, что нужно
# игроку: без ID зданий и маршрутов, источников и пометок оценок (они — в окне «Об игре», AboutPanel);
# строк без данных нет. Журнал ведётся только у выбранного: с границы интервала после выбора, прежней истории нет.
# Болезнь (#119) — только при отладочном показе: истинная стадия, переходы, кто и где заразил;
# ссылки цепочки выбирают жителя (person_requested).
# Карточка обновляется с каждым снимком и прокручивается, если не помещается в окно.

signal person_requested(id: int)

const WIDTH := 340.0
const MARGIN := 8.0
const BOTTOM_RESERVE := 90.0
const PADDING := 10.0
const UNKNOWN := "неизвестно"
const JOURNAL_SHOWN := 40      # строк журнала в карточке (последние)

const ROLES := {
	"home_child": "ребёнок дома", "kindergarten": "детский сад", "pupil": "школьник", "student": "студент (колледж, вуз)",
	"worker": "работающий", "not_working": "не работает", "pensioner": "пенсионер",
}
const PATTERNS := {"weekdays": "будни днём", "shifts": "смены 2/2 по 12 ч", "nights": "ночи пн–пт"}
const PLACE_KINDS := {"job": "работа", "kindergarten": "детский сад", "school": "школа", "professional": "колледж или вуз"}
const SOCIO := {"low": "низкий", "middle": "средний", "upper_middle": "выше среднего", "high": "высокий"}
const TRANSPORT := {"accompanied": "сопровождается", "transit_walk": "общественный транспорт и пешком", "car": "автомобиль"}
const CONTACT := {"low": "низкая", "medium": "средняя", "high": "высокая"}
const HEALTH := {"robust": "крепкое", "typical": "обычное", "chronic": "хронические болезни", "fragile": "хрупкое"}
const BEHAVIOR := {"careless": "беспечное", "average": "среднее", "careful": "осторожное", "strict": "строгое"}
const TRIP_KINDS := {"outbound": "на место занятий", "back": "домой", "visit": "на посещение", "visit_back": "домой с посещения",
	"clinic": "к врачу", "clinic_back": "домой от врача"}
const TRIP_MODES := {"walk": "пешком", "car": "на машине", "transit": "транспортом", "cordon": "через пост кордона", "none": "нет пути"}
const TRANSIT_MODES := {
	"bus": "автобус", "share_taxi": "маршрутка", "trolleybus": "троллейбус", "tram": "трамвай", "light_rail": "лёгкое метро",
	"monorail": "монорельс", "train": "электричка", "subway": "метро",
}
const STAGES := {
	"S": "не болел", "E": "заражён, ещё не заразен", "Ip": "заразен, симптомов ещё нет", "Ia": "заразен, без симптомов",
	"Is": "болен, есть симптомы", "V": "тяжело болен", "H": "в больнице", "R": "выздоровел", "D": "умер",
}
const INFECTED_AT := {"household": "дома, от семьи", "collective": "на месте занятий, в коллективе", "visit": "на посещении", "ride": "в поездке"}
const CARE_EVENTS := {
	"book": "запись к врачу", "no_path": "до поликлиники нет пути", "miss": "не успел на приём, новая запись", "visit": "был на приёме, сдал анализ",
	"cancel": "запись отменена: болезнь изменилась", "negative": "анализ отрицательный", "positive": "анализ положительный, выявлен",
}
const BED_EVENTS := {
	"need": "нужна койка: болезнь стала тяжёлой", "bed": "выделена койка", "admit": "поступил в больницу",
	"negative": "анализ в больнице отрицательный", "positive": "анализ в больнице положительный, выявлен",
	"release": "болезнь закончилась до поступления", "unserved": "болезнь закончилась, койки не досталось",
	"discharge": "выписан домой", "death": "умер в больнице",
}
const CHAIN_SHOWN := 8         # звеньев цепочки заражения в карточке
const MODES: Array[String] = ["none", "walk", "car", "transit", "cordon"]   # TripMode ядра
const ARRIVED := {"home": "дома", "place": "на месте занятий", "outside": "вне региона", "visit": "на посещении", "hospital": "в больнице"}
const PLACE_UNKNOWN := 0xFFFFFFFE   # kPlaceUnknown ядра: место нужно, но не назначено

var person_id := -1
var _client: SimSessionClient
var _candidates := PackedInt32Array()
var _text := RichTextLabel.new()
var _scroll := ScrollContainer.new()


func _init() -> void:
	name = "PersonCard"
	visible = false
	mouse_filter = Control.MOUSE_FILTER_STOP
	set_anchors_preset(Control.PRESET_TOP_RIGHT)
	offset_left = -WIDTH - MARGIN
	offset_right = -MARGIN
	offset_top = MARGIN
	grow_horizontal = Control.GROW_DIRECTION_BEGIN
	var panel := StyleBoxFlat.new()
	panel.bg_color = Color(1, 1, 1, 0.94)
	panel.set_content_margin_all(PADDING)
	panel.set_corner_radius_all(4)
	add_theme_stylebox_override("panel", panel)
	_text.bbcode_enabled = true
	_text.fit_content = true
	_text.scroll_active = false
	_text.size_flags_horizontal = Control.SIZE_EXPAND_FILL
	_text.add_theme_color_override("default_color", Color("#2b2b2b"))
	_text.add_theme_font_size_override("normal_font_size", 13)
	_text.add_theme_font_size_override("bold_font_size", 15)
	_text.add_theme_font_size_override("italics_font_size", 13)
	_text.meta_clicked.connect(func(meta: Variant): person_requested.emit(int(str(meta))))
	_scroll.horizontal_scroll_mode = ScrollContainer.SCROLL_MODE_DISABLED
	_scroll.custom_minimum_size.x = WIDTH - 2.0 * PADDING
	_scroll.add_child(_text)
	add_child(_scroll)


## Снимки сессии обновляют карточку открытого жителя.
func bind(client: SimSessionClient) -> void:
	_client = client
	client.snapshot_received.connect(func(_snap: Dictionary): _refresh())


## Показать жителя (MapView.person_changed) или скрыть карточку (-1). candidates — жители под кликом.
func show_person(id: int, candidates := PackedInt32Array()) -> void:
	var changed := id != person_id
	person_id = id
	_candidates = candidates
	visible = id >= 0
	_refresh()
	if changed:
		_scroll.scroll_vertical = 0


func text() -> String:
	return _text.text


func _refresh() -> void:
	if not visible:
		_fit_height()
		return
	var person := _client.selected_person() if _client != null else {}
	var snap := _client.snapshot if _client != null else {}
	_text.text = card_text(person_id, person, snap, _candidates)
	_fit_height()


func _process(_delta: float) -> void:
	if visible:
		_fit_height()


func _fit_height() -> void:
	var window := get_viewport_rect().size.y if is_inside_tree() else 720.0
	var limit := maxf(window - MARGIN - BOTTOM_RESERVE - 2.0 * PADDING, 60.0)
	var height := minf(_text.get_content_height(), limit)
	if _scroll.custom_minimum_size.y != height:
		_scroll.custom_minimum_size.y = height
		reset_size()


## Текст карточки в BBCode (отдельно от узла — для тестов). person — элемент selected снимка или {}
## (снимка с этим жителем ещё нет); snap — снимок (время и день недели для меток времени).
static func card_text(id: int, person: Dictionary, snap: Dictionary, candidates := PackedInt32Array()) -> String:
	var lines := PackedStringArray()
	lines.append("[b]Житель %d[/b]" % id)
	if candidates.size() > 1:
		lines.append("[color=#6b6b6b]%d из %d в этой точке, ещё клик — следующий[/color]" % [candidates.find(id) + 1, candidates.size()])
	if person.is_empty():
		return "\n".join(lines)
	var clock := func(t: int) -> String: return _clock(t, snap)
	var age := int(person.get("age", -1))
	if age >= 0:
		lines.append(_row("Возраст", str(age)))
	var role: String = person.get("role", "")
	if not role.is_empty():
		var role_text: String = ROLES.get(role, role)
		if role == "worker" and PATTERNS.has(person.get("pattern", "")):
			role_text += " · " + PATTERNS[person.pattern]
		lines.append(_row("Роль", role_text))
	if person.get("regular", false):
		lines.append(_row("Занятия", "%s–%s" % [_day_time(int(person.arrive_s)), _day_time(int(person.leave_s))]))
	var place := _place(person)
	if not place.is_empty():
		lines.append(_row("Место", place))
	lines.append(_row("Семья", "%d чел." % int(person.household_size)))
	for item: Array in [["Достаток", SOCIO, "socio"], ["Транспорт", TRANSPORT, "transport"], ["Общительность", CONTACT, "contact"],
			["Здоровье", HEALTH, "health"], ["Поведение", BEHAVIOR, "behavior"]]:
		if item[1].has(person.get(item[2], "")):
			lines.append(_row(item[0], item[1][person[item[2]]]))
	lines.append("")
	lines.append("[b]Сейчас[/b]: " + _where(person, clock))
	lines.append("")
	if person.has("disease"):
		lines.append_array(_disease(person, snap, clock))
		lines.append("")
	lines.append_array(_trip(person.get("trip", {}), clock))
	lines.append("")
	lines.append_array(_journal(person, clock))
	return "\n".join(lines)


## Болезнь жителя: истинное состояние модели, не наблюдение мэра.
static func _disease(p: Dictionary, snap: Dictionary, clock: Callable) -> PackedStringArray:
	var d: Dictionary = p.disease
	var zero := int(snap.get("patient_zero", -1))
	var lines := PackedStringArray(["[b]Болезнь[/b]: %s" % STAGES.get(d.stage, UNKNOWN)])
	if not d.get("infected", false):
		return lines
	if int(d.source) < 0:
		lines.append("  нулевой пациент: заражён в начале сценария, %s" % clock.call(int(d.time)))
	else:
		var where: String = INFECTED_AT.get(d.kind, UNKNOWN)
		if d.kind == "ride":
			where += ": %s" % _mode_text(d.get("mode", ""))
		lines.append("  заражён %s · %s" % [clock.call(int(d.time)), where])
		lines.append("  источник: %s" % _person_link(int(d.source), zero))
		var chain: PackedInt32Array = d.chain
		if chain.size() > 1:
			var parts := PackedStringArray()
			for i in mini(chain.size(), CHAIN_SHOWN):
				parts.append(_person_link(chain[i], zero))
			if chain.size() > CHAIN_SHOWN:
				parts.append("… ещё %d" % (chain.size() - CHAIN_SHOWN))
			lines.append("  цепочка до нулевого пациента, %d: %s" % [chain.size(), " ← ".join(parts)])
	for change: Dictionary in d.get("stages", []):
		lines.append("  • %s · %s" % [clock.call(int(change.time)), STAGES.get(change.stage, UNKNOWN)])
	if d.has("care"):
		lines.append_array(_care(d.care, int(snap.get("time", 0)), clock))
		if int(p.id) == zero:
			for event: Dictionary in snap.get("patient_care", []):
				lines.append("  • %s · %s%s" % [clock.call(int(event.time)), CARE_EVENTS.get(event.event, UNKNOWN),
					" на %s" % clock.call(int(event.slot)) if int(event.slot) >= 0 else ""])
	if d.has("bed"):
		lines.append_array(_bed(d.bed, int(snap.get("time", 0)), clock))
		if int(p.id) == zero:
			for event: Dictionary in snap.get("patient_beds", []):
				lines.append("  • %s · %s" % [clock.call(int(event.time)), BED_EVENTS.get(event.event, UNKNOWN)])
	if int(p.id) == zero:
		var infected: Array = snap.get("patient_infected", [])
		lines.append("  заразил: %d" % infected.size())
		for i in mini(infected.size(), CHAIN_SHOWN):
			var x: Dictionary = infected[i]
			lines.append("  • %s · %s · %s" % [clock.call(int(x.time)), _person_link(int(x.id), zero), INFECTED_AT.get(x.kind, UNKNOWN)])
		if infected.size() > CHAIN_SHOWN:
			lines.append("  … ещё %d" % (infected.size() - CHAIN_SHOWN))
	return lines


## Обращение к врачу (#116): запись, приём, результат и изоляция — флаги, а не стадии болезни.
static func _care(c: Dictionary, now: int, clock: Callable) -> PackedStringArray:
	var head := ""
	match c.state:
		"waiting":
			head = "решил обратиться, ещё не записан" if int(c.slot) < 0 else "ждёт новой записи"
		"booked":
			head = "записан на %s" % clock.call(int(c.slot))
		"travelling":
			head = "приём в %s, уже выехал" % clock.call(int(c.slot))
		"tested":
			head = "был на приёме %s, результат будет %s" % [clock.call(int(c.slot)), clock.call(int(c.result))]
		"done":
			head = "%s %s" % ["выявлен" if c.positive else "анализ отрицательный", clock.call(int(c.result))]
		"closed":
			head = "на приём не попал"
	var lines := PackedStringArray(["  [b]Врач[/b]: %s" % head])
	if int(c.missed) > 0:
		lines.append("  пропущено приёмов: %d" % int(c.missed))
	if c.state == "done" and now < int(c.isolated_until):
		lines.append("  в изоляции до %s" % clock.call(int(c.isolated_until)))
	return lines


## Больница (#117): очередь на койку, перевозка, лечение. Нехватка коек болезнь не останавливает.
static func _bed(b: Dictionary, now: int, clock: Callable) -> PackedStringArray:
	var head := ""
	match b.state:
		"waiting":
			head = "ждёт койку с %s" % clock.call(int(b.need))
		"assigned":
			head = "койка выделена %s, в пути" % clock.call(int(b.assigned))
		"admitted":
			head = "лежит с %s" % clock.call(int(b.admitted))
		"closed":
			if int(b.admitted) >= 0:
				head = "лежал с %s до %s" % [clock.call(int(b.admitted)), clock.call(int(b.closed))]
			else:
				head = "не доехал до конца болезни" if int(b.assigned) >= 0 else "койки не досталось"
	var lines := PackedStringArray(["  [b]Больница[/b]: %s" % head])
	if int(b.result) >= 0 and now > int(b.result):
		lines.append("  анализ при поступлении: %s, %s" % ["положительный, выявлен" if b.positive else "отрицательный", clock.call(int(b.result))])
	if now >= int(b.result) and now < int(b.isolated_until):
		lines.append("  в изоляции до %s" % clock.call(int(b.isolated_until)))
	return lines


static func _person_link(id: int, zero: int) -> String:
	return "[url=%d][color=#1f5fbf]%s %d[/color][/url]" % [id, "нулевой пациент" if id == zero else "житель", id]


## Место занятий; нет его или оно не назначено — пустая строка (строки в карточке нет).
static func _place(p: Dictionary) -> String:
	var index := int(p.get("place_index", -1))
	if index < 0 or index == PLACE_UNKNOWN:
		return ""
	var text: String = PLACE_KINDS.get(p.get("place_kind", ""), UNKNOWN)
	if str(p.get("place_ref", "")).begins_with("gateway:"):
		text += " за границей региона"
	if int(p.get("group", -1)) >= 0:
		text += " · коллектив %d чел." % int(p.get("group_size", 0))
	return text


static func _where(p: Dictionary, clock: Callable) -> String:
	var mode := _mode_text(p.get("route_mode", ""))
	match p.get("where", ""):
		"home", "place", "outside", "visit", "hospital":
			return ARRIVED[p.where]
		"walk":
			return "идёт пешком до %s" % clock.call(int(p.a))
		"car":
			return "едет на машине до %s" % clock.call(int(p.a))
		"wait":
			return "ждёт на остановке: %s" % mode
		"ride":
			return "едет: %s" % mode
		"post":
			return "ждёт проверки на посту кордона"
		"return":
			return "возвращается до %s" % clock.call(int(p.a))
	return UNKNOWN


static func _trip(trip: Dictionary, clock: Callable) -> PackedStringArray:
	var lines := PackedStringArray()
	var mode: String = trip.get("mode", "none")
	if not trip.get("current", false) and mode == "none":
		return lines
	var head := "[b]Поездка[/b]: " if trip.get("current", false) else "[b]Следующая поездка[/b]: %s, " % clock.call(int(trip.depart))
	if trip.get("returning", false):
		lines.append(head + "возвращается, не дождавшись")
	else:
		lines.append(head + "%s, %s" % [TRIP_KINDS.get(trip.get("kind", ""), UNKNOWN), TRIP_MODES.get(mode, mode)])
	if trip.get("rerouted", false):
		lines.append("  выбрал новый путь, не дождавшись транспорта")
	for leg: Dictionary in trip.get("legs", []):
		var minutes := "%d мин" % ceili(int(leg.duration_s) / 60.0)
		match leg.kind:
			"walk":
				lines.append("  • пешком %s" % minutes)
			"car":
				lines.append("  • машина %s" % minutes)
			"ride":
				lines.append("  • %s, остановок %d, %s" % [_mode_text(leg.get("mode", "")), int(leg.get("stops", 0)), minutes])
	if not trip.get("legs", []).is_empty() and not trip.get("rerouted", false) and not trip.get("returning", false):
		lines.append("  всего %d мин" % ceili(int(trip.get("time_s", 0)) / 60.0))
	return lines


static func _journal(p: Dictionary, clock: Callable) -> PackedStringArray:
	var lines := PackedStringArray()
	var journal: Array = p.get("journal", [])
	if journal.is_empty():
		return lines
	lines.append("[b]Журнал[/b]")
	var routes: Dictionary = p.get("journal_routes", {})
	for i in range(maxi(0, journal.size() - JOURNAL_SHOWN), journal.size()):
		lines.append("  " + _record(journal[i], routes, clock))
	return lines


static func _record(r: Dictionary, routes: Dictionary, clock: Callable) -> String:
	var time: String = clock.call(int(r.time))
	var route := func(index: int) -> String:
		var info: Dictionary = routes.get(index, {})
		return _mode_text(info.get("mode", ""))
	var text := ""
	match r.event:
		"depart":
			text = "выход %s, %s" % [TRIP_KINDS.get(TRIP_KINDS.keys()[clampi(int(r.b), 0, 5)], ""),
				TRIP_MODES.get(MODES[clampi(int(r.a), 0, 4)], "")]
		"queue":
			text = "на остановке: %s" % route.call(int(r.a))
		"board":
			text = "посадка"
		"alight":
			text = "высадка"
		"arrive":
			text = "прибытие: %s" % ARRIVED.get(SimSessionClient.WHEREABOUTS[clampi(int(r.a), 0, SimSessionClient.WHEREABOUTS.size() - 1)], "")
		"cancel":
			text = "не дождался: %s" % route.call(int(r.a))
		"returned":
			text = "вернулся в начало поездки"
		"hospital":
			text = "забрали в больницу"
		"discharged":
			text = "выписан из больницы домой"
		"denied":
			text = "не поехал: кордон, %s" % ("нет пропуска" if int(r.a) == 0 else "нет пути через посты")
		"free_way":
			text = "отпущен домой через границу кордона"
		"post_queue":
			text = "в очереди на посту кордона"
		"post_pass":
			text = "прошёл пост кордона"
		"post_cancel":
			text = "не дождался проверки на посту"
		"reroute":
			text = "новый путь: %s" % TRIP_MODES.get(MODES[clampi(int(r.a), 0, 4)], "")
		_:
			text = str(r.event)
	return "%s · %s" % [time, text]


static func _mode_text(mode: String) -> String:
	return TRANSIT_MODES.get(mode, mode if not mode.is_empty() else UNKNOWN)


## Метка времени: в сутках снимка — «07:31», иначе — «сутки 2, вт 07:31».
static func _clock(t: int, snap: Dictionary) -> String:
	var snap_time := int(snap.get("time", -1))
	if snap.is_empty() or t / SimSessionClient.SECONDS_PER_DAY == snap_time / SimSessionClient.SECONDS_PER_DAY:
		return _day_time(t % SimSessionClient.SECONDS_PER_DAY)
	return SimSessionClient.format_time(t, SimSessionClient.weekday_at(t, snap_time, int(snap.get("weekday", 0))))


## Время суток «08:40»; уход на следующих сутках — «+1 д 06:00».
static func _day_time(seconds: int) -> String:
	var day := seconds / SimSessionClient.SECONDS_PER_DAY
	var s := seconds % SimSessionClient.SECONDS_PER_DAY
	return "%s%02d:%02d" % ["+%d д " % day if day > 0 else "", s / 3600, (s % 3600) / 60]


static func _row(label: String, value: String) -> String:
	return "[color=#6b6b6b]%s:[/color] %s" % [label, value]
