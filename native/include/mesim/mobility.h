#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <vector>

#include "mesim/cordon.h"
#include "mesim/event_queue.h"
#include "mesim/presence.h"
#include "mesim/sim_clock.h"
#include "mesim/status.h"
#include "mesim/trip_planner.h"

// Движение жителей (#43, docs/mobility.md): поездки по расписаниям, модельные рейсы с вместимостью и
// вагонами, очереди на позициях маршрутов, предел ожидания и возвращение, внешнее состояние и группы
// (рейс, вагон) с интервалами присутствия. Правила — эталон #39 (tests/scenarios/README.md#правила-
// эталона), с которым ядро совпадает побитово на сценах mobility_*. События — в порядке (время, ID):
// жители — свои ID, рейсы — 2³¹ + номер рейса в суточном расписании. Независимые события одной минуты
// исполняются в нескольких потоках, результат от их числа не зависит
// (docs/sim-core.md#движение-в-нескольких-потоках). Весь регион считается одним и
// тем же алгоритмом: камера и видимость участков на него не влияют.

namespace mesim {

class CityData;
class MinuteWheel;
class WorkerPool;

// Где житель: ровно одно значение в каждый момент.
enum class Whereabouts : uint8_t { home, place, outside, visit, walk, car, wait, ride, back, hospital, post, count };
constexpr int kWhereabouts = static_cast<int>(Whereabouts::count);
// Имена как в эталоне; back — «return» (возвращение после отмены), post — в очереди или на проверке у поста кордона.
const char *whereabouts_name(Whereabouts w);

// Поездка дня: туда (дом → место), обратно (место → дом), посещение (дом → здание посещения) и
// возвращение с посещения; приём у врача (дом → поликлиника, #116) и возвращение с него. Номера — как в
// журнале эталона.
enum class TripKind : uint8_t { outbound, back, visit, visit_back, clinic, clinic_back, count };

// Транспорт (game_setting, таблицы transit_modes и mobility пакета): вместимость рейса (0 — рейс
// никого не берёт) и число вагонов по виду, предел ожидания в очереди, интервал по спросу (#44):
// доля вместимости в б.п. (0 — интервалы базовые) и наименьший интервал вида.
struct FleetParams {
	std::vector<uint32_t> capacity;
	std::vector<uint8_t> wagons;  // 1..16
	uint32_t max_wait_s = 1800;
	uint32_t demand_load_bp = 0;          // 0..10000
	std::vector<uint32_t> min_headway_s;  // по виду; нужен, если demand_load_bp > 0
};

// Учёт загрузки при выборе пути (docs/mobility.md): штраф и число итераций метода последовательных средних.
struct CrowdingParams {
	double penalty = 1.0;
	uint32_t iterations = 3;
};

Status fleet_params_from_city(const CityData &city, FleetParams &fleet, CrowdingParams &crowding);
Status check_fleet_params(const FleetParams &fleet, uint32_t mode_count);

// Запланированная поездка. target — здание посещения (для visit и visit_back), иначе kRouteNone.
struct ScheduledTrip {
	uint32_t time = 0;
	TripKind kind = TripKind::outbound;
	uint32_t target = kRouteNone;
};

// Рабочая смена: выезд из дома и длина занятия.
struct Shift {
	uint32_t out = 0;
	uint32_t length_s = 0;
};

// Расписание жителей. Функции чистые: результат зависит только от жителя, времени и данных
// расписания, поэтому у жителя не хранится список поездок.
class Schedule {
public:
	virtual ~Schedule() = default;
	// Ближайшая поездка из точки, где житель стоит (at_home — дома, иначе на месте работы или учёбы
	// или вне региона), со временем не раньше t. Поездки, начинающиеся из другой точки, не
	// возвращаются. false — поездок больше нет.
	virtual bool next_trip(uint32_t id, bool at_home, uint32_t t, ScheduledTrip &out) const = 0;
	// Поездка, назначенная самим прибытием (посещение после возвращения домой, уход с посещения),
	// со временем не раньше now. false — обычное расписание (next_trip).
	virtual bool after_arrival(uint32_t id, TripKind arrived, uint32_t now, uint32_t target, ScheduledTrip &out) const {
		(void)id;
		(void)arrived;
		(void)now;
		(void)target;
		(void)out;
		return false;
	}
	// Поездка из дома после работы на дому (#143) вместо смены с выездом в t: то же посещение, что назначило
	// бы возвращение домой. false — обычное расписание (next_trip).
	virtual bool after_remote(uint32_t id, uint32_t t, ScheduledTrip &out) const {
		(void)id;
		(void)t;
		(void)out;
		return false;
	}
	// Последняя рабочая смена с выездом не позже t и не раньше суток до t: для потерянных часов (#146).
	// false — такой нет или житель не работник.
	virtual bool last_shift(uint32_t id, uint32_t t, Shift &out) const {
		(void)id;
		(void)t;
		(void)out;
		return false;
	}
};

// Начинать ли поездку в момент выезда (#114): go — да; skip — эта пропускается, следующая — по расписанию;
// never — житель больше не ездит; remote — смена проходит дома (#143), потом посещение, как после возвращения.
// Уже начатая поездка идёт до конца.
enum class TripDecision : uint8_t { go, skip, never, remote };

class TripGate {
public:
	virtual ~TripGate() = default;
	// Функция чистая: вызывается из разных потоков и может повториться с тем же ответом.
	virtual TripDecision decide(uint32_t id, TripKind kind, uint32_t t) const = 0;
};

// Разовая поездка из дома (приём у врача, #116): место выезда по расписанию она занимает только у того,
// кто в начале минуты стоит дома. Пришедший раньше by остаётся в здании до until, опоздавший сразу едет
// обратно; потом — обычное расписание. Планы — по обычным правилам выбора пути.
struct Errand {
	uint32_t id = 0;
	uint32_t depart = 0;
	uint32_t by = 0, until = 0;
	uint32_t building = 0;
	TripPlan there, back;
};

// Житель поступает в больницу (#117) или выписан домой. В больнице он не ездит и ни в какую группу
// присутствия не входит; назначенный выезд пропадает, после выписки — обычное расписание.
struct HospitalMove {
	uint32_t id = 0;
	uint32_t building = 0;  // только при поступлении
	bool admitted = true;
};

// Жители для движения. Концы — коды сети (здания, затем внешние входы). plan_index — первая из двух
// записей (туда, обратно) в plans или kRouteNone, если регулярных поездок нет. Указатели не владеют
// данными и должны жить, пока жив MobilitySim.
struct MobilityPopulation {
	size_t persons = 0;
	const uint32_t *home = nullptr;
	const uint32_t *place = nullptr;  // kRouteNone — места нет
	const uint8_t *car = nullptr;     // транспортный профиль «автомобиль»
	const uint32_t *plan_index = nullptr;
	const TripPlan *plans = nullptr;
	size_t plan_count = 0;
	Cordons *cordons = nullptr;       // кордоны (#144); nullptr — их в партии не бывает
};

// Ожидаемое время регулярной поездки (номер в plans) по действующим кордонам.
uint32_t planned_time(const MobilityPopulation &pop, uint32_t plan);

// Регулярные поездки жителя: оба плана есть и ни один не «нет пути».
bool has_regular_trips(const MobilityPopulation &pop, uint32_t id);

// Расписание эталона #39: каждые сутки d выезд в d·86400 + arrive_by − время пути туда (если не
// раньше 0), обратно в d·86400 + leave_at (на сутки позже, если leave_at < arrive_by); только раньше
// horizon. Посещений нет.
class FixedSchedule : public Schedule {
public:
	// worker — 1 у работников (nullptr — ни у кого): только их смены отдаёт last_shift.
	FixedSchedule(const MobilityPopulation &pop, const uint32_t *arrive_by, const uint32_t *leave_at, uint32_t horizon,
			const uint8_t *worker = nullptr) :
			pop_(&pop), arrive_by_(arrive_by), leave_at_(leave_at), horizon_(horizon), worker_(worker) {}
	bool next_trip(uint32_t id, bool at_home, uint32_t t, ScheduledTrip &out) const override;
	bool last_shift(uint32_t id, uint32_t t, Shift &out) const override;

private:
	const MobilityPopulation *pop_;
	const uint32_t *arrive_by_;
	const uint32_t *leave_at_;
	uint32_t horizon_;
	const uint8_t *worker_;
};

enum class LogEvent : uint8_t { depart, queue, board, alight, arrive, cancel, returned, reroute, hospital, discharged,
	denied, free_way, post_queue, post_pass, post_cancel };

// Запись журнала: depart — (вид поездки TripMode, TripKind); queue и cancel — (маршрут, позиция);
// board и alight — (сутки рейса, номер, вагон); arrive — (Whereabouts); reroute — (вид нового пути
// TripMode, начальная и конечная остановки транспортом, у пешего 0, 0); hospital — (здание). Кордон: denied — (0 —
// нельзя через границу, 1 — нет пути); free_way — домой прежним путём без контроля; post_* — (номер поста).
struct LogRecord {
	uint32_t time = 0;
	uint32_t id = 0;
	LogEvent event = LogEvent::depart;
	uint32_t a = 0, b = 0, c = 0;
};

// Интервал присутствия в группе (рейс, вагон).
struct PresenceInterval {
	uint32_t day = 0, number = 0, route = 0, wagon = 0, id = 0;
	uint32_t board_pos = 0, alight_pos = 0, board_t = 0, alight_t = 0;
};

// Модельный рейс в суточном расписании.
struct RunInfo {
	uint32_t day = 0, number = 0, route = 0, depart = 0;
};

// Место жителя для снимка: home/place/visit/hospital — здание; outside — номер входа; wait — маршрут,
// позиция, время предела; ride — сутки, номер рейса, вагон; walk/car/return — время конца участка; post — номер
// поста, 0, время конца терпения.
struct Location {
	Whereabouts where = Whereabouts::home;
	uint32_t a = 0, b = 0, c = 0;
};

// Точка жителя для снимка (#45): конец поездки (здание или внешний вход) либо остановка. Дома, на
// месте, на посещении и вне региона — сама точка; в очереди — остановка очереди; в рейсе — остановка
// текущей позиции рейса. В пути — грубая привязка до интерполяции по маршруту (#46): пеший участок
// к первой посадке, весь путь пешком или на машине и возвращение после отмены — начало поездки;
// пересадка — остановка следующей посадки; последний участок после транспорта — цель поездки.
struct Anchor {
	bool stop = false;
	uint32_t index = 0;  // остановка или код конца; коды постов кордона — Cordons::post_code
};

// Положение жителя для снимка (#46): прямая между концами текущего участка пути и доля пройденного
// на now(). Дома, на месте, на посещении, вне региона и в очереди — from = to = точка привязки,
// along = 0. Пешком: от начала поездки или остановки выхода к остановке посадки или цели (после
// нового пути #44 — от остановки ожидания); на машине — от начала к цели; в рейсе — между соседними
// остановками рейса; возвращение после отмены — от остановки ожидания к началу поездки. Доля — по
// времени участка: только чтение состояния, расчётных событий нет.
struct Placement {
	Anchor from, to;
	float along = 0.0f;  // [0, 1]
};

// Маршрут жителя для карточки (#47): текущая поездка или, если житель стоит, следующая по расписанию.
// Геометрия — как TripPlanner::expand по плану поездки; после нового пути (#44) — от остановки ожидания
// по закреплённому пути, при возвращении после отмены — от остановки ожидания к началу поездки по
// прямой (как положение в снимке). Только чтение: события и состояние не меняются.
struct TripRoute {
	bool current = false;         // поездка идёт сейчас; иначе — следующая
	TripKind kind = TripKind::outbound;
	TripMode mode = TripMode::none;  // none — поездок больше нет
	bool rerouted = false;
	bool returning = false;
	uint32_t depart = kNoEvent;   // следующая поездка: время выезда
	uint32_t from = kRouteNone;   // концы поездки (коды сети); при возвращении to — начало поездки
	uint32_t to = kRouteNone;
	TripGeometry geometry;
};

struct ActiveRun {
	RunInfo run;
	uint32_t next_pos = 0;
	std::vector<uint32_t> riders;  // в порядке посадки
};

struct WaitingQueue {
	uint32_t route = 0, pos = 0;
	std::vector<uint32_t> ids;  // по порядку прихода
};

// Семьи и коллективы для групп присутствия (#113). Указатели не владеют данными. Коллектив —
// kNoGroup, если его нет.
struct PresenceGroups {
	const uint32_t *household = nullptr;        // житель → семья; nullptr — присутствие не ведётся
	const uint32_t *household_first = nullptr;  // семьи + 1: члены семьи — ID подряд
	uint32_t households = 0;
	const uint32_t *collective = nullptr;       // житель → коллектив (#41)
	const uint32_t *collective_first = nullptr;
	const uint32_t *collective_members = nullptr;
	uint32_t collectives = 0;
};

struct MobilityOptions {
	uint32_t horizon = kNoEvent;  // рейсы отправляются и поездки начинаются только раньше
	bool log_all = false;         // полный журнал всех жителей (малые сцены)
	bool keep_intervals = false;  // хранить интервалы присутствия (малые сцены)
	bool keep_runs = false;       // хранить список рейсов (малые сцены)
	bool reverse_init = false;    // регистрация в обратном порядке — только для проверки независимости
	// Полный журнал выбранных ID (нулевой пациент и до 64 выбранных): кольцо на ID. Эти журналы
	// идут с начала и не выключаются; остальные включаются командой (kCommandJournalOn) с её границы.
	std::vector<uint32_t> journal_ids;
	uint32_t journal_capacity = 4096;
	uint32_t journal_limit = 64;  // журналов одновременно, вместе с journal_ids
	// Новые пути после предела ожидания (#44) считаются заранее порциями по окну времени в нескольких
	// потоках: одно дерево на (позиция очереди, период). Результат от окна и числа потоков не зависит —
	// путь зависит только от остановки, маршрута, периода и цели; без готового — тот же расчёт на месте.
	uint32_t reroute_window_s = 300;
	// Деревья новых путей хранятся по (позиция очереди, период): в следующих окнах ждут у тех же
	// остановок. Предел памяти — за недавно нужными; на результат не влияет.
	uint64_t reroute_tree_bytes = uint64_t(160) << 20;
	unsigned threads = 0;  // 0 — по числу ядер
	// Порции работы потоков внутри окна: события жителей и группы остановок. На результат не влияют;
	// тесты берут 1, чтобы малые сцены тоже считались в нескольких потоках.
	uint32_t resident_chunk = 128;
	uint32_t cluster_chunk = 4;
	PresenceGroups presence;
};

struct MobilityStats {
	uint64_t trips = 0;
	uint64_t by_mode[kTripModes] = {};
	uint64_t arrivals = 0;
	uint64_t boardings = 0;
	uint64_t left_behind = 0;   // не поместились при приходе рейса
	uint64_t cancelled = 0;
	uint64_t cancelled_back = 0;  // из них обратных: житель остаётся на месте до следующей поездки
	uint64_t cancelled_by_mode[16] = {};  // по виду транспорта очереди, где сработал предел
	uint64_t returned = 0;
	uint64_t skipped = 0;       // выездов отменено по решению TripGate
	uint64_t rerouted = 0;        // новый путь после предела ожидания (#44): всего
	uint64_t rerouted_walk = 0;   // из них пешком
	uint64_t reroute_trees = 0;   // построено деревьев новых путей (заранее и на месте)
	uint64_t reroute_ready = 0;   // взято готовых, посчитанных заранее
	double reroute_s = 0.0;       // время расчёта новых путей заранее (замер, на результат не влияет)
	uint64_t intervals = 0;
	uint64_t runs = 0;          // рейсов создано
	uint64_t run_events = 0;
	uint64_t resident_events = 0;
	uint64_t path_rebuilds = 0;  // путь не нашёлся в кеше и восстановлен деревом
	uint64_t max_queue = 0;
	uint64_t max_onboard = 0;
	uint64_t groups = 0;        // групп (рейс, вагон) хотя бы с одним пассажиром у завершённых рейсов
	uint64_t max_group = 0;     // наибольшее число пассажиров группы за рейс
	uint64_t violations = 0;
	// Кордон (#144, #145).
	uint64_t denied = 0;          // поездок не начато: нельзя через границу или нет пути
	uint64_t denied_work = 0;     // из них на работу и учёбу
	uint64_t free_ways = 0;       // домой без контроля: иначе не добраться
	uint64_t post_passed = 0;
	uint64_t post_cancelled = 0;  // не дождались у поста
	uint64_t post_wait_s = 0;     // ожидание прошедших, человеко-секунд
	uint64_t max_post_queue = 0;
};

// Пропавшие рабочие смены (#146, docs/measures.md#бюджет-и-потерянная-активность): полная длина смен, на которые
// житель не выехал. Состояние движения от них не зависит.
struct LostWork {
	struct Zone {
		uint32_t decree = 0;
		uint64_t cancelled = 0;  // поездок: не начато и не дождались у поста
		uint64_t lost_s = 0;     // из cordon_s
	};
	uint64_t illness_s = 0;  // болезнь, приём, изоляция, больница
	uint64_t remote_s = 0;   // смены из дома, целиком: какая их часть потеряна, решает отчёт
	uint64_t cordon_s = 0;   // не пропустил кордон или не дождался у поста
	uint64_t planned_s = 0;  // все смены: и начатые, и пропавшие
	std::vector<Zone> zones;  // по возрастанию номера указа

