class_name SimSessionClient
extends Node

# Клиент городской сессии (#45): оболочка над нативным SimSession. Расчёт идёт в потоке ядра; клиент в
# основном потоке каждый кадр читает состояние и новый опубликованный снимок и отдаёт их сигналами.
# Дерево сцены меняет только основной поток. Скорость — число интервалов в секунду (ступени SPEEDS),
# параметры модели она не меняет. Сценарий читается здесь (в экспорте res:// лежит в .pck), ядру
# передаётся текст.

signal status_changed(status: Dictionary)
signal snapshot_received(snapshot: Dictionary)
signal cordon_previewed(preview: Dictionary)
signal commands_changed

## Ступени скорости, интервалов в секунду (game_setting, решение автора по #45): пауза, 1, 4, 16, максимум.
const SPEEDS: Array[int] = [0, 1, 4, 16, -1]
const SPEED_NAMES: Array[String] = ["пауза", "1", "4", "16", "макс"]
const DEFAULT_SCENARIO := "res://scenarios/test_week.json"
const DEFAULT_STORE := "user://session-store"
const WEEKDAYS: Array[String] = ["пн", "вт", "ср", "чт", "пт", "сб", "вс"]
## Виды местонахождения ядра (Whereabouts) по порядку: point_where снимка — номер в этом списке.
const WHEREABOUTS: Array[String] = ["home", "place", "outside", "visit", "walk", "car", "wait", "ride", "return",
	"hospital", "post"]
## Стадии болезни ядра (Stage) по порядку: point_stage — номер в этом списке.
const STAGES: Array[String] = ["S", "E", "Ip", "Ia", "Is", "V", "H", "R", "D"]
const SECONDS_PER_DAY := 86400

var session: RefCounted = null   # SimSession; null — нативное ядро не загружено
var status := {}
var snapshot := {}
var speed_index := 0
var last_speed_index := 1        # ступень, к которой возвращает снятие паузы
var point_tiles := PackedInt32Array()   # запрос точек карты (#46): участки 2 км парами (ix, iy)
var point_limit := 0
var selected_id := -1            # выбранный житель (#47): его карточка, маршрут и журнал в снимках
## Отладочный показ болезни (#119): истинные стадии, источник и нулевой пациент. Пока он выключен, ядро
## не кладёт их в снимок, поэтому интерфейс не может их раскрыть.
var show_disease := false
var waiting := false             # указ отдан, но ядро ещё не дошло до границы интервала
var _wait_for := 0               # номер последнего отданного указа
var _preview_request := 0        # 0 — ответа не ждём
var _status_key := ""
var _failure := {}               # ошибка до ядра (сценарий не прочитан): держится до start или stop


func _init() -> void:
	name = "SimSessionClient"
	if ClassDB.class_exists("SimSession"):
		session = ClassDB.instantiate("SimSession")
	status = {"state": "idle"} if session != null else {"state": "failed", "code": "invalid_state",
		"message": "Нативное ядро не загружено (game/bin/mesim.gdextension)"}


func available() -> bool:
	return session != null


## Запустить сессию: пакет — каталог с manifest.json и sim/, сценарий — путь res:// или файловой системы.
## Прежняя сессия освобождается. Ошибка сценария — сразу в ответе и в status, ошибка пакета — позже в status.
func start(package_dir: String, scenario_path := DEFAULT_SCENARIO, store_dir := "") -> Dictionary:
	if session == null:
		return status.duplicate()
	var text := FileAccess.get_file_as_string(scenario_path)
	if text.is_empty():
		var problem := {"ok": false, "code": "io_error",
			"message": "Сценарий не прочитан: %s (%s)" % [scenario_path, error_string(FileAccess.get_open_error())]}
		stop()
		_set_failure(problem)
		return problem
	if store_dir.is_empty():
		store_dir = ProjectSettings.globalize_path(DEFAULT_STORE)
	_failure = {}
	speed_index = 0
	snapshot = {}
	selected_id = -1
	waiting = false
	_preview_request = 0
	var result: Dictionary = session.start(package_dir, text, store_dir)
	if not result.get("ok", false):
		_set_failure(result)
	else:
		poll()
	return result


## Прервать подготовку или расчёт и освободить сессию (ждёт поток ядра).
func stop() -> void:
	if session != null:
		session.stop()
		_failure = {}
		speed_index = 0
		snapshot = {}
		selected_id = -1
		waiting = false
		_preview_request = 0
		poll()


func set_speed_index(index: int) -> void:
	speed_index = clampi(index, 0, SPEEDS.size() - 1)
	if speed_index > 0:
		last_speed_index = speed_index
	if session != null:
		session.set_speed(SPEEDS[speed_index])
	poll()


func toggle_pause() -> void:
	set_speed_index(last_speed_index if speed_index == 0 else 0)


func run_until(time: int) -> void:
	if session != null:
		session.run_until(time)


## Точки для карты (#46): участки 2 км окна и предел точек. Мост раскладывает их по участкам в меши
## (point_tiles снимка). Выбранный житель остаётся в запросе.
func set_point_view(tiles: PackedInt32Array, max_points: int) -> void:
	point_tiles = tiles
	point_limit = max_points
	_request_view()


## Выбрать жителя по ID (-1 — снять выбор, #47): его подробности идут в каждом снимке, журнал прежнего
## выключается, нового — включается на ближайшей границе интервала (на паузе — при продолжении).
## Выбор — по ID, поэтому камера и выгрузка участков не меняют выбранного человека.
func select_person(id: int) -> void:
	if id == selected_id:
		return
	if session != null:
		if selected_id >= 0:
			session.set_journal(selected_id, false)   # журнал сценария ядро не выключает
		if id >= 0:
			session.set_journal(id, true)
	selected_id = id
	_request_view()


