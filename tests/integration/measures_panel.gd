extends SceneTree

# Тест решений мэра (#147) на мини-городе tests/fixtures/sim_mini: панель MeasuresPanel щелчками мыши вводит и
# отменяет маски, удалённую работу и кордон, меняет посты; до подтверждения видны цена, срок, жители и улицы зоны;
# отказ ядра (нет денег, зона мала) закрывает ввод. Партия с открытой панелью, рисованием и движением камеры даёт то
# же состояние, что и партия с теми же указами без них.
# Запуск: godot --headless --path game --script ../tests/integration/measures_panel.gd

const FIXTURE := "../tests/fixtures/sim_mini"
const SCENARIO := "res://scenarios/test_epidemic.json"
const WAIT_MSEC := 60000
const DAY := 86400
const HOUR := 3600
const ZONE := [Vector2(35950, 36500), Vector2(36300, 36500), Vector2(36300, 36900), Vector2(35950, 36900)]

var failures := 0
var scenario := ""


func _initialize() -> void:
	if not ClassDB.class_exists("SimSession"):
		printerr("FAIL: класс SimSession не зарегистрирован (соберите native/)")
		quit(1)
		return
	_test_draft()
	# Текст, а не JSON: Godot при разборе превращает целые числа сценария в дробные.
	var text := FileAccess.get_file_as_string(SCENARIO)
	for change in [["\"moscow-2021\"", "\"synthetic-mini-city\""], ["\"min\": 0.25", "\"min\": 0.1"]]:
		check(text.contains(change[0]), "в сценарии нет %s" % change[0])
		text = text.replace(change[0], change[1])
	scenario = ProjectSettings.globalize_path("user://test-measures.json")
	var file := FileAccess.open(scenario, FileAccess.WRITE)
	file.store_string(text)
	file.close()
	var seen := await _play(true)
	var plain := await _play(false)
	check(not seen.is_empty() and seen == plain, "панель и камера меняют расчёт: %s и %s" % [seen, plain])
	await _test_confirm()
	DirAccess.remove_absolute(scenario)
	print("FAIL: %d" % failures if failures else "OK: все проверки панели мер пройдены")
	quit(1 if failures else 0)


func check(condition: bool, message: String) -> void:
	if not condition:
		failures += 1
		printerr("FAIL: ", message)


## Рисование без ядра: точки, улицы, посты по умолчанию и разница с действующими.
func _test_draft() -> void:
	var streets := []
	for x in [0, 1, 2, 100]:
		streets.append({"inner": x, "outer": x + 1000, "position": Vector2(x, 0), "edge_s": 5})
	check(CordonDraft.spread_posts(streets, 2) == [0, 3], "посты по всей границе: %s" % [CordonDraft.spread_posts(streets, 2)])
	check(CordonDraft.spread_posts(streets, 9).size() == 4, "постов не больше, чем улиц")
	var draft := CordonDraft.new()
	for p in [Vector2(0, 0), Vector2(100, 0), Vector2(100, 100)]:
		check(draft.add_point(p), "угол добавлен")
	check(not draft.add_point(Vector2(90, 20)) and draft.points.size() == 3, "точка внутри зоны углом не становится")
	draft.show_preview({"polygon": draft.polygon, "streets": streets}, 3)
	check(draft.posts.size() == 3 and not draft.toggle_post(1 if not draft.posts.has(1) else 2, 3), "постов не больше предела")
	check(draft.street_at(Vector2(98, 0), 5.0) == 3 and draft.street_at(Vector2(50, 0), 5.0) == -1, "улица под курсором")
	draft.remove_last_point()
	check(draft.posts.is_empty() and draft.streets.is_empty() and draft.preview.is_empty(), "без угла прежний расчёт не годится")
	draft.decree = 5
	draft.standing = {Vector2i(1, 1001): 0, Vector2i(2, 1002): 1}
	draft.show_preview({"polygon": draft.polygon, "streets": streets}, 8)
	draft.toggle_post(1, 8)
	draft.toggle_post(3, 8)
	check(draft.added() == [Vector2i(100, 1100)] and draft.removed() == [0], "разница постов: +%s −%s" % [draft.added(), draft.removed()])
	# Замена при полном числе постов: сначала снять, иначе новый не поместится; последний работающий остаётся.
	check(draft.changes(2) == [0, Vector2i(100, 1100)] and draft.changes(8) == [Vector2i(100, 1100), 0], "порядок замены: %s" % [draft.changes(2)])
	draft.working = {0: true, 1: true}
	check(draft.keeps_working(), "второй пост работает")
	draft.working = {0: true}
	check(not draft.keeps_working(), "снят последний работающий пост")