	Zone &zone(uint32_t decree);
	void add(const LostWork &other);
};

// Пост для мэра: очередь и суточные итоги.
struct PostStatus {
	uint32_t waiting = 0;    // вместе с проверяемым
	uint32_t passed = 0;     // с полуночи
	uint32_t max_wait_s = 0; // наибольшее ожидание прошедших с полуночи
};

// Нарушения инвариантов, найденные по ходу (все нули — норма).
struct MobilityViolations {
	uint64_t schedule = 0;     // событие не позже текущего времени или отклонено очередью
	uint64_t terminus = 0;     // пассажиры на конечной
	uint64_t capacity = 0;     // рейс сверх вместимости
	uint64_t state = 0;        // событие в неожиданном состоянии
	uint64_t path = 0;         // путь транспорта не получен
};

// Команды движения (Command::kind, target — ID жителя). Журнал выбранного (#47) включается и
// выключается на границе интервала: запись начинается с неё, прежней истории нет. Журнал состояния
// не меняет (в хеш не входит). Включение сверх journal_limit не выполняется (journal_refused).
constexpr uint32_t kCommandJournalOn = 1;
constexpr uint32_t kCommandJournalOff = 2;

class MobilitySim : public PresenceView {
public:
	MobilitySim();
	MobilitySim(const MobilitySim &) = delete;
	MobilitySim &operator=(const MobilitySim &) = delete;
	// Снимает закрепления путей кеша у поездок в пути: кеш общий и переживает симуляцию.
	~MobilitySim() override;
	// Сеть, планировщик и кеш должны жить, пока жив MobilitySim. seed — сессии (поток транспорта).
	Status init(const TripPlanner &planner, PathCache &cache, const FleetParams &fleet, uint64_t seed,
			const MobilityPopulation &pop, const Schedule &schedule, const MobilityOptions &options);

