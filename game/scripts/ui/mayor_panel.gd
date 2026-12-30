class_name MayorPanel
extends VBoxContainer

# Отчёт мэру (#118): выявленные случаи и умершие среди них по суткам отчёта, койки. Это наблюдение, а не
# истина: числа приходят с задержкой и только о тех, кого нашли анализом. Настоящие заражения и больные
# видны лишь при отладочном показе болезни (SimSessionClient.show_disease) — без него их нет и в снимке.
# Меры (#146): деньги, действующие и готовящиеся указы с расходом, потерянные за сутки рабочие часы, причина
# отказа. Нет ни отчётов, ни мер в сценарии — раздел скрыт.

const DAYS := 28            # столбцов на графике: последние сутки
const CHART_HEIGHT := 72.0
const TEXT := Color("#2b2b2b")
const MUTED := Color("#6b655e")
const GRID := Color("#d8d3cc")
const CASES := Color("#2a6fd6")
const TRUTH := Color("#c2410c")
const FONT_SIZE := 11
const LEFT := 44.0          # подписи оси
const BAR_MAX := 14.0
const DAY := 86400
const MEASURES := {"masks": "Маски", "remote": "Удалённая работа", "cordon": "Кордон"}
const PLACES := {"collective": "работа и учёба", "visit": "посещения", "ride": "транспорт"}
const FAILURES := {"rejected": "не хватает денег", "no_money": "отменён, кончились деньги", "refused": "нельзя выполнить"}
const FAILURE_SHOWN := DAY  # сколько секунд игры видна причина отказа

var _summary := Label.new()
var _truth := Label.new()
var _measures := Label.new()
var _chart := Chart.new()


# Столбцы — случаи в отчётах, линия — настоящие заражения тех же суток; ось одна.
class Chart:
	extends Control

	var first_day := 0
	var cases := PackedInt64Array()
	var deaths := PackedInt64Array()
	var infections := PackedInt64Array()   # пусто — истина не показана

	func _init() -> void:
		custom_minimum_size.y = CHART_HEIGHT
		mouse_filter = Control.MOUSE_FILTER_STOP
		resized.connect(queue_redraw)

	func top() -> int:
		var highest := 1
		for values: PackedInt64Array in [cases, infections]:
			for v in values:
				highest = maxi(highest, v)
		return highest

	func step() -> float:
		return (size.x - LEFT) / DAYS

	func _draw() -> void:
		var font := get_theme_default_font()
		var base := size.y - 14.0
		var height := base - 14.0
		var highest := top()
		draw_line(Vector2(LEFT, base), Vector2(size.x, base), GRID, 1.0)
		draw_line(Vector2(LEFT, base - height), Vector2(size.x, base - height), GRID, 1.0)
		draw_string(font, Vector2(0, base - height + 4.0), SessionPanel.number(highest), HORIZONTAL_ALIGNMENT_RIGHT, LEFT - 6.0, FONT_SIZE, MUTED)
		draw_string(font, Vector2(0, base + 4.0), "0", HORIZONTAL_ALIGNMENT_RIGHT, LEFT - 6.0, FONT_SIZE, MUTED)
		var width := minf(step() - 2.0, BAR_MAX)
		var line := PackedVector2Array()
		for i in cases.size():
			var x := LEFT + (i + 0.5) * step()
			if cases[i] > 0:
				var h := maxf(1.0, height * cases[i] / highest)
				draw_rect(Rect2(x - width / 2.0, base - h, width, h), CASES)
			if i < infections.size():
				line.append(Vector2(x, base - height * infections[i] / highest))
			if (first_day + i) % 7 == 0:
				draw_string(font, Vector2(x - 20.0, size.y - 2.0), str(first_day + i + 1), HORIZONTAL_ALIGNMENT_CENTER, 40.0, FONT_SIZE, MUTED)
		if line.size() > 1:
			draw_polyline(line, TRUTH, 2.0, true)
		elif line.size() == 1:
			draw_circle(line[0], 3.0, TRUTH)
		var x := LEFT
		x = _key(font, x, CASES, "выявлено за сутки")
		if not infections.is_empty():
			_key(font, x, TRUTH, "заразилось")

	func _key(font: Font, x: float, color: Color, text: String) -> float:
		draw_rect(Rect2(x, 2.0, 8.0, 8.0), color)
		draw_string(font, Vector2(x + 12.0, 10.0), text, HORIZONTAL_ALIGNMENT_LEFT, -1, FONT_SIZE, MUTED)
		return x + 28.0 + font.get_string_size(text, HORIZONTAL_ALIGNMENT_LEFT, -1, FONT_SIZE).x

	func _get_tooltip(at: Vector2) -> String:
		var i := int((at.x - LEFT) / step())
		if at.x < LEFT or i >= cases.size():
			return ""
		var text := "Сутки %d: случаев %s, умерло %s" % [first_day + i + 1, SessionPanel.number(cases[i]), SessionPanel.number(deaths[i])]
		if i < infections.size():
			text += "\nНа самом деле заразилось %s" % SessionPanel.number(infections[i])
		return text