func set_show_disease(on: bool) -> void:
	if on != show_disease:
		show_disease = on
		_request_view()


## Подробности выбранного жителя из последнего снимка ({} — нет выбора или ещё нет снимка с ним).
func selected_person() -> Dictionary:
	for person: Dictionary in snapshot.get("selected", []):
		if int(person.id) == selected_id:
			return person
	return {}


## Меры мэра (#147): указ вступает в очередь команд на границе интервала. До снимка, где
## он исполнен (decrees_done), waiting: на паузе ядро его ещё не приняло.
func issue_decree(measure: String, places := PackedStringArray()) -> void:
	if session != null:
		session.issue_decree(measure, places)
		_wait_command()


func repeal_decree(measure: String, index: int) -> void:
	if session != null:
		session.repeal_decree(measure, index)
		_wait_command()


## Ввести зону: points — точки мэра, streets — пары узлов улиц с постами.
func issue_cordon(points: PackedVector2Array, streets: PackedInt32Array) -> void:
	if session != null:
		session.issue_cordon(points, streets)
		_wait_command()


func over() -> bool:
	return status.get("state", "") == "finished"


## Указы сейчас не принимаются: прежний ещё не дошёл до ядра или партия закончилась.
func closed() -> bool:
	return waiting or over()


func add_cordon_post(index: int, inner: int, outer: int) -> void:
	if session != null:
		session.add_cordon_post(index, inner, outer)
		_wait_command()


func remove_cordon_post(index: int, number: int) -> void:
	if session != null:
		session.remove_cordon_post(index, number)
		_wait_command()


## Расчёт зоны до указа идёт в потоке ядра; ответ — сигнал cordon_previewed. decree — номер изменяемого кордона.
func preview_cordon(points: PackedVector2Array, decree := -1) -> void:
	if session != null:
		_preview_request = session.request_cordon_preview(points, decree)


func _wait_command() -> void:
	waiting = true
	_wait_for = session.get_decrees_sent()
	commands_changed.emit()


func _request_view() -> void:
	var selected := PackedInt32Array([selected_id]) if selected_id >= 0 else PackedInt32Array()
	request_snapshot(point_tiles, point_limit, selected, false, show_disease)


## Что класть в снимки: точки участков 2 км (пары ix, iy), их предел, выбранные ID, хеш состояния, болезнь.
func request_snapshot(tiles := PackedInt32Array(), max_points := 0, selected := PackedInt32Array(), with_hash := false,
		with_disease := false) -> void:
	if session != null:
		session.request_snapshot(tiles, max_points, selected, with_hash, with_disease)


func is_ready() -> bool:
	return status.get("state", "") in ["ready", "finished"]


func is_preparing() -> bool:
	return status.get("state", "") == "preparing"


func _process(_delta: float) -> void:
	if session == null:
		return
	poll()
	var fresh: Dictionary = session.get_snapshot()
	if not fresh.is_empty():
		snapshot = fresh
		if waiting and int(fresh.decrees_done) >= _wait_for:
			waiting = false
			commands_changed.emit()
		snapshot_received.emit(fresh)
	if _preview_request > 0:
		var preview: Dictionary = session.get_cordon_preview()
		if int(preview.get("request", 0)) == _preview_request:
			_preview_request = 0
			cordon_previewed.emit(preview)


## Прочитать состояние ядра; сигнал — только если что-то видимое изменилось.
func poll() -> void:
	if session == null:
		return
	status = session.get_status()
	if not _failure.is_empty() and status.get("state") == "idle":
		status = _failure  # ядро не запускалось: показываем ошибку клиента, а не «idle»
	var key := "%s|%s|%s|%s|%s|%s" % [status.get("state"), status.get("stage"), status.get("time"), status.get("speed"),
		status.get("message"), snappedf(float(status.get("intervals_per_s", 0.0)), 0.1)]
	if key != _status_key:
		_status_key = key
		status_changed.emit(status)


func _set_failure(result: Dictionary) -> void:
	status = {"state": "failed", "code": result.get("code", ""), "message": result.get("message", "")}
	_failure = status
	_status_key = ""
	status_changed.emit(status)


func _exit_tree() -> void:
	if session != null:
		session.stop()


## День недели момента time по снимку (его время и день недели).
static func weekday_at(time: int, snap_time: int, snap_weekday: int) -> int:
	return posmod(snap_weekday + time / SECONDS_PER_DAY - snap_time / SECONDS_PER_DAY, 7)


## «Сутки 1, пн 08:35» — сутки сценария с единицы, день недели и время суток.
static func format_time(time: int, weekday: int) -> String:
	var second := time % SECONDS_PER_DAY
	return "сутки %d, %s %02d:%02d" % [time / SECONDS_PER_DAY + 1, WEEKDAYS[clampi(weekday, 0, 6)],
		second / 3600, (second % 3600) / 60]


## Каталог пакета для сессии: родитель каталога участков map/, если там есть расчётные таблицы.
static func package_dir_for_map(map_dir: String) -> String:
	var dir := map_dir.simplify_path().get_base_dir()
	if FileAccess.file_exists(dir.path_join("manifest.json")) and FileAccess.file_exists(dir.path_join("sim/index.json")):
		return dir
	return ""