	uint32_t now() const { return now_; }
	// Исполнить события со временем строго меньше t (t ≥ now()).
	Status advance_to(uint32_t t);

	// Модель для SimClock::advance_to(время, модель): события интервала движение исполняет само.
	void apply_command(const Command &command);
	Status run_interval(int64_t begin, int64_t end);
	// Время следующего события жителя (в очереди — предел ожидания) или kNoEvent.
	uint32_t next_time(uint32_t id) const { return next_[id]; }

	size_t persons() const { return pop_.persons; }
	Whereabouts where(uint32_t id) const { return Whereabouts(loc_[id]); }
	Location location(uint32_t id) const;
	Anchor anchor(uint32_t id) const;
	Placement placement(uint32_t id) const;
	const uint64_t *counts() const { return counts_; }
	std::vector<ActiveRun> active_runs() const;   // рейсы с пассажирами по (сутки, номер)
	std::vector<WaitingQueue> queues() const;     // непустые очереди по позиции
	const std::vector<LogRecord> &log() const { return log_; }
	std::vector<LogRecord> journal(uint32_t id) const;  // по времени
	// Время начала журнала жителя или kNoEvent, если журнала нет (кольцо хранит последние записи).
	uint32_t journal_since(uint32_t id) const;
	size_t journal_count() const { return journals_.size(); }
	uint64_t journal_refused() const { return journal_refused_; }
	// Маршрут текущей или следующей поездки (TripRoute); ws — буфер вызывающего потока.
	Status trip_route(uint32_t id, RouteWorkspace &ws, TripRoute &out) const;
	// Группы присутствия (options.presence). Получатель вызывается после каждого окна движения из
	// вызывающего потока; ставится после init, nullptr — отключить. Пул потоков общий с движением.
	void set_presence_observer(PresenceObserver *observer) { observer_ = observer; }
	// Решение о каждом выезде (nullptr — ездят все); задаётся до начала движения.
	void set_trip_gate(const TripGate *gate) { gate_ = gate; }
	// Между окнами движения: назначить разовые поездки с выездом не раньше now(); started[i] = 0 — житель не
	// дома, поездки не будет. У жителя не больше одной такой поездки сразу.
	Status start_errands(const std::vector<Errand> &errands, std::vector<uint8_t> &started);
	// Житель сейчас в здании, куда приехал разовой поездкой.
	bool at_errand(uint32_t id) const {
		return loc_[id] == uint8_t(Whereabouts::visit) && kind(id) == TripKind::clinic_back;
	}
	// Между окнами движения: перемещения исполнятся в момент now() началом следующего окна. Забрать можно
	// только того, кто стоит дома, на месте или на посещении (can_admit).
	Status move_hospital(const std::vector<HospitalMove> &moves);
	bool can_admit(uint32_t id) const {
		const Whereabouts w = Whereabouts(loc_[id]);
		return w == Whereabouts::home || w == Whereabouts::place || w == Whereabouts::visit;
	}
	const TripPlanner &planner() const { return *planner_; }
	// Кордоны (pop.cordons): зоны и посты Cordons::posts() изменились. Вступает началом следующего окна, раньше
	// остальных событий: очереди снятых зон проходят, стоящие получают новые пути и время выезда.
	void change_cordons(std::vector<CordonZone> zones) {
		zones_ = std::move(zones);
		zones_changed_ = true;
	}
	// Подготовить между интервалами часть будущей смены: Cordons::prepare потоками движения.
	Status prepare_cordons(const std::vector<CordonZone> &zones, const std::vector<uint32_t> &open, uint32_t steps);
	uint32_t cordon_changed_at() const { return cordon_changed_at_; }  // последняя смена зон или постов; kNoEvent — не было
	PostStatus post_status(uint32_t post) const;
	// Между окнами движения: пропавшее с прошлого вызова.
	LostWork take_lost_work();
	// Житель умер в секунду t: дальше его смены не считаются, ни в больнице, ни на приёме. Между окнами движения.
	void death(uint32_t id, uint32_t t);
	const RoutePoint &point(uint32_t code) const;  // точка конца поездки или поста
	// Спланировать разовые поездки между окнами потоками и буферами движения; пути — в общий кеш.
	Status plan_trips(const std::vector<TripRequest> &requests, TripPlan *out);
	WorkerPool &workers() { return *pool_; }
	PresenceLayout presence_layout() const override { return layout_; }
	void standing_groups(uint32_t first, uint32_t count, uint32_t *out) const override;
	uint32_t present_group(uint32_t id) const override;
	size_t carriers() const override { return layout_.rides > 0 ? runs_.size() : 0; }
	void riders(size_t carrier, std::vector<PresentRider> &out) const override;
	bool members(uint32_t group, std::vector<uint32_t> &out) const override;
	PresencePlace describe(uint32_t group) const override;
	// Маршрут, на котором житель ждёт или едет, иначе kRouteNone.
	uint32_t current_route(uint32_t id) const;
	const std::vector<PresenceInterval> &intervals() const { return intervals_; }
	const std::vector<RunInfo> &runs() const { return run_list_; }
	const MobilityStats &stats() const { return stats_; }
	const MobilityViolations &violations() const { return violations_; }
	uint64_t violation_count() const;
	// Численность сходится с числом жителей.
	bool conserved() const;
	uint64_t memory_bytes() const;
	// Из них времена событий жителей и минутные колёса.
	uint64_t event_bytes() const;
	// Хеш времён следующих событий и последнего события — как EventQueue::state_hash общей очереди.
	uint64_t event_hash() const;
	// Хеш состояния: место и событие каждого жителя, рейсы и очереди; не зависит от раскладки памяти.
	uint64_t state_hash() const;

private:
	struct PostEntry {  // в очереди: едущие к врачу раньше, затем (время прихода, ID)
		uint8_t order = 1;
		uint32_t since = 0, id = 0;
		bool operator<(const PostEntry &o) const {
			return order != o.order ? order < o.order : since != o.since ? since < o.since : id < o.id;
		}
	};
	struct PostQueue {
		std::vector<PostEntry> waiting;  // по порядку
		bool busy = false;
		PostEntry serving;
		uint32_t wake = kNoEvent;        // следующее событие поста
		std::vector<std::pair<uint32_t, uint32_t>> limits;  // (конец терпения, ID) по времени; прошедшие отбрасываются при исполнении
		size_t limit_head = 0;
		uint32_t day = 0;
		PostStatus today;
	};
	// Поток расчёта, событие группы остановок и её входящие события — mobility.cpp.
	struct Lane;
	struct StopEvent;
	struct Cluster;
	struct Rider {
		uint32_t id;
		uint32_t board_t;
		uint8_t alight, wagon, board_pos;
	};
	struct Run {
		uint32_t route = 0, day = 0, number = 0, depart = 0, next_time = 0;
		uint32_t pos = 0;
		bool active = false;
		// Событие рейса прервано: этому жителю нужен путь, которого нет в кеше (номер следующей записи журнала).
		uint32_t paused = kRouteNone, paused_seq = 0;
		uint32_t first_group = 0;  // группа присутствия вагона 0
		std::vector<Rider> onboard;
		std::array<uint32_t, 16> wagon_riders{};  // пассажиров вагона за рейс (группа (рейс, вагон))
	};
	struct RouteGen {  // состояние генератора рейсов маршрута между сутками
		uint32_t tm = 0;
		bool phased = false;
		bool done = false;
	};
	struct Reroute {  // новый путь, посчитанный заранее: житель, позиция очереди, время предела
		uint32_t id = 0, pos = 0, time = 0;
		bool early = false;          // посчитан заранее, а не в событии предела
		uint32_t slot = kRouteNone;  // закреплённая запись кеша для транспорта
		TripPlan plan;
	};
	struct Waiting {  // житель в очереди: предел ожидания и позиция выхода его поездки
		uint32_t id = 0;
		uint32_t limit = 0;
		uint8_t alight = 0;
	};
	struct StopQueue {  // очередь на позиции маршрута в порядке (время прихода, ID)
		std::vector<Waiting> items;
		uint32_t head = 0;     // первые head записей уже ушли
		bool checked = false;  // позиция стоит в checks_ на предел одного из ждущих
		size_t size() const { return items.size() - head; }
		void drop(size_t n);   // убрать n первых
	};
	struct Journal {
		uint32_t id = 0;
		uint32_t head = 0;
		uint32_t since = 0;
		bool pinned = false;  // из journal_ids: не выключается
		std::vector<LogRecord> ring;
	};

