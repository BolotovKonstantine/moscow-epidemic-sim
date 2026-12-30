#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "mesim/disease.h"
#include "mesim/illness_trips.h"
#include "mesim/measures.h"
#include "mesim/medicine.h"
#include "mesim/mobility.h"
#include "mesim/sim_clock.h"
#include "mesim/status.h"
#include "mesim/transmission.h"

// Сессия ядра (#45, docs/sim-core.md#интерфейс-ядра): сценарий, подготовка всего региона из пакета
// (жители, места, расписания, регулярные поездки — с диска, если уже посчитаны), продвижение часами
// по интервалам с командами на границах и снимок только для чтения. Сессия не знает о Godot: мост
// (native/godot_bridge) владеет ею в одной расчётной задаче и передаёт команды и снимки.

namespace mesim {

// Сценарий — JSON с версией схемы (docs/sim-core.md#сценарий). Значения — game_setting.
// Прежние версии читаются: 1 — без болезни, 2 — без медицины, 5 — без мер.
constexpr uint32_t kScenarioSchemaVersion = 8;
constexpr size_t kMaxScenarioBytes = 1 << 20;
constexpr size_t kMaxJournalIds = 64;

// Нулевой пациент (#115): конкретный житель — по ID или розыгрышем среди подходящих.
struct PatientZero {
	bool without_latent = false;  // начальная стадия Ip вместо E
	bool by_id = true;
	uint32_t id = 0;
	uint8_t min_age = 0, max_age = kMaxAge;  // розыгрыш: возраст включительно
	bool regular_trips = false;              // розыгрыш: только с регулярными поездками
};

// Вымышленная болезнь сценария; все числа — game_setting.
struct DiseaseScenario {
	DiseaseSettings settings;  // health — по кодам kHealthLevels
	std::array<double, kPresenceKinds> contact_rate_per_h{};
	StayHomeSettings stay_home;
	PatientZero patient;
};

struct ScenarioConfig {
	std::string name;
	std::string package_id;
	std::string package_version;  // пустая — любая версия пакета
	uint64_t seed = 0;            // жители, места, расписания и рейсы — разные потоки RNG одного seed
	ClockConfig clock;
	uint32_t days = 7;            // длительность: поездки и рейсы только раньше days суток
	std::vector<uint32_t> journal_ids;  // полный журнал этих жителей (до kMaxJournalIds)
	bool has_disease = false;           // без болезни — только движение
	DiseaseScenario disease;
	bool has_medicine = false;          // без медицины никто не обращается к врачу
	MedicineSettings medicine;
	bool has_measures = false;          // без мер команды указов отклоняются
	MeasureSettings measures;
	bool has_cordon = false;            // объект measures.cordon
	CordonSettings cordon;
};

// Строгий разбор: неизвестные поля, неверные типы и значения вне диапазона — format_error с сообщением.
Status parse_scenario(const std::string &text, ScenarioConfig &out);
Status read_scenario(const std::string &path, ScenarioConfig &out);

// Этапы подготовки — для показа хода старта; номера только растут.
enum class SessionStage : uint8_t { idle, city, population, network, places, visits, requests, plans, mobility, ready, count };
constexpr int kSessionStages = static_cast<int>(SessionStage::count);
const char *session_stage_name(SessionStage stage);  // по-русски, для игрока

struct SessionOptions {
	std::string store_dir;  // хранилище мест и планов (#43); пустое — считать всё при каждом старте
	unsigned threads = 0;   // 0 — по числу ядер; результат от числа потоков не зависит
	uint64_t path_cache_bytes = uint64_t(1) << 30;
	uint32_t reroute_window_s = 300;
	const std::atomic<bool> *cancel = nullptr;  // поднятый флаг прерывает подготовку с кодом cancelled
	std::atomic<uint8_t> *stage = nullptr;      // сюда пишется текущий SessionStage
	// Серии вспышек (#120): болезнь, медицина и нулевой пациент — по своему seed, а жители, места и рейсы —
	// по seed сценария, поэтому планы поездок берутся из хранилища.
	bool own_disease_seed = false;
	uint64_t disease_seed = 0;
	// Нулевых пациентов по тому же правилу розыгрыша: в большом городе их вспышки почти не встречаются, и
	// один прогон даёт столько независимых вспышек. patient_zero() — первый, тот же, что при одном.
	uint32_t patients = 1;
};

struct SessionReport {
	double stage_s[kSessionStages] = {};
	bool places_from_store = false;
	bool plans_from_store = false;
	uint64_t memory_bytes = 0;
};

// Снимок (docs/sim-core.md#потоки-команды-и-снимки). Участки — сетка 2 км плоскости карты, та же,
// что у участков карты уровня 2: участок (ix, iy) — квадрат от (ix·2000, iy·2000) м.
constexpr uint32_t kSnapshotTileM = 2000;
constexpr uint32_t kSnapshotPointLimit = uint32_t(1) << 21;

struct SnapshotRequest {
	std::vector<int32_t> tiles;      // пары (ix, iy) участков 2 км, для которых нужны точки
	uint32_t max_points = 0;         // не больше kSnapshotPointLimit
	std::vector<uint32_t> selected;  // подробности этих ID, не больше kMaxJournalIds
	bool with_disease = false;       // истинные стадии, заражения и нулевой пациент (#119); без этого снимок их не выдаёт
	bool with_hash = false;          // посчитать хеш состояния (проверки, не для каждого кадра)
};

// Выбранный житель (#47): профиль, назначение, текущее положение, маршрут и журнал — всё из ядра.
// Внешние ID — как у карты и пакета: здание и остановка «w123» (тип и номер OSM), маршрут «r123»
// с номером куска, внешний вход «gateway:<номер>».
struct SelectedPerson {
	uint32_t id = 0;
	uint8_t age = 0, role = 0, flags = 0;
	uint16_t profile = 0;
	uint32_t household = 0, home = 0;
	uint32_t household_size = 0;
	uint32_t place = kRouteNone;  // конец поездки места (здание или внешний вход) или kRouteNone
	uint32_t place_index = 0xFFFFFFFFu;  // место #41 (Population::place) или метка kPlaceNone
	uint8_t place_kind = 0;       // PlaceKind места
	uint32_t place_capacity = 0;  // оценка (estimated)
	uint32_t group = 0xFFFFFFFFu, group_size = 0;  // коллектив места или kGroupNone
	std::string home_ref, place_ref;
	// Расписание: личные времена занятий (секунды суток) и график работающего (WorkPattern).
	bool regular = false;
	uint32_t arrive_s = 0, leave_s = 0;
	uint8_t pattern = 0;
	Location location;
	std::string location_ref;     // здание, вход или остановка точки привязки
	uint32_t route = kRouteNone;  // маршрут ожидания или поездки
	uint8_t route_mode = 0;
	std::string route_ref;
	float x = 0.0f, y = 0.0f;     // положение (MobilitySim::placement) в метрах плоскости карты
	TripRoute trip;               // текущая или следующая поездка с геометрией
	std::string trip_from_ref, trip_to_ref;
	bool trip_ok = true;          // геометрия получена (иначе — только вид и концы)
	std::vector<std::string> leg_refs;  // у участков в рейсе — маршрут, у остальных — пусто
	std::vector<uint8_t> leg_modes;
	bool journaled = false;       // журнал ведётся (из journal_ids сценария или по команде)
	bool journal_pinned = false;  // из journal_ids сценария: с начала и не выключается
	int64_t journal_since = -1;   // начало журнала
	std::vector<LogRecord> journal;
	// Маршруты записей журнала queue и cancel (a — номер маршрута сети): внешний ID и вид, по возрастанию номера.
	std::vector<uint32_t> journal_routes;
	std::vector<std::string> journal_route_refs;
	std::vector<uint8_t> journal_route_modes;
	// Болезнь (#119) — истинное состояние, только по запросу with_disease; иначе stage — S, infected — false.
	uint8_t stage = 0;            // Stage
	bool infected = false;        // заражён (или был заражён), в том числе нулевой пациент
	InfectionRecord infection;    // когда, кем и где; источник — модельная атрибуция
	std::string infection_ref;    // здание (семьи, места, посещения) или маршрут рейса
	uint8_t infection_mode = 0;   // вид транспорта рейса
	std::vector<uint32_t> infection_chain;  // источник, его источник, … до нулевого пациента
	std::vector<StageRecord> stages;        // переходы стадий по возрастанию времени
	bool has_care = false;        // обращался к врачу (#116)
	CareRecord care;
	bool has_bed = false;         // болел тяжело, и в сценарии есть больницы (#117)
	BedRecord bed;
	std::string hospital_ref;     // пусто — койки ещё нет
	std::string clinic_ref;       // здание его поликлиники
};

// Пропавшие рабочие часы закончившихся суток (#146), в секундах; смена из дома уже с долей kRemoteLossPercent.
struct ActivityDay {
	uint64_t illness_s = 0, remote_s = 0, cordon_s = 0;
};

// Указ, каким его видит мэр: готовится или действует. Деньги — 1/1000 суточной единицы.
struct MayorPost {
	uint32_t number = 0;  // в указе: им снимают пост (kCommandCordonPostOff)
	float x = 0.0f, y = 0.0f;
	bool working = false, removed = false;
	uint32_t inner = kRouteNone, outer = kRouteNone;  // улица
	PostStatus status;
};
struct MayorDecree {
	uint32_t index = 0;
	Measure measure = Measure::masks;
	uint32_t from = 0;    // секунда вступления
	bool active = false;  // иначе готовится
	bool ending = false;  // отмена в ближайшую полночь
	uint8_t places = 0;   // у масок
	int64_t daily = 0, spent = 0;
	uint32_t yes = 0, asked = 0;  // последняя оценка соблюдения; asked = 0 — её ещё нет
	// Кордон: отменённые поездки и пропавшие часы — за последние закончившиеся сутки и всего.
	Polygon polygon;
	std::vector<MayorPost> posts;
	LostWork::Zone day, total;
};

// Во что обойдётся и когда вступит указ, изданный сейчас. Деньги — 1/1000 суточной единицы.
struct DecreePrice {
	uint32_t from = 0;
	int64_t intro = 0, daily = 0;  // у масок — за каждый вид мест, у кордона — за зону без постов
};
struct MayorPrices {
	DecreePrice masks, remote, cordon;
	bool has_cordon = false;
	int64_t post_intro = 0, post_daily = 0, new_post = 0;
	uint32_t new_post_from = 0, max_posts = 0, max_zones = 0;
};

constexpr double kCordonReachM = 1000.0;  // угол зоны не дальше от зданий региона

// Зона до издания указа: что мэр видит, пока рисует её.
struct CordonPreview {
	Status status;             // можно ли её ввести сейчас, не считая денег и постов
	Polygon polygon;
	double area_km2 = 0.0;
	uint32_t persons = 0;      // живут внутри
	uint32_t stops = 0;        // остановок и станций закроется
	std::vector<PostSite> streets;
};

struct Snapshot {
	int64_t time = 0;
	uint32_t weekday = 0;
	uint64_t persons = 0;
	uint64_t counts[kWhereabouts] = {};  // сумма равна persons
	// Агрегаты по участкам: сетка [tile_x0, tile_x0 + tile_nx) × [tile_y0, tile_y0 + tile_ny), по строкам.
	int32_t tile_x0 = 0, tile_y0 = 0;
	uint32_t tile_nx = 0, tile_ny = 0;
	// Положение жителя — его точка привязки (Anchor), а в пути — точка на прямой участка пути на время
	// снимка (MobilitySim::placement, #46).
	std::vector<uint32_t> tile_present;  // жителей с положением в участке
	std::vector<uint32_t> tile_moving;   // из них в пути: пешком, на машине, в очереди, в рейсе, возвращаются
	// Положение вне сетки — у остановки маршрута за границей региона (рейс или очередь там): сетка
	// строится по зданиям, входам и остановкам внутри региона. tile_present + beyond = persons.
	uint64_t beyond = 0;
	uint64_t beyond_moving = 0;
	// Точки (положения) запрошенных участков в порядке ID, не больше max_points; points_total — всего в этих участках.
	std::vector<float> point_xy;
	std::vector<uint32_t> point_id;
	std::vector<uint8_t> point_where;
	std::vector<uint8_t> point_stage;  // Stage; пусто без with_disease
	uint64_t points_total = 0;
	std::vector<SelectedPerson> selected;  // в порядке запроса; ID вне населения пропускаются
	uint32_t journals = 0;            // журналов ведётся
	uint64_t journal_refused = 0;     // включений журнала сверх предела
	// Что видит мэр (#118): выявленные по суткам отчёта, койки. Есть всегда, если отчёты есть в сценарии.
	bool has_reports = false;
	std::vector<ReportDay> report_days;  // сутки 0 … текущие
	uint64_t report_cases = 0, report_deaths = 0;
	bool has_hospitals = false;  // больницы есть в сценарии (#117); с отчётами или with_disease
	uint64_t beds = 0, beds_busy = 0, beds_waiting = 0;  // коек, занято (вместе с теми, кого везут), ждут койку
	// Меры мэра (#146): есть всегда, если меры есть в сценарии. Истинного соблюдения здесь нет.
	bool has_measures = false;
	int64_t money = 0, income = 0, daily_cost = 0;  // 1/1000 суточной единицы; income — за последние сутки
	uint32_t broke_at = kNeverBroke;                // когда кончатся деньги при нынешних указах
	bool bankrupt = false;                          // бюджет ушёл в минус: партия проиграна
	MayorPrices prices;
	std::vector<MayorDecree> decrees;               // действующие и готовящиеся по номеру
	std::vector<DecreeRecord> decree_log;           // весь журнал указов
	std::vector<ActivityDay> activity;              // закончившиеся сутки
	// Болезнь — истинные числа, не наблюдения мэра (#118). has_disease — болезнь есть в сценарии;
	// остальное заполнено только при with_disease (disease_shown).
	bool has_disease = false;
	bool disease_shown = false;
	uint64_t stages[kStages] = {};             // сумма равна persons
	std::vector<DiseaseDay> disease_days;      // истинный ряд: переходы по суткам, 0 … текущие
	uint64_t infections[kPresenceKinds] = {};  // заражений с начала по виду группы, без нулевого пациента
	uint32_t patient_zero = kNoSource;
	float patient_x = 0.0f, patient_y = 0.0f;  // его положение
	std::vector<StageRecord> patient_stages;        // все его переходы
	std::vector<InfectionRecord> patient_infected;  // кого заразил он; первая запись — он сам
	std::vector<CareEvent> patient_care;            // его обращение к врачу
	std::vector<HospitalEvent> patient_beds;        // его путь через больницу
	bool has_medicine = false;                 // медицина есть в сценарии
	uint64_t care[kCareStates] = {};           // обратившихся по состоянию
	uint64_t detected = 0;                     // положительных результатов
	uint64_t missed_visits = 0;
	bool has_hash = false;
	uint64_t state_hash = 0;
	uint64_t fill_usec = 0;  // время заполнения (замер, на состояние не влияет)