## Снимок на time; при равном времени — новее прежнего.
func fresh(client: SimSessionClient, time: int) -> Dictionary:
	var before := int(client.snapshot.get("version", 0))
	client.run_until(time)
	var started := Time.get_ticks_msec()
	while Time.get_ticks_msec() - started < WAIT_MSEC:
		await process_frame
		var snap := client.snapshot
		if int(snap.get("version", 0)) > before and int(snap.get("time", -1)) == time:
			return snap
	check(false, "нет снимка на %d: %s" % [time, client.status])
	return {}


## Щелчок левой кнопкой по середине кнопки через ввод окна.
func click(button: Button) -> void:
	await process_frame
	check(button.is_visible_in_tree() and not button.disabled, "кнопка «%s» недоступна" % button.text)
	var at := button.get_global_rect().get_center()
	check(root.get_visible_rect().has_point(at), "кнопка «%s» вне окна %s: %s" % [button.text, root.get_visible_rect(), at])
	var move := InputEventMouseMotion.new()   # кнопка срабатывает, только если курсор на ней
	move.position = at
	move.global_position = at
	root.push_input(move, true)
	for pressed in [true, false]:
		var event := InputEventMouseButton.new()
		event.button_index = MOUSE_BUTTON_LEFT
		event.pressed = pressed
		event.position = at
		event.global_position = at
		root.push_input(event, true)
	await process_frame


func of(snap: Dictionary, measure: String) -> Array:
	return snap.measures.decrees.filter(func(d): return d.measure == measure)


func wait_preview(panel: MeasuresPanel) -> void:
	var started := Time.get_ticks_msec()
	while panel.draft != null and panel.draft.preview.is_empty() and Time.get_ticks_msec() - started < WAIT_MSEC:
		await process_frame