	const RouteNetwork *net_ = nullptr;
	const TripPlanner *planner_ = nullptr;
	PathCache *cache_ = nullptr;
	const Schedule *schedule_ = nullptr;
	FleetParams fleet_;
	MobilityPopulation pop_;
	MobilityOptions options_;
	uint64_t transit_key_ = 0;
	std::vector<Reroute> ready_;  // по возрастанию ID
	struct KeptTree {  // дерево нового пути для (позиция очереди, период)
		uint64_t key = 0;
		uint32_t used = 0;  // последнее окно, где дерево понадобилось
		std::unique_ptr<StopTree> tree;
	};
	std::vector<KeptTree> trees_;  // по возрастанию ключа
	uint32_t tree_window_ = 0;

	// Расчёт окна в нескольких потоках (docs/sim-core.md#движение-в-нескольких-потоках).
	std::unique_ptr<WorkerPool> pool_;
	std::vector<std::unique_ptr<Lane>> lanes_;       // по потоку пула
	std::vector<uint32_t> pos_cluster_;              // позиция маршрута → группа остановок
	std::unique_ptr<Cluster[]> clusters_;
	uint32_t cluster_count_ = 0;
	std::unique_ptr<MinuteWheel> residents_due_;     // ID жителей (кроме ждущих и едущих)
	std::unique_ptr<MinuteWheel> runs_due_;          // слоты рейсов
	std::unique_ptr<MinuteWheel> checks_due_;        // позиции маршрутов, где может сработать предел ожидания
	std::vector<uint32_t> due_[3];                   // буферы текущей минуты
	uint32_t window_end_ = 0;
	uint64_t last_key_ = 0;                          // последнее исполненное событие (время, ID)
	bool any_event_ = false;