	uint64_t memory_bytes() const;
};

// Память сессии по частям (замер #49), байты по ёмкости массивов. total — их сумма, как memory_bytes().
struct SessionMemory {
	uint64_t population = 0;       // жители (SoA), семьи и здания
	uint64_t network = 0;          // сеть маршрутов
	uint64_t car_ch = 0;           // CH машины
	uint64_t places = 0;           // места и коллективы #41
	uint64_t visits = 0;           // кандидаты посещений
	uint64_t trips = 0;            // регулярные поездки сессии (планы)
	uint64_t residents = 0;        // состояние движения жителей (SoA MobilitySim)
	uint64_t event_queue = 0;      // очередь событий
	uint64_t runs_queues = 0;      // рейсы, очереди на остановках, журналы
	uint64_t path_cache = 0;       // общий кеш путей
	uint64_t disease = 0;          // стадии, риск групп, решения о поездках, медицина, меры
	uint64_t cordons = 0;          // сети и планы при кордонах
	uint64_t snapshot_index = 0;   // точки привязки и внешние ID для снимков
	uint64_t total = 0;
};

class Session {
public:
	Session();
	~Session();
	Session(const Session &) = delete;
	Session &operator=(const Session &) = delete;

	// Подготовить сессию: прежнее состояние освобождается сразу, при ошибке сессия пуста.
	Status create(const std::string &package_dir, const ScenarioConfig &scenario, const SessionOptions &options,
			SessionReport *report = nullptr);
	void clear();
	bool ready() const;