## Партия на 6 суток с одними и теми же указами: через панель или прямо через клиент.
func _play(with_panel: bool) -> String:
	var client := SimSessionClient.new()
	root.add_child(client)
	var map: MapView = null
	var panel: MeasuresPanel = null
	var hud := CanvasLayer.new()
	if with_panel:
		map = MapView.new()
		panel = MeasuresPanel.new()
		root.add_child(map)
		hud.add_child(panel)   # как в игре: камера карты интерфейс не двигает
		root.add_child(hud)
		map.people.bind(client)
		panel.bind(client, map)
		check(not panel.visible, "без сессии панель скрыта")
	var fixture := ProjectSettings.globalize_path("res://").path_join(FIXTURE).simplify_path()
	client.start(fixture, scenario, ProjectSettings.globalize_path("user://test-person-store"))
	var started := Time.get_ticks_msec()
	while not client.is_ready() and Time.get_ticks_msec() - started < WAIT_MSEC and client.status.get("state") != "failed":
		await process_frame
	check(client.is_ready(), "сессия готова: %s" % [client.status])
	if not client.is_ready():
		return ""
	var snap := await fresh(client, HOUR)
	var streets := PackedInt32Array()

	# Сутки 1: маски без транспорта и удалённая работа.
	if with_panel:
		check(panel.visible and panel.collapsed, "панель свёрнута")
		await click(panel._header)
		panel._places.ride.button_pressed = false
		check(panel._price.masks.text.contains("с суток 2, 01:00") and panel._issue.masks.text.begins_with("Ввести за "),
				"срок и цена до ввода: %s, %s" % [panel._price.masks.text, panel._issue.masks.text])
		check(panel._price.remote.text.contains("с суток 4, 00:00"), "срок удалённой работы: %s" % panel._price.remote.text)
		await click(panel._issue.masks)
		check(client.waiting and panel._issue.remote.disabled and panel._error.visible, "на паузе указ ждёт")
	else:
		client.issue_decree("masks", PackedStringArray(["collective", "visit"]))
	snap = await fresh(client, 2 * HOUR)
	check(of(snap, "masks").size() == 1 and of(snap, "masks")[0].places == ["collective", "visit"], "маски: %s" % [snap.measures.decrees])
	if with_panel:
		await click(panel._issue.remote)
	else:
		client.issue_decree("remote")
	snap = await fresh(client, 3 * HOUR)
	check(of(snap, "remote").size() == 1, "удалённая работа: %s" % [snap.measures.decrees])
	if with_panel:
		check(not panel._issue.remote.visible and not panel._issue.masks.visible, "тот же указ второй раз не предлагается")
		panel._places.ride.button_pressed = true
		check(panel._issue.masks.visible, "с другими местами маски можно ввести заново")
		panel._places.ride.button_pressed = false

	# Кордон: зона по углам, посты по умолчанию.
	if with_panel:
		await click(panel._issue.cordon)
		check(panel.draft != null and panel._apply.disabled, "зона рисуется, вводить нечего")
		for p: Vector2 in [Vector2(36000, 36600), Vector2(36010, 36600), Vector2(36000, 36610)]:
			map.click_at(p)
		await wait_preview(panel)
		check(panel._apply.disabled and panel._editor_text.text.contains("слишком маленькая"), "малая зона: %s" % panel._editor_text.text)
		for i in 3:
			await click(panel._undo)
		check(panel.draft.points.is_empty() and panel._undo.disabled, "углы убраны")
		for p: Vector2 in ZONE:
			map.click_at(p)
			await wait_preview(panel) if panel.draft.points.size() > 2 else null
		var preview: Dictionary = panel.draft.preview
		check(preview.ok and preview.persons > 0 and preview.streets.size() == 2 and panel.draft.posts.size() == 2, "зона: %s" % preview)
		for part in ["жителей", "закроется остановок", "Постов 2 из 8, улиц через границу 2", "с суток 3, 00:00"]:
			check(panel._editor_text.text.contains(part), "до ввода не видно «%s»: %s" % [part, panel._editor_text.text])
		var price: int = snap.measures.prices.cordon.intro + 2 * snap.measures.prices.cordon.post_intro
		check(panel._apply.text == "Ввести за %s" % SessionPanel.number(price), "цена зоны: %s" % panel._apply.text)
		# Клик по улице снимает пост.
		map.click_at(panel.draft.streets[1].position)
		check(panel.draft.posts == [0], "пост снят щелчком: %s" % [panel.draft.posts])
		await click(panel._apply)
		check(panel.draft == null and not map.click_tool.is_valid(), "рисование закончено")
	else:
		client.preview_cordon(PackedVector2Array(ZONE))
		var preview: Dictionary = await client.cordon_previewed
		streets = PackedInt32Array([preview.streets[0].inner, preview.streets[0].outer, preview.streets[1].inner, preview.streets[1].outer])
		client.issue_cordon(PackedVector2Array(ZONE), streets.slice(0, 2))
	snap = await fresh(client, 4 * HOUR)
	var zone: Dictionary = of(snap, "cordon")[0]
	check(zone.posts.size() == 1 and not zone.active and zone.from == 2 * DAY and zone.polygon.size() == 4, "кордон готовится: %s" % zone)

	# Действующий кордон: второй пост вместо первого, камера двигается.
	snap = await fresh(client, 2 * DAY + 12 * HOUR)
	check(of(snap, "cordon")[0].active and of(snap, "cordon")[0].posts[0].working, "кордон действует: %s" % [of(snap, "cordon")])
	if with_panel:
		check(map.cordons.decrees.size() == 1, "зона на карте")
		check(MapCordonLayer.post_text({"waiting": 1200, "max_wait_s": 61, "passed": 7}) == "Ждут %s, до 2 мин\nПрошли 7" % SessionPanel.number(1200),
				"загрузка поста")
		map.meters_per_pixel = 1.0
		map.people.update_view(Rect2(35000, 36000, 2000, 2000), 1.0)
		await click(panel._rows[int(zone.index)].posts)
		await wait_preview(panel)
		check(panel.draft.posts.size() == 1 and panel._apply.disabled and panel.draft.removed().is_empty(), "посты кордона: %s" % [panel.draft.posts])
		map.click_at(panel.draft.streets[1].position)
		check(panel._apply.text.begins_with("Применить за ") and panel._editor_text.text.contains("Новых 1, работают с суток 3, 18:00"),
				"цена и срок поста: %s, %s" % [panel._apply.text, panel._editor_text.text])
		await click(panel._apply)
	else:
		client.add_cordon_post(int(zone.index), streets[2], streets[3])
	snap = await fresh(client, 2 * DAY + 20 * HOUR)
	check(of(snap, "cordon")[0].posts.size() == 2 and of(snap, "cordon")[0].posts[1].working, "второй пост работает: %s" % [of(snap, "cordon")])

	# Отмена всех мер.
	for measure in ["masks", "remote", "cordon"]:
		var index := int(of(snap, measure)[0].index)
		if with_panel:
			await click(panel._rows[index].repeal)
		else:
			client.repeal_decree(measure, index)
		snap = await fresh(client, int(snap.time) + 300)
	snap = await fresh(client, 4 * DAY)
	snap = await fresh(client, 4 * DAY + 300)
	check(snap.measures.decrees.is_empty(), "меры отменены: %s" % [snap.measures.decrees])
	var events := []
	for x: Dictionary in snap.measures.log:
		events.append("%s %s" % [x.measure, x.event])
	check(events == ["masks issued", "remote issued", "cordon issued", "masks in_force", "cordon in_force", "cordon post_added",
			"remote withdrawn", "masks repealed", "cordon repealed"], "журнал указов: %s" % [events])
	if with_panel:
		check(panel._rows.is_empty() and map.cordons.decrees.is_empty(), "строк и зон не осталось")
		print("OK: указы щелчками: ", events)
	if with_panel:
		client.status.state = "finished"
		panel.sync()
		for measure in ["masks", "remote", "cordon"]:
			check(panel._issue[measure].disabled, "после конца партии нельзя ввести: %s" % measure)
	snap = await fresh(client, 6 * DAY)
	client.request_snapshot(PackedInt32Array(), 0, PackedInt32Array(), true)
	snap = await fresh(client, 6 * DAY)
	var hash := String(snap.get("state_hash", ""))
	client.stop()
	for node: Node in [hud, map, client]:
		if node != null:
			node.queue_free()
	await process_frame
	return hash


# Указ на ходу: ожидание кончается не раньше снимка, в котором он уже исполнен.
func _test_confirm() -> void:
	var client := SimSessionClient.new()
	root.add_child(client)
	client.start(ProjectSettings.globalize_path("res://").path_join(FIXTURE).simplify_path(), scenario, ProjectSettings.globalize_path("user://test-person-store"))
	while not client.is_ready() and client.status.get("state") != "failed":
		await process_frame
	client.set_speed_index(SimSessionClient.SPEEDS.size() - 1)
	for i in 8:
		var issue := i % 2 == 0
		if issue:
			client.issue_decree("remote")
		else:
			client.repeal_decree("remote", int(of(client.snapshot, "remote")[0].index))
		var started := Time.get_ticks_msec()
		while client.waiting and Time.get_ticks_msec() - started < WAIT_MSEC:
			await process_frame
		check(not client.waiting and of(client.snapshot, "remote").size() == int(issue), "указ %d подтверждён раньше, чем исполнен: %s" % [i, client.snapshot.measures.log])
		if failures > 0:
			break
	client.stop()
	client.queue_free()