	uint32_t now_ = 0;
	bool initializing_ = false;

	// Разовые поездки по возрастанию ID; законченные помечает поток жителя, убирает start_errands.
	struct ActiveErrand {
		Errand errand;
		uint32_t since = 0;  // с этой секунды смены, пропущенные из-за поездки, ещё не сосчитаны; UINT32_MAX — умер
		bool done = false;
		bool free = false;  // обратно — прежним путём без контроля
	};
	std::vector<ActiveErrand> errands_;
	std::map<uint32_t, uint32_t> in_hospital_;  // житель → с какой секунды смены ещё не сосчитаны
	// Выезды по расписанию, уступившие место разовым: записи минуты, которые колесо ещё отдаст.
	std::map<uint32_t, std::vector<uint32_t>> replaced_;
	std::vector<HospitalMove> moves_;  // исполнит следующее окно
	// Кордоны (#144, #145).
	std::vector<CordonZone> zones_;
	bool zones_changed_ = false;
	uint32_t cordon_changed_at_ = kNoEvent;
	Buffer<uint8_t> regime_;           // режим кордонов начатой поездки; 0 — обычные пути
	std::vector<PostQueue> posts_;     // по номеру поста
	uint32_t post_cluster_ = kRouteNone;
	struct VisitBack {  // возвращение с посещения, которое отрезал кордон
		uint32_t id = 0, building = 0;
		TripPlan plan;
		bool done = false;  // житель начал следующее посещение: запись больше не действует
	};
	std::vector<VisitBack> visit_backs_;  // по возрастанию ID