	const ScenarioConfig &scenario() const;
	const std::string &package_context() const;  // пакет@версия#хеш индекса/версия ядра
	int64_t now() const;
	int64_t end_time() const;  // days × сутки
	uint32_t interval_s() const;
	uint64_t persons() const;

	// Команда — на границу интервала не раньше now() (docs/sim-core.md#интерфейс-ядра). Виды —
	// kCommandJournalOn/Off (mobility.h), target — ID жителя; kCommandDecree … kCommandCordonPostOff (measures.h), если меры
	// есть в сценарии. Другой вид, ID или мера — invalid_argument.
	Status submit(const Command &command, int64_t &applied_at);
	// До границы time в [now(), end_time()]; результат не зависит от разбиения на порции.
	Status advance_to(int64_t time);

	// Только чтение состояния; out переиспользует память прежнего снимка.
	void fill_snapshot(const SnapshotRequest &request, Snapshot &out) const;
	uint64_t state_hash() const;
	bool conserved() const;
	uint64_t violation_count() const;
	const MobilitySim &mobility() const;
	const DiseaseSim &disease() const;  // без болезни в сценарии — пустой
	const MedicineSim &medicine() const;  // без медицины в сценарии — пустой
	const MeasuresSim &measures() const;  // без мер в сценарии — пустой
	const Cordons &cordons() const;       // без кордонов — пустой
	// Кордон для команды kCommandCordon (measures.h): зона — оболочка точек, посты — улицы (пары узлов из
	// cordon_streets). Вызывается, как submit, из потока расчёта.
	Status propose_cordon(const Polygon &points, const std::vector<std::pair<uint32_t, uint32_t>> &streets, uint32_t &index);
	std::vector<PostSite> cordon_streets(const Polygon &points) const;  // где можно поставить пост
	// Зона для показа до указа; decree — номер кордона, который меняют (его зона не мешает сама себе).
	CordonPreview preview_cordon(const Polygon &points, uint32_t decree = kRouteNone) const;
	const TransmissionSim &transmission() const;  // без болезни в сценарии — пустой
	Role person_role(uint32_t id) const;
	uint32_t patient_zero() const;      // kNoSource — болезни нет
	uint64_t memory_bytes() const;
	SessionMemory memory_parts() const;

private:
	struct State;
	std::unique_ptr<State> s_;
};

} // namespace mesim