func _init() -> void:
	name = "MayorPanel"
	visible = false
	add_theme_constant_override("separation", 4)
	for label: Label in [_summary, _truth, _measures]:
		label.add_theme_font_size_override("font_size", 13)
		label.add_theme_color_override("font_color", TEXT)
		label.autowrap_mode = TextServer.AUTOWRAP_WORD_SMART
		label.custom_minimum_size.x = SessionPanel.WIDTH - 16.0
	add_child(_summary)
	add_child(_chart)
	add_child(_truth)
	add_child(_measures)


func show_snapshot(snapshot: Dictionary) -> void:
	var mayor: Dictionary = snapshot.get("mayor", {})
	var measures: Dictionary = snapshot.get("measures", {})
	visible = not mayor.is_empty() or not measures.is_empty()
	_summary.visible = not mayor.is_empty()
	_chart.visible = not mayor.is_empty()
	_truth.visible = false
	_measures.visible = not measures.is_empty()
	if _measures.visible:
		_measures.text = measures_text(measures, snapshot.time)
	if mayor.is_empty():
		return
	var cases: PackedInt64Array = mayor.cases_by_day
	var text := "Отчёт мэру: выявлено %s (за сутки %s, за прошлые %s), умерло %s" % [SessionPanel.number(int(mayor.cases)),
		SessionPanel.number(cases[-1]), SessionPanel.number(cases[-2] if cases.size() > 1 else 0), SessionPanel.number(int(mayor.deaths))]
	if mayor.has("beds"):
		text += " · койки: занято %s из %s, ждут %s" % [SessionPanel.number(int(mayor.beds.busy)),
			SessionPanel.number(int(mayor.beds.total)), SessionPanel.number(int(mayor.beds.waiting))]
	_summary.text = text
	_chart.first_day = maxi(0, cases.size() - DAYS)
	_chart.cases = cases.slice(_chart.first_day)
	_chart.deaths = mayor.deaths_by_day.slice(_chart.first_day)
	_chart.infections = PackedInt64Array()
	var truth: Dictionary = snapshot.get("truth", {})
	_truth.visible = not truth.is_empty()
	if _truth.visible:
		_chart.infections = truth.infections.slice(_chart.first_day)
		var sick := 0
		for stage in ["E", "Ip", "Ia", "Is", "V", "H"]:
			sick += int(truth.stages[stage][-1])
		var infected := 0
		for n in truth.infections:
			infected += n
		_truth.text = "На самом деле: заразилось %s, сейчас больны %s, умерло %s" % [SessionPanel.number(infected),
			SessionPanel.number(sick), SessionPanel.number(int(truth.stages.D[-1]))]
	_chart.queue_redraw()


## Деньги, указы и потерянные часы строками. now — секунда снимка.
static func measures_text(measures: Dictionary, now: int) -> String:
	var lines := PackedStringArray(["Деньги: %s, доход %s, расход %s в сутки" % [SessionPanel.number(measures.money),
		SessionPanel.number(measures.income), SessionPanel.number(measures.daily_cost)]])
	for d: Dictionary in measures.decrees:
		lines.append(decree_text(d))
	var lost: Dictionary = measures.lost_h_by_day
	if not lost.illness.is_empty():
		lines.append("Потеряно рабочих часов за сутки: %s (болезнь %s, удалённая работа %s, кордон %s)" % [
			SessionPanel.number(lost.illness[-1] + lost.remote[-1] + lost.cordon[-1]), SessionPanel.number(lost.illness[-1]),
			SessionPanel.number(lost.remote[-1]), SessionPanel.number(lost.cordon[-1])])
	for i in range(measures.log.size() - 1, -1, -1):
		var x: Dictionary = measures.log[i]
		if now - x.time > FAILURE_SHOWN:
			break
		if FAILURES.has(x.event):
			lines.append("%s: указ %s" % [MEASURES[x.measure], FAILURES[x.event]] if x.event == "no_money"
					else "%s: %s" % [MEASURES[x.measure], FAILURES[x.event]])
			break
	return "\n".join(lines)


static func decree_text(d: Dictionary) -> String:
	var parts := PackedStringArray()
	if d.has("places"):
		parts.append(", ".join(PackedStringArray(d.places.map(func(p): return PLACES[p]))))
	if not d.active:
		parts.append("с суток %d, %02d:%02d" % [d.from / DAY + 1, d.from % DAY / 3600, d.from % 3600 / 60])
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
	return "%s: %s" % [MEASURES[d.measure], " · ".join(parts)]