	// Жители (SoA).
	Buffer<uint8_t> loc_;       // Whereabouts
	Buffer<uint8_t> kind_;      // TripKind текущей или запланированной поездки | участок между постами | kReroute…
	Buffer<uint8_t> leg_;       // 0 — к очереди посадки, 1 — к цели, 2 — к посту
	Buffer<uint8_t> ride_ix_;
	// Начало поездки плюс всё время ожидания в очередях: возвращение после отмены идёт
	// now − moved_ (пройденный путь без ожидания). Время прихода в очередь не хранится: в очереди
	// событие жителя — предел ожидания, приход = его время − max_wait.
	Buffer<uint32_t> moved_;
	// wait — позиция очереди; ride — слот рейса; посещение и больница — здание; после предела ожидания (новый
	// путь или возвращение) — позиция очереди, где ждал (начало участка для положения в снимке), или kAtPost | пост.
	Buffer<uint32_t> ref_;
	Buffer<uint32_t> next_;     // время следующего события или kNoEvent
	Buffer<uint32_t> path_;     // закреплённая запись кеша на время поездки транспортом
	uint64_t counts_[kWhereabouts] = {};

	// Рейсы и очереди.
	std::vector<RouteGen> gen_;
	uint32_t days_generated_ = 0;
	uint32_t numbers_ = 0;  // предел номеров рейса в сутках (сущности очереди)
	std::vector<Run> runs_;
	std::vector<uint32_t> free_runs_;
	std::vector<StopQueue> waiting_;  // по позиции маршрута

	// Группы присутствия. Рейсы суток занимают блок (сутки mod 2) подряд по номеру.
	PresenceLayout layout_;
	PresenceObserver *observer_ = nullptr;
	const TripGate *gate_ = nullptr;
	struct RideBlock {
		uint32_t day = 0;
		std::vector<uint32_t> first;  // по номеру рейса: первая группа внутри блока
		std::vector<uint32_t> slot;
		std::vector<uint32_t> route;
	};
	std::vector<RideBlock> blocks_;  // по layout_.ride_blocks

	std::vector<LogRecord> log_;
	std::vector<Journal> journals_;  // по возрастанию ID
	uint64_t journal_refused_ = 0;
	std::vector<PresenceInterval> intervals_;
	std::vector<RunInfo> run_list_;
	MobilityStats stats_;
	MobilityViolations violations_;

	void set_loc(Lane &lane, uint32_t id, Whereabouts w);
	void record(Lane &lane, uint32_t id, LogEvent e, uint32_t a = 0, uint32_t b = 0, uint32_t c = 0);
	void schedule_resident(Lane &lane, uint32_t id, uint32_t t);
	void settle(Lane &lane, uint32_t id, uint32_t t);
	void after_arrival(Lane &lane, uint32_t id, TripKind arrived);
	void plan_for(uint32_t id, TripPlan &plan, TripRequest &request) const;
	void begin_trip(Lane &lane, uint32_t id);
	void begin_at(Lane &lane, uint32_t id, uint32_t t);  // выезд сейчас или событием в t
	size_t errand_index(uint32_t id) const;
	const Errand &errand(uint32_t id) const;
	void finish_errand(Lane &lane, uint32_t id, uint32_t t);
	uint64_t shifts_between(uint32_t id, uint32_t from, uint32_t to) const;  // длина смен с выездом в [from, to)
	void lose_to_cordon(Lane &lane, uint32_t id, uint32_t decree, bool queued);
	void run_hospital_moves();
	void drop_replaced(uint32_t minute, std::vector<uint32_t> &due);
	void after(Lane &lane, uint32_t id, uint32_t secs);
	void walk(Lane &lane, uint32_t id, uint32_t secs, uint8_t leg);
	void leg_done(Lane &lane, uint32_t id);
	void arrive(Lane &lane, uint32_t id);
	void enqueue(Lane &lane, uint32_t id);
	void resident_event(Lane &lane, uint32_t id);
	void release_path(Lane &lane, uint32_t id);
	void release_all_paths();
	void reset();
	static constexpr uint8_t kRerouted = 0x80;     // участок идёт по новому пути после предела ожидания
	static constexpr uint8_t kRerouteUsed = 0x40;  // новый путь за поездку уже был
	static constexpr uint8_t kStage = 0x10;        // единица номера участка между постами (биты 4–5)
	static constexpr uint32_t kAtPost = 0x80000000u;
	TripKind kind(uint32_t id) const { return TripKind(kind_[id] & 0x0F); }
	uint32_t stage(uint32_t id) const { return (kind_[id] >> 4) & 3; }
	uint8_t regime(uint32_t id) const { return regime_.data() == nullptr ? uint8_t(0) : regime_[id]; }
	bool moving(uint32_t id) const;
	uint8_t plan_regime(uint32_t id) const { return pop_.cordons == nullptr ? uint8_t(0) : moving(id) ? regime_[id] : pop_.cordons->current(); }
	const TripPlanner &planner_of(uint32_t id) const { return pop_.cordons == nullptr ? *planner_ : pop_.cordons->planner(regime_[id]); }
	const TripPlanner &planner_of(const TripPlan &plan) const {
		return pop_.cordons == nullptr ? *planner_ : pop_.cordons->tagged(tree_tag(plan.tree));
	}
	void whole_plan(uint32_t id, TripPlan &plan, TripRequest &request) const;  // поездка целиком, вид бывает cordon
	const CordonTrip *cordon_trip(uint32_t id) const;                          // nullptr — путь не через посты
	const VisitBack *visit_back(uint32_t id) const;
	void forget_visit_back(uint32_t id);
	bool begin_cordon(Lane &lane, uint32_t id, bool &free);
	bool acquire_path(Lane &lane, uint32_t id, const TripPlan &plan, const TripRequest &request);
	void resume(Lane &lane, uint32_t id);
	uint32_t walk_time(uint32_t id, const RoutePoint &a, const RoutePoint &b) const;
	const TripPlanner &tagged_planner(uint32_t tag) const { return tag == 0 ? *planner_ : pop_.cordons->tagged(uint8_t(tag)); }
	void begin_leg(Lane &lane, uint32_t id, const TripPlan &plan);
	uint8_t last_leg(uint32_t id) const;
	uint32_t event_cluster(uint32_t id) const;
	void forward_posts(Lane &lane);
	void reach_post(Lane &lane, uint32_t id);
	void post_event(Lane &lane, uint32_t post);
	void pass_post(Lane &lane, uint32_t id, uint32_t post, const PostEntry *entry);
	void next_leg(Lane &lane, uint32_t id);
	void post_limit(Lane &lane, uint32_t id);
	Status run_cordon_change();
	Status plan_errands();
	Status plan_usual(const std::vector<TripRequest> &requests, TripPlan *out);
	Anchor returns_from(uint32_t id) const;
	Status leg_route(uint32_t id, RouteWorkspace &ws, const TripPlan &plan, const TripRequest &request, bool moving_now, TripRoute &out) const;
	Status cordon_route(uint32_t id, RouteWorkspace &ws, const CordonTrip &trip, const TripRequest &whole, TripRoute &out) const;
	Status plan_visit_backs();
	void settle_affected(uint8_t before);
	std::vector<RouteWorkspace *> lane_workspaces();
	uint32_t destination_endpoint(uint32_t id) const;
	void wait_limit(Lane &lane, uint32_t id);
	bool take_reroute(Lane &lane, uint32_t id, uint32_t pos, Reroute &out);
	void insert_reroute(Reroute &r, const TransitPath &path);
	void release_ready();
	Whereabouts origin_of(uint32_t id) const;
	Whereabouts destination_of(uint32_t id) const;
	Whereabouts place_kind(uint32_t id) const;
	uint32_t trip_endpoint(uint32_t id, bool origin) const;  // начало или цель текущей поездки

	// Новые пути ждущих, чей предел ожидания в [begin, end), заранее (#44).
	void prepare_reroutes(uint32_t begin, uint32_t end);
	std::vector<const StopTree *> reroute_trees(const std::vector<uint64_t> &keys);
	Status generate_day(uint32_t day);
	void run_event(Lane &lane, const StopEvent &event);

	Status build_clusters();
	uint32_t boarding_pos(uint32_t id) const;  // позиция маршрута следующей посадки
	Status run_window(uint32_t end);
	uint32_t standing_group(uint32_t id) const;
	void report(Lane &lane, uint32_t id, uint32_t group, bool enter);
	void run_resident(Lane &lane, uint32_t id);
	void dispatch(Lane &lane, uint32_t id);
	void forward(Lane &lane, uint32_t cluster, const StopEvent &event);
	void check_queue(Lane &lane, uint32_t pos);
	void run_cluster(Lane &lane, uint32_t cluster);
	void run_stop_event(Lane &lane, const StopEvent &event);
	bool resolve_blocked();
	void prefetch(const std::vector<uint32_t> &ids, size_t i) const;
	void merge_lanes();
};

} // namespace mesim
