// Движение жителей (#43): поездки по расписаниям, модельные рейсы, очереди, отмена и возвращение.
// Правила совпадают с эталоном game/sim/mobility/mobility_reference.gd (tests/scenarios/README.md).

#include "mesim/mobility.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <functional>
#include <numeric>
#include <thread>
#include <tuple>
#include <utility>

#include "mesim/city_data.h"
#include "mesim/rng.h"
#include "minute_wheel.h"
#include "parallel.h"
#include "worker_pool.h"

namespace mesim {

namespace {

constexpr uint32_t kDay = kSecondsPerDay;
constexpr uint8_t kToStop = 0;  // пеший участок до очереди посадки
constexpr uint8_t kToDest = 1;  // последний участок до цели
constexpr uint8_t kToPost = 2;  // последний участок до поста кордона
constexpr uint32_t kPostEntityBase = kOtherEntityBase + (uint32_t(1) << 30);  // ID событий постов — после рейсов

void walk_leg(TripGeometry &g, const RoutePoint &a, const RoutePoint &b, uint32_t duration) {
	TripLeg leg;
	leg.kind = LegKind::walk;
	leg.first = uint32_t(g.points.size());
	leg.count = 2;
	leg.duration_s = duration;
	g.points.push_back(a);
	g.points.push_back(b);
	g.legs.push_back(leg);
	g.time_s += duration;
}

const char *const kWhereaboutsNames[] = { "home", "place", "outside", "visit", "walk", "car", "wait", "ride", "return",
	"hospital", "post" };

template <typename T>
ColumnView<T> col(const CityData &city, TableId table, const char *name) {
	return city.table(table).column<T>(name);
}

// Ближайшая граница периода строго после t (абсолютное время), как в эталоне.
uint64_t next_boundary(const RouteNetwork &net, uint64_t t) {
	const uint64_t day = t - t % kDay;
	const uint64_t s = t % kDay;
	for (uint32_t start : net.period_start) {
		if (start > s) {
			return day + start;
		}
	}
	return day + kDay + net.period_start[0];
}

uint64_t mix(uint64_t h, uint64_t v) {
	h ^= v + 0x9E3779B97F4A7C15ull + (h << 6) + (h >> 2);
	return h * 0xFF51AFD7ED558CCDull;
}

// Предел числа рейсов маршрута за сутки: в каждом куске суток одного периода [b, e) отправления
// идут не чаще интервала периода, начиная не раньше b, поэтому их не больше ⌊(e − b) / h⌋ + 1.
uint64_t runs_per_day_bound(const RouteNetwork &net, uint32_t route) {
	std::vector<uint32_t> cuts(net.period_start.begin(), net.period_start.end());
	cuts.insert(cuts.begin(), 0);
	cuts.push_back(kDay);
	uint64_t n = 0;
	for (size_t i = 0; i + 1 < cuts.size(); ++i) {
		if (cuts[i + 1] <= cuts[i]) {
			continue;
		}
		const uint32_t h = net.route_headway(route, route_period_at(net, cuts[i]));
		if (h > 0) {
			n += (cuts[i + 1] - cuts[i]) / h + 1;
		}
	}
	return n;
}

// Путь поездки не восстанавливается: метка path_ до выезда (поездка пропускается).
constexpr uint32_t kPathFailed = kRouteNone - 1;

// Запись с местом в порядке исполнения: ключ события, сутки рейса, номер внутри события.
template <typename T>
struct Ordered {
	uint64_t key = 0;
	uint32_t day = 0;
	uint32_t seq = 0;
	T value;
};

// Слить записи потоков за окно в общий список в порядке исполнения.
template <typename T, typename Lanes, typename Get>
void append_ordered(std::vector<T> &out, Lanes &lanes, Get get) {
	std::vector<Ordered<T>> all;
	for (auto &lane : lanes) {
		std::vector<Ordered<T>> &part = get(*lane);
		all.insert(all.end(), part.begin(), part.end());
		part.clear();
	}
	std::sort(all.begin(), all.end(), [](const Ordered<T> &a, const Ordered<T> &b) {
		return std::tie(a.key, a.day, a.seq) < std::tie(b.key, b.day, b.seq);
	});
	for (const Ordered<T> &x : all) {
		out.push_back(x.value);
	}
}

void add_stats(MobilityStats &a, const MobilityStats &b) {
	a.trips += b.trips;
	for (int i = 0; i < kTripModes; ++i) {
		a.by_mode[i] += b.by_mode[i];
	}
	a.arrivals += b.arrivals;
	a.boardings += b.boardings;
	a.left_behind += b.left_behind;
	a.cancelled += b.cancelled;
	a.cancelled_back += b.cancelled_back;
	a.skipped += b.skipped;
	for (int i = 0; i < 16; ++i) {
		a.cancelled_by_mode[i] += b.cancelled_by_mode[i];
	}
	a.returned += b.returned;
	a.rerouted += b.rerouted;
	a.rerouted_walk += b.rerouted_walk;
	a.reroute_trees += b.reroute_trees;
	a.reroute_ready += b.reroute_ready;
	a.reroute_s += b.reroute_s;
	a.intervals += b.intervals;
	a.runs += b.runs;
	a.run_events += b.run_events;
	a.resident_events += b.resident_events;
	a.path_rebuilds += b.path_rebuilds;
	a.max_queue = std::max(a.max_queue, b.max_queue);
	a.max_onboard = std::max(a.max_onboard, b.max_onboard);
	a.groups += b.groups;
	a.max_group = std::max(a.max_group, b.max_group);
	a.violations += b.violations;
	a.denied += b.denied;
	a.denied_work += b.denied_work;
	a.free_ways += b.free_ways;
	a.post_passed += b.post_passed;
	a.post_cancelled += b.post_cancelled;
	a.post_wait_s += b.post_wait_s;
	a.max_post_queue = std::max(a.max_post_queue, b.max_post_queue);
}

void add_violations(MobilityViolations &a, const MobilityViolations &b) {
	a.schedule += b.schedule;
	a.terminus += b.terminus;
	a.capacity += b.capacity;
	a.state += b.state;
	a.path += b.path;
}

void prefetch_line(const void *p) {
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(p);
#else
	(void)p;
#endif
}

} // namespace

// ---------- Потоки расчёта ----------

// Событие группы остановок. Порядок — (время, ID), у рейсов разных суток с одним номером — сутки.
struct MobilitySim::StopEvent {
	enum Type : uint8_t {
		resident,  // событие жителя (конец пешего участка и дальше)
		arrival,   // житель пришёл в очередь или к посту в своём прежнем событии
		begin,     // выезд или участок после поста, отложенный до готового пути
		limit,     // предел ожидания на позиции
		run,       // прибытие рейса (id — номер рейса, arg — слот)
		post,      // пост проверил жителя и берёт следующего (arg — номер)
		patience,  // житель у поста больше не ждёт
	};
	uint64_t key = 0;
	uint32_t arg = 0;  // limit — позиция маршрута, run — слот рейса
	uint32_t day = 0;
	Type type = resident;
	bool counted = false;  // событие уже учтено в счётчиках

	bool operator<(const StopEvent &o) const { return key != o.key ? key < o.key : day < o.day; }
	bool operator>(const StopEvent &o) const { return o < *this; }
};

// Входящие события группы на текущее окно: пишут все потоки, затем группу исполняет один.
struct MobilitySim::Cluster {
	std::atomic_flag busy = ATOMIC_FLAG_INIT;
	bool active = false;
	std::vector<StopEvent> inbox;
};

// Состояние одного потока расчёта: счётчики за окно и буферы.
struct alignas(128) MobilitySim::Lane {
	unsigned index = 0;
	uint32_t now = 0;                   // время исполняемого события
	uint32_t cluster = kRouteNone;      // группа остановок; kRouteNone — события жителей
	bool in_run = false;                // идёт событие рейса: выезд без пути прерывает его, а не ждёт отдельно
	int64_t counts[kWhereabouts] = {};
	MobilityStats stats;
	LostWork lost;
	MobilityViolations violations;
	PathCacheDelta cache;
	uint64_t last_key = 0;
	bool any_event = false;
	std::vector<uint32_t> active;       // группы, получившие первое событие от этого потока
	std::vector<uint32_t> free_runs;
	// Нужны записи, которых нет в кеше: посчитаны здесь, вставляются между фазами из одного потока.
	struct FoundPath {
		uint32_t id = 0;
		bool ok = false;
		PathKey key;
		TransitPath path;
	};
	struct FoundReroute {
		Reroute reroute;
		TransitPath path;
	};
	std::vector<FoundPath> paths;
	std::vector<FoundReroute> reroutes;
	std::vector<StopEvent> blocked;     // события, ждущие этих записей
	std::vector<uint32_t> stalled;      // группы, остановленные на них
	std::vector<StopEvent> events;      // события группы: по порядку и добавленные по ходу (куча)
	std::vector<StopEvent> late;
	std::vector<Rider> leaving;
	std::vector<PresenceEvent> presence;
	std::unique_ptr<RouteWorkspace> ws;
	// Порядок записей журнала и интервалов (только малые сцены).
	uint64_t order_key = 0;
	uint32_t order_day = 0;
	uint32_t order_seq = 0;
	std::vector<Ordered<LogRecord>> log;
	std::vector<Ordered<PresenceInterval>> intervals;

	// part — часть события: 0 — само событие, дальше его продолжения (выезд после готового пути,
	// приход в очередь), уже учтённые; их записи — после записей предыдущих частей.
	void start_event(uint64_t key, uint32_t day, bool counted, uint32_t part = 0) {
		now = key_time(key);
		order_seq = part << 16;
		order_key = key;
		order_day = day;
		if (!counted) {
			last_key = std::max(last_key, key);
			any_event = true;
		}
	}
	RouteWorkspace &workspace(const RouteNetwork &net) {
		if (!ws) {
			ws.reset(new RouteWorkspace(net));
		}
		return *ws;
	}
};

void MobilitySim::StopQueue::drop(size_t n) {
	head += uint32_t(n);
	if (head == items.size()) {
		items.clear();
		if (items.capacity() > kRecycleCapacity) {
			std::vector<Waiting>().swap(items);  // память пика очереди не держится до следующего
		}
		head = 0;
	} else if (head >= 64 && head * size_t(2) >= items.size()) {
		items.erase(items.begin(), items.begin() + std::ptrdiff_t(head));
		head = 0;
	}
}

MobilitySim::MobilitySim() = default;

const char *whereabouts_name(Whereabouts w) {
	const size_t i = static_cast<size_t>(w);
	return i < static_cast<size_t>(kWhereabouts) ? kWhereaboutsNames[i] : "?";
}

Status check_fleet_params(const FleetParams &fleet, uint32_t mode_count) {
	if (fleet.capacity.size() != mode_count || fleet.wagons.size() != mode_count) {
		return Status::error(StatusCode::invalid_argument, "движение: вместимость и вагоны нужны для каждого вида транспорта");
	}
	for (uint32_t m = 0; m < mode_count; ++m) {
		if (fleet.wagons[m] == 0 || fleet.wagons[m] > 16) {
			return Status::error(StatusCode::invalid_argument, "движение: вагонов от 1 до 16");
		}
	}
	if (fleet.max_wait_s == 0 || fleet.max_wait_s > kDay) {
		return Status::error(StatusCode::invalid_argument, "движение: предел ожидания от 1 с до суток");
	}
	if (fleet.demand_load_bp > 10000) {
		return Status::error(StatusCode::invalid_argument, "движение: доля вместимости интервала по спросу до 10 000 б.п.");
	}
	if (fleet.demand_load_bp > 0 || !fleet.min_headway_s.empty()) {
		if (fleet.min_headway_s.size() != mode_count) {
			return Status::error(StatusCode::invalid_argument, "движение: наименьший интервал нужен для каждого вида транспорта");
		}
		for (uint32_t h : fleet.min_headway_s) {
			if (h == 0 || h > kDay) {
				return Status::error(StatusCode::invalid_argument, "движение: наименьший интервал от 1 с до суток");
			}
		}
	}
	return Status::success();
}

Status fleet_params_from_city(const CityData &city, FleetParams &fleet, CrowdingParams &crowding) {
	fleet = FleetParams();
	crowding = CrowdingParams();
	if (!city.loaded()) {
		return Status::error(StatusCode::invalid_state, "движение: пакет не загружен");
	}
	const auto cap = col<uint32_t>(city, TableId::transit_modes, "capacity");
	const auto wagons = col<uint16_t>(city, TableId::transit_modes, "wagons");
	const auto min_headway = col<uint32_t>(city, TableId::transit_modes, "min_headway_s");
	const auto wait = col<uint32_t>(city, TableId::mobility, "max_wait_s");
	const auto penalty = col<uint16_t>(city, TableId::mobility, "crowding_penalty");
	const auto iterations = col<uint16_t>(city, TableId::mobility, "crowding_iterations");
	const auto demand = col<uint16_t>(city, TableId::mobility, "demand_load_bp");
	if (cap.size == 0 || cap.size != wagons.size || cap.size != min_headway.size || wait.size != 1 || penalty.size != 1 ||
			iterations.size != 1 || demand.size != 1) {
		return Status::error(StatusCode::invalid_argument, "движение: нет таблиц transit_modes или mobility");
	}
	for (size_t m = 0; m < cap.size; ++m) {
		fleet.capacity.push_back(cap[m]);
		fleet.wagons.push_back(uint8_t(std::min<uint16_t>(wagons[m], 255)));
		fleet.min_headway_s.push_back(min_headway[m]);
	}
	fleet.max_wait_s = wait[0];
	fleet.demand_load_bp = demand[0];
	crowding.penalty = double(penalty[0]) / 10000.0;
	crowding.iterations = iterations[0];
	return check_fleet_params(fleet, uint32_t(cap.size));
}

bool has_regular_trips(const MobilityPopulation &pop, uint32_t id) {
	const uint32_t k = pop.plan_index[id];
	return pop.place[id] != kRouteNone && k != kRouteNone && size_t(k) + 1 < pop.plan_count &&
			pop.plans[k].mode != TripMode::none && pop.plans[k + 1].mode != TripMode::none;
}

uint32_t planned_time(const MobilityPopulation &pop, uint32_t plan) {
	return pop.cordons == nullptr ? pop.plans[plan].time_s : pop.cordons->time(plan);
}

bool FixedSchedule::next_trip(uint32_t id, bool at_home, uint32_t t, ScheduledTrip &out) const {
	if (!has_regular_trips(*pop_, id)) {
		return false;
	}
	const int64_t offset = at_home ? int64_t(arrive_by_[id]) - int64_t(planned_time(*pop_, pop_->plan_index[id]))
								   : int64_t(leave_at_[id]) + (leave_at_[id] < arrive_by_[id] ? int64_t(kDay) : 0);
	const int64_t lo = t;
	int64_t d = 0;
	if (lo > offset) {
		d = (lo - offset + kDay - 1) / kDay;
	}
	const int64_t time = d * kDay + offset;
	if (time < 0 || time >= int64_t(horizon_)) {
		return false;
	}
	out.time = uint32_t(time);
	out.kind = at_home ? TripKind::outbound : TripKind::back;
	out.target = kRouteNone;
	return true;
}

bool FixedSchedule::last_shift(uint32_t id, uint32_t t, Shift &out) const {
	if (worker_ == nullptr || worker_[id] == 0 || !has_regular_trips(*pop_, id)) {
		return false;
	}
	const int64_t offset = int64_t(arrive_by_[id]) - int64_t(planned_time(*pop_, pop_->plan_index[id]));
	int64_t time = int64_t(t / kDay + 1) * kDay + offset;
	while (time > int64_t(t)) {
		time -= kDay;
	}
	if (time < 0) {
		return false;
	}
	out.out = uint32_t(time);
	out.length_s = leave_at_[id] + (leave_at_[id] < arrive_by_[id] ? kDay : 0) - arrive_by_[id];
	return true;
}

// ---------- Подготовка ----------

Status MobilitySim::init(const TripPlanner &planner, PathCache &cache, const FleetParams &fleet, uint64_t seed,
		const MobilityPopulation &pop, const Schedule &schedule, const MobilityOptions &options) {
	reset();
	const RouteNetwork &net = planner.network();
	Status st = check_fleet_params(fleet, net.mode_count);
	if (!st.ok()) {
		return st;
	}
	if (pop.persons >= kOtherEntityBase || (pop.persons > 0 && (pop.home == nullptr || pop.place == nullptr ||
														 pop.car == nullptr || pop.plan_index == nullptr))) {
		return Status::error(StatusCode::invalid_argument, "движение: неполные массивы жителей");
	}
	for (size_t id = 0; id < pop.persons; ++id) {
		const uint32_t k = pop.plan_index[id];
		if (pop.home[id] >= net.endpoint_count() || (pop.place[id] != kRouteNone && pop.place[id] >= net.endpoint_count()) ||
				(k != kRouteNone && (pop.plans == nullptr || size_t(k) + 2 > pop.plan_count))) {
			return Status::error(StatusCode::invalid_argument, "движение: ссылка жителя вне сети или планов");
		}
	}
	net_ = &net;
	planner_ = &planner;
	cache_ = &cache;
	schedule_ = &schedule;
	fleet_ = fleet;
	pop_ = pop;
	options_ = options;
	transit_key_ = rng_stream_key(seed, RngStream::transit);
	pool_.reset(new WorkerPool(std::min(worker_threads(options.threads), 64u)));
	for (unsigned w = 0; w < pool_->size(); ++w) {
		lanes_.emplace_back(new Lane());
		lanes_.back()->index = w;
	}
	for (std::unique_ptr<MinuteWheel> *wheel : { &residents_due_, &runs_due_, &checks_due_ }) {
		wheel->reset(new MinuteWheel());
		(*wheel)->init(pool_->size());
	}
	uint64_t numbers = 0, wagons = 0;
	uint64_t longest = 0;  // рейс от первой остановки до последней, с
	for (uint32_t r = 0; r < net.route_count(); ++r) {
		const uint64_t n = runs_per_day_bound(net, r);
		numbers += n;
		wagons += n * fleet.wagons[net.route_mode[r]];
		uint64_t ride = 0;
		for (uint32_t k = net.route_first[r]; k < net.route_first[r + 1]; ++k) {
			ride += net.pos_ride_s[k];
		}
		longest = std::max(longest, ride);
	}
	// Рейс суток d кончается раньше (d + 1) суток + longest — до начала суток, которые займут его блок.
	const uint64_t ride_blocks = 1 + std::max<uint64_t>(1, (longest + kDay - 1) / kDay);
	if (pop.cordons != nullptr && !pop.cordons->ready()) {
		return Status::error(StatusCode::invalid_argument, "движение: кордоны не подготовлены");
	}
	if (numbers >= kPostEntityBase - kOtherEntityBase) {
		return Status::error(StatusCode::limit_exceeded, "движение: рейсов в сутках больше пространства ID событий");
	}
	numbers_ = uint32_t(numbers);
	const PresenceGroups &groups = options.presence;
	if (groups.household != nullptr) {
		if (groups.household_first == nullptr || groups.collective == nullptr || groups.collective_first == nullptr ||
				(groups.collectives > 0 && groups.collective_members == nullptr)) {
			return Status::error(StatusCode::invalid_argument, "движение: неполные группы присутствия");
		}
		if (uint64_t(groups.households) + groups.collectives + net.buildings + ride_blocks * wagons >= kOtherEntityBase) {
			return Status::error(StatusCode::limit_exceeded, "движение: слишком много групп присутствия");
		}
		layout_ = PresenceLayout{ groups.households, groups.collectives, net.buildings, uint32_t(wagons), uint32_t(ride_blocks) };
		blocks_.assign(layout_.ride_blocks, RideBlock());
	}
	st = build_clusters();
	if (!st.ok()) {
		return st;
	}
	const size_t n = pop.persons;
	if (!loc_.allocate(n) || !kind_.allocate(n) || !leg_.allocate(n) || !ride_ix_.allocate(n) ||
			!moved_.allocate(n) || !ref_.allocate(n) ||
			!next_.allocate(n) || !path_.allocate(n) || (pop.cordons != nullptr && !regime_.allocate(n))) {
		return Status::error(StatusCode::limit_exceeded, "движение: нет памяти под состояние жителей");
	}
	std::fill_n(loc_.data(), n, uint8_t(Whereabouts::home));
	std::fill_n(kind_.data(), n, uint8_t(0));
	std::fill_n(leg_.data(), n, uint8_t(0));
	std::fill_n(ride_ix_.data(), n, uint8_t(0));
	std::fill_n(moved_.data(), n, 0u);
	std::fill_n(ref_.data(), n, kRouteNone);
	std::fill_n(next_.data(), n, kNoEvent);
	std::fill_n(path_.data(), n, kRouteNone);
	if (pop.cordons != nullptr) {
		std::fill_n(regime_.data(), n, uint8_t(0));
	}
	counts_[size_t(Whereabouts::home)] = n;
	waiting_.assign(net.pos_count(), StopQueue());
	gen_.assign(net.route_count(), RouteGen());
	std::vector<uint32_t> ids = options.journal_ids;
	std::sort(ids.begin(), ids.end());
	ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
	for (uint32_t id : ids) {
		if (id < n && options.journal_capacity > 0 && journals_.size() < options.journal_limit) {
			Journal j;
			j.id = id;
			j.pinned = true;
			journals_.push_back(std::move(j));
		}
	}
	initializing_ = true;
	pool_->run(n, 4096, [&](size_t a, size_t b, unsigned w) {
		for (size_t i = a; i < b; ++i) {
			const uint32_t id = uint32_t(options.reverse_init ? n - 1 - i : i);
			settle(*lanes_[w], id, 0);
			dispatch(*lanes_[w], id);
		}
	});
	if (options.horizon > 0) {
		st = generate_day(0);
		if (!st.ok()) {
			return st;
		}
		days_generated_ = 1;
	}
	initializing_ = false;
	merge_lanes();
	return Status::success();
}

// Группы остановок (docs/sim-core.md#движение-в-нескольких-потоках): остановки, между которыми житель
// или рейс может попасть быстрее минуты, — в одной группе. Тогда события разных групп внутри минуты не
// зависят друг от друга: перегон, пересадка или пешком через любую точку между группами — не меньше минуты.
Status MobilitySim::build_clusters() {
	const RouteNetwork &net = *net_;
	std::vector<uint32_t> parent(net.stop_count());
	std::iota(parent.begin(), parent.end(), 0u);
	auto find = [&](uint32_t x) {
		while (parent[x] != x) {
			parent[x] = parent[parent[x]];
			x = parent[x];
		}
		return x;
	};
	auto unite = [&](uint32_t a, uint32_t b) {
		a = find(a);
		b = find(b);
		parent[std::max(a, b)] = std::min(a, b);
	};
	for (uint32_t r = 0; r < net.route_count(); ++r) {
		for (uint32_t k = net.route_first[r]; k + 1 < net.route_first[r + 1]; ++k) {
			if (net.pos_ride_s[k] < kSecondsPerMinute) {
				unite(net.pos_stop[k], net.pos_stop[k + 1]);
			}
		}
	}
	// Пешком между остановками, в том числе через дом: каждый участок округлён до секунды, поэтому
	// запас — две секунды.
	const double radius = double(kSecondsPerMinute + 2) * net.params.walk_speed_mps / net.params.walk_detour;
	std::vector<std::pair<uint32_t, double>> near;
	for (uint32_t s = 0; s < net.stop_count(); ++s) {
		for (uint32_t i = net.transfer_first[s]; i < net.transfer_first[s + 1]; ++i) {
			if (net.transfer_s[i] < kSecondsPerMinute) {
				unite(s, net.transfer_to[i]);
			}
		}
		near.clear();
		net.board_grid.within(net.stop_pos[s], radius, near);
		for (const auto &[other, d] : near) {
			unite(s, other);
		}
	}
	// Все посты кордонов — в одной группе вместе с остановками рядом с ними.
	uint32_t near_posts = kRouteNone;
	if (pop_.cordons != nullptr) {
		for (const CordonPost &post : pop_.cordons->posts()) {
			for (const PointGrid *grid : { &net.board_grid, &net.alight_grid }) {
				grid->within(post.site.pos, radius + 2.0, near);
				for (const auto &[stop, d] : near) {
					if (near_posts == kRouteNone) {
						near_posts = stop;
					}
					unite(stop, near_posts);
				}
			}
		}
	}
	std::vector<uint32_t> number(net.stop_count(), kRouteNone);
	cluster_count_ = 0;
	pos_cluster_.resize(net.pos_count());
	for (uint32_t k = 0; k < net.pos_count(); ++k) {
		uint32_t &c = number[find(net.pos_stop[k])];
		if (c == kRouteNone) {
			c = cluster_count_++;
		}
		pos_cluster_[k] = c;
	}
	post_cluster_ = kRouteNone;
	if (pop_.cordons != nullptr && !pop_.cordons->posts().empty()) {
		post_cluster_ = near_posts == kRouteNone ? kRouteNone : number[find(near_posts)];
		if (post_cluster_ == kRouteNone) {
			post_cluster_ = cluster_count_++;
		}
	}
	clusters_.reset(new (std::nothrow) Cluster[std::max(1u, cluster_count_)]);
	return clusters_ ? Status::success() : Status::error(StatusCode::limit_exceeded, "движение: нет памяти под группы остановок");
}

MobilitySim::~MobilitySim() {
	release_all_paths();
}

void MobilitySim::release_all_paths() {
	release_ready();
	if (cache_ == nullptr || path_.data() == nullptr) {
		return;
	}
	for (size_t id = 0; id < path_.size(); ++id) {
		if (path_[id] != kRouteNone && path_[id] != kPathFailed) {
			cache_->unpin(path_[id]);
		}
		path_[id] = kRouteNone;
	}
}

// Прежнее состояние целиком: закрепления путей снимаются, затем все поля — как у нового объекта.
void MobilitySim::reset() {
	release_all_paths();
	net_ = nullptr;
	planner_ = nullptr;
	cache_ = nullptr;
	schedule_ = nullptr;
	fleet_ = FleetParams();
	pop_ = MobilityPopulation();
	options_ = MobilityOptions();
	transit_key_ = 0;
	ready_.clear();
	trees_.clear();
	tree_window_ = 0;
	pool_.reset();
	lanes_.clear();
	pos_cluster_.clear();
	clusters_.reset();
	cluster_count_ = 0;
	residents_due_.reset();
	runs_due_.reset();
	checks_due_.reset();
	for (std::vector<uint32_t> &due : due_) {
		due.clear();
	}
	window_end_ = 0;
	last_key_ = 0;
	any_event_ = false;
	now_ = 0;
	initializing_ = false;
	loc_.reset();
	kind_.reset();
	leg_.reset();
	ride_ix_.reset();
	moved_.reset();
	ref_.reset();
	next_.reset();
	path_.reset();
	regime_.reset();
	zones_.clear();
	zones_changed_ = false;
	cordon_changed_at_ = kNoEvent;
	posts_.clear();
	post_cluster_ = kRouteNone;
	visit_backs_.clear();
	errands_.clear();
	in_hospital_.clear();
	replaced_.clear();
	moves_.clear();
	std::fill_n(counts_, kWhereabouts, uint64_t(0));
	gen_.clear();
	days_generated_ = 0;
	numbers_ = 0;
	runs_.clear();
	free_runs_.clear();
	waiting_.clear();
	layout_ = PresenceLayout();
	observer_ = nullptr;
	gate_ = nullptr;
	blocks_.clear();
	log_.clear();
	journals_.clear();
	journal_refused_ = 0;
	intervals_.clear();
	run_list_.clear();
	stats_ = MobilityStats();
	violations_ = MobilityViolations();
}

// ---------- Продвижение ----------

Status MobilitySim::advance_to(uint32_t t) {
	if (t < now_) {
		return Status::error(StatusCode::invalid_state, "движение: время продвижения раньше текущего");
	}
	// Окна новых путей выровнены по reroute_window_s; границы суток тоже режут окно.
	const uint32_t window = std::max<uint32_t>(1, options_.reroute_window_s);
	while (now_ < t) {
		uint32_t end = uint32_t(std::min<uint64_t>(t, (uint64_t(now_) / window + 1) * window));
		const uint64_t day_start = uint64_t(days_generated_) * kDay;
		if (day_start < options_.horizon && day_start < end) {
			end = uint32_t(std::max<uint64_t>(day_start, now_));
		}
		if (end > now_) {
			prepare_reroutes(now_, end);
			while (now_ < end) {
				const Status st = run_window(uint32_t(std::min<uint64_t>(end, (uint64_t(now_) / kSecondsPerMinute + 1) * kSecondsPerMinute)));
				if (!st.ok()) {
					return st;
				}
			}
		}
		if (uint64_t(days_generated_) * kDay == now_ && now_ < t && uint64_t(now_) < options_.horizon) {
			const Status st = generate_day(days_generated_);
			if (!st.ok()) {
				return st;
			}
			++days_generated_;
		}
	}
	release_ready();
	merge_lanes();
	return Status::success();
}

Status MobilitySim::run_interval(int64_t begin, int64_t end) {
	if (begin != int64_t(now_)) {
		return Status::error(StatusCode::invalid_state, "движение: интервал начинается не с текущего времени");
	}
	return advance_to(uint32_t(end));
}

// Окно [now_, end) внутри одной минуты. Фаза 1 — жители вне очередей и рейсов: каждый зависит только
// от себя, порядок между ними не важен; приходящие в очередь передаются группе остановок вместе с
// рейсами и пределами ожидания. Фаза 2 — группы: каждая исполняет свои события в порядке (время, ID).
Status MobilitySim::run_window(uint32_t end) {
	const uint32_t begin = now_;
	const uint32_t minute = now_ / kSecondsPerMinute;
	const uint32_t day = minute / kMinutesPerDay;
	window_end_ = end;
	if (day != residents_due_->day()) {
		MinuteWheel *wheels[3] = { residents_due_.get(), runs_due_.get(), checks_due_.get() };
		for (MinuteWheel *wheel : wheels) {
			wheel->set_day(day);
		}
		pool_->run(lanes_.size(), 1, [&](size_t a, size_t b, unsigned) {
			for (size_t lane = a; lane < b; ++lane) {
				for (MinuteWheel *wheel : wheels) {
					wheel->refill(unsigned(lane));
				}
			}
		});
	}
	run_hospital_moves();
	const Status changed = run_cordon_change();
	if (!changed.ok()) {
		return changed;
	}
	forward_posts(*lanes_[0]);
	residents_due_->take(minute, due_[0]);
	drop_replaced(minute, due_[0]);
	runs_due_->take(minute, due_[1]);
	checks_due_->take(minute, due_[2]);
	const size_t residents = due_[0].size(), runs = due_[1].size();
	pool_->run(residents + runs + due_[2].size(), std::max<size_t>(1, options_.resident_chunk), [&](size_t a, size_t b, unsigned w) {
		Lane &lane = *lanes_[w];
		for (size_t i = a; i < b; ++i) {
			if (i < residents) {
				prefetch(due_[0], i);
				run_resident(lane, due_[0][i]);
			} else if (i < residents + runs) {
				const uint32_t slot = due_[1][i - residents];
				const Run &run = runs_[slot];
				if (run.next_time >= window_end_) {
					runs_due_->push(lane.index, run.next_time, slot);
					continue;
				}
				StopEvent e;
				e.key = event_key(run.next_time, kOtherEntityBase + run.number);
				e.arg = slot;
				e.day = run.day;
				e.type = StopEvent::run;
				forward(lane, pos_cluster_[net_->route_first[run.route] + run.pos], e);
			} else {
				check_queue(lane, due_[2][i - residents - runs]);
			}
		}
	});
	// Жители, которым не хватило пути в кеше: пути вставляются, выезды продолжаются.
	std::vector<StopEvent> blocked;
	while (resolve_blocked()) {
		blocked.clear();
		for (auto &lane : lanes_) {
			blocked.insert(blocked.end(), lane->blocked.begin(), lane->blocked.end());
			lane->blocked.clear();
		}
		pool_->run(blocked.size(), std::max<size_t>(1, options_.resident_chunk), [&](size_t a, size_t b, unsigned w) {
			Lane &lane = *lanes_[w];
			for (size_t i = a; i < b; ++i) {
				const uint32_t id = key_id(blocked[i].key);
				next_[id] = kNoEvent;
				lane.start_event(blocked[i].key, 0, true, 1);
				resume(lane, id);
				if (next_[id] != kNoEvent && !(event_cluster(id) != kRouteNone && next_[id] == lane.now)) {
					run_resident(lane, id);
				}
			}
		});
	}
	std::vector<uint32_t> active;
	do {
		active.clear();
		for (auto &lane : lanes_) {
			active.insert(active.end(), lane->active.begin(), lane->active.end());
			active.insert(active.end(), lane->stalled.begin(), lane->stalled.end());
			lane->active.clear();
			lane->stalled.clear();
		}
		pool_->run(active.size(), std::max<size_t>(1, options_.cluster_chunk), [&](size_t a, size_t b, unsigned w) {
			for (size_t i = a; i < b; ++i) {
				run_cluster(*lanes_[w], active[i]);
			}
		});
	} while (resolve_blocked());
	if (options_.log_all) {
		append_ordered(log_, lanes_, [](Lane &lane) -> auto & { return lane.log; });
	}
	if (options_.keep_intervals) {
		append_ordered(intervals_, lanes_, [](Lane &lane) -> auto & { return lane.intervals; });
	}
	now_ = end;
	if (observer_ == nullptr) {
		return Status::success();
	}
	std::vector<const std::vector<PresenceEvent> *> events;
	for (auto &lane : lanes_) {
		events.push_back(&lane->presence);
	}
	const Status st = observer_->on_window(begin, end, events);
	for (auto &lane : lanes_) {
		lane->presence.clear();
	}
	return st;
}

// События жителя в этом окне — до очереди на остановке или первого события после окна.
void MobilitySim::run_resident(Lane &lane, uint32_t id) {
	while (next_[id] != kNoEvent) {
		const uint32_t t = next_[id];
		if (t >= window_end_) {
			residents_due_->push(lane.index, t, id);
			return;
		}
		const uint32_t cluster = event_cluster(id);
		if (cluster != kRouteNone) {
			StopEvent e;
			e.key = event_key(t, id);
			forward(lane, cluster, e);
			return;
		}
		next_[id] = kNoEvent;
		lane.start_event(event_key(t, id), 0, false);
		++lane.stats.resident_events;
		resident_event(lane, id);
		if (next_[id] == t) {
			return;  // передан группе остановок или ждёт пути
		}
	}
}

// Куда поставить следующее событие жителя после события группы или при регистрации. Ждущих ведёт очередь или пост.
void MobilitySim::dispatch(Lane &lane, uint32_t id) {
	const uint32_t t = next_[id];
	if (t == kNoEvent || loc_[id] == uint8_t(Whereabouts::wait) || loc_[id] == uint8_t(Whereabouts::post)) {
		return;
	}
	if (t >= window_end_) {
		residents_due_->push(lane.index, t, id);
		return;
	}
	StopEvent e;
	e.key = event_key(t, id);
	lane.late.push_back(e);
	std::push_heap(lane.late.begin(), lane.late.end(), std::greater<StopEvent>());
}

void MobilitySim::forward(Lane &lane, uint32_t cluster, const StopEvent &event) {
	Cluster &c = clusters_[cluster];
	while (c.busy.test_and_set(std::memory_order_acquire)) {
		cpu_relax();
	}
	const bool first = !c.active;
	c.active = true;
	c.inbox.push_back(event);
	c.busy.clear(std::memory_order_release);
	if (first) {
		lane.active.push_back(cluster);
	}
}

// Пределы ожидания очереди в этом окне; позиция ставится на предел первого, кто останется.
// Очередь здесь только читается; севшие до предела отбрасываются при исполнении.
void MobilitySim::check_queue(Lane &lane, uint32_t pos) {
	StopQueue &q = waiting_[pos];
	size_t i = q.head;
	for (; i < q.items.size() && q.items[i].limit < window_end_; ++i) {
		StopEvent e;
		e.key = event_key(q.items[i].limit, q.items[i].id);
		e.arg = pos;
		e.type = StopEvent::limit;
		forward(lane, pos_cluster_[pos], e);
	}
	q.checked = i < q.items.size();
	if (q.checked) {
		checks_due_->push(lane.index, q.items[i].limit, pos);
	}
}

void MobilitySim::run_cluster(Lane &lane, uint32_t cluster) {
	Cluster &c = clusters_[cluster];
	std::vector<StopEvent> &events = lane.events;
	std::vector<StopEvent> &late = lane.late;
	events.clear();
	events.swap(c.inbox);
	late.clear();
	std::sort(events.begin(), events.end());
	lane.cluster = cluster;
	const size_t blocked = lane.blocked.size();
	size_t pos = 0;
	while (pos < events.size() || !late.empty()) {
		StopEvent e;
		if (!late.empty() && (pos == events.size() || late.front() < events[pos])) {
			std::pop_heap(late.begin(), late.end(), std::greater<StopEvent>());
			e = late.back();
			late.pop_back();
		} else {
			e = events[pos++];
		}
		run_stop_event(lane, e);
		if (lane.blocked.size() != blocked) {
			break;
		}
	}
	lane.cluster = kRouteNone;
	if (lane.blocked.size() != blocked) {
		// Нужна запись, которой нет в кеше: остаток группы — после вставки, в том же порядке.
		c.inbox.assign(lane.blocked.begin() + std::ptrdiff_t(blocked), lane.blocked.end());
		c.inbox.insert(c.inbox.end(), events.begin() + std::ptrdiff_t(pos), events.end());
		c.inbox.insert(c.inbox.end(), late.begin(), late.end());
		lane.blocked.resize(blocked);
		lane.stalled.push_back(cluster);
	} else {
		c.active = false;
		if (events.capacity() <= kRecycleCapacity / 2) {
			events.clear();
			c.inbox.swap(events);  // буфер группы остаётся ей
		}
	}
}

void MobilitySim::run_stop_event(Lane &lane, const StopEvent &e) {
	const uint32_t id = key_id(e.key);
	if (e.type == StopEvent::run) {
		lane.start_event(e.key, e.day, e.counted);
		lane.in_run = true;
		run_event(lane, e);
		lane.in_run = false;
		return;
	}
	if (e.type == StopEvent::post) {
		lane.start_event(e.key, 0, false);
		post_event(lane, e.arg);
		return;
	}
	const uint32_t t = key_time(e.key);
	if (e.type == StopEvent::patience && (loc_[id] != uint8_t(Whereabouts::post) || next_[id] != t)) {
		return;  // прошёл или проверяется
	}
	if (e.type == StopEvent::limit && (loc_[id] != uint8_t(Whereabouts::wait) || ref_[id] != e.arg || next_[id] != t)) {
		return;  // сел раньше предела
	}
	next_[id] = kNoEvent;
	const bool counted = e.counted || e.type == StopEvent::arrival || e.type == StopEvent::begin;
	lane.start_event(e.key, 0, counted, e.type == StopEvent::arrival ? 2 : counted ? 1 : 0);
	if (!counted) {
		++lane.stats.resident_events;
	}
	switch (e.type) {
		case StopEvent::arrival:
			leg_done(lane, id);
			break;
		case StopEvent::begin:
			resume(lane, id);
			break;
		default:
			resident_event(lane, id);
			break;
	}
	if (next_[id] != t) {
		dispatch(lane, id);
	}
}

// Вставить в кеш записи, посчитанные потоками по ходу фазы. false — никто не ждёт.
bool MobilitySim::resolve_blocked() {
	std::vector<Lane::FoundPath *> paths;
	std::vector<Lane::FoundReroute *> reroutes;
	bool any = false;
	for (auto &lane : lanes_) {
		any = any || !lane->blocked.empty() || !lane->stalled.empty();
		for (Lane::FoundPath &p : lane->paths) {
			paths.push_back(&p);
		}
		for (Lane::FoundReroute &r : lane->reroutes) {
			reroutes.push_back(&r);
		}
	}
	if (!any) {
		return false;
	}
	std::sort(paths.begin(), paths.end(), [](const auto *a, const auto *b) { return a->id < b->id; });
	std::sort(reroutes.begin(), reroutes.end(), [](const auto *a, const auto *b) { return a->reroute.id < b->reroute.id; });
	for (Lane::FoundPath *p : paths) {
		path_[p->id] = kPathFailed;
		if (p->ok && !p->path.rides.empty()) {
			path_[p->id] = cache_->insert(p->key, p->path);
			cache_->pin(path_[p->id]);
			++stats_.path_rebuilds;
		}
	}
	for (Lane::FoundReroute *f : reroutes) {
		Reroute r = f->reroute;
		insert_reroute(r, f->path);
		ready_.push_back(r);
	}
	if (!reroutes.empty()) {
		std::sort(ready_.begin(), ready_.end(), [](const Reroute &a, const Reroute &b) {
			return a.id != b.id ? a.id < b.id : a.time < b.time;
		});
	}
	for (auto &lane : lanes_) {
		lane->paths.clear();
		lane->reroutes.clear();
	}
	return true;
}

void MobilitySim::merge_lanes() {
	for (auto &lane : lanes_) {
		for (int w = 0; w < kWhereabouts; ++w) {
			counts_[w] = uint64_t(int64_t(counts_[w]) + lane->counts[w]);
			lane->counts[w] = 0;
		}
		add_stats(stats_, lane->stats);
		add_violations(violations_, lane->violations);
		lane->stats = MobilityStats();
		lane->violations = MobilityViolations();
		cache_->merge(lane->cache);
		last_key_ = std::max(last_key_, lane->last_key);
		any_event_ = any_event_ || lane->any_event;
		free_runs_.insert(free_runs_.end(), lane->free_runs.begin(), lane->free_runs.end());
		lane->free_runs.clear();
	}
}

// Состояние жителя разбросано по массивам: строки памяти следующих жителей запрашиваются заранее.
void MobilitySim::prefetch(const std::vector<uint32_t> &ids, size_t i) const {
	constexpr size_t kFar = 16, kNear = 8;
	if (i + kFar < ids.size()) {
		const uint32_t id = ids[i + kFar];
		prefetch_line(&next_[id]);
		prefetch_line(&loc_[id]);
		prefetch_line(&kind_[id]);
		prefetch_line(&leg_[id]);
		prefetch_line(&path_[id]);
		prefetch_line(pop_.home + id);
		prefetch_line(pop_.place + id);
		prefetch_line(pop_.plan_index + id);
	}
	if (i + kNear < ids.size()) {
		const uint32_t id = ids[i + kNear];
		prefetch_line(&moved_[id]);
		prefetch_line(&ref_[id]);
		if (pop_.plan_index[id] != kRouteNone) {
			prefetch_line(pop_.plans + pop_.plan_index[id]);
		}
		prefetch_line(&net_->endpoint_pos[pop_.home[id]]);
	}
}

// ---------- Жители ----------

void MobilitySim::set_loc(Lane &lane, uint32_t id, Whereabouts w) {
	--lane.counts[loc_[id]];
	loc_[id] = uint8_t(w);
	++lane.counts[size_t(w)];
}

void MobilitySim::record(Lane &lane, uint32_t id, LogEvent e, uint32_t a, uint32_t b, uint32_t c) {
	const LogRecord rec{ lane.now, id, e, a, b, c };
	if (options_.log_all) {
		lane.log.push_back({ lane.order_key, lane.order_day, lane.order_seq++, rec });
	}
	if (!journals_.empty()) {
		auto it = std::lower_bound(journals_.begin(), journals_.end(), id,
				[](const Journal &j, uint32_t v) { return j.id < v; });
		if (it != journals_.end() && it->id == id) {
			if (it->ring.size() < options_.journal_capacity) {
				it->ring.push_back(rec);
			} else {
				it->ring[it->head] = rec;
				it->head = (it->head + 1) % options_.journal_capacity;
			}
		}
	}
}

void MobilitySim::apply_command(const Command &command) {
	const uint32_t id = command.target;
	if ((command.kind != kCommandJournalOn && command.kind != kCommandJournalOff) || id >= pop_.persons) {
		return;
	}
	auto it = std::lower_bound(journals_.begin(), journals_.end(), id,
			[](const Journal &j, uint32_t v) { return j.id < v; });
	const bool found = it != journals_.end() && it->id == id;
	if (command.kind == kCommandJournalOff) {
		if (found && !it->pinned) {
			journals_.erase(it);
		}
		return;
	}
	if (found) {
		return;
	}
	if (options_.journal_capacity == 0 || journals_.size() >= options_.journal_limit) {
		++journal_refused_;
		return;
	}
	Journal j;
	j.id = id;
	j.since = uint32_t(command.time);
	journals_.insert(it, std::move(j));
}

uint32_t MobilitySim::journal_since(uint32_t id) const {
	auto it = std::lower_bound(journals_.begin(), journals_.end(), id,
			[](const Journal &j, uint32_t v) { return j.id < v; });
	return it != journals_.end() && it->id == id ? it->since : kNoEvent;
}

std::vector<LogRecord> MobilitySim::journal(uint32_t id) const {
	std::vector<LogRecord> out;
	auto it = std::lower_bound(journals_.begin(), journals_.end(), id,
			[](const Journal &j, uint32_t v) { return j.id < v; });
	if (it != journals_.end() && it->id == id) {
		for (size_t i = 0; i < it->ring.size(); ++i) {
			out.push_back(it->ring[(it->head + i) % it->ring.size()]);
		}
	}
	return out;
}

void MobilitySim::schedule_resident(Lane &lane, uint32_t id, uint32_t t) {
	if (!initializing_ && t <= lane.now) {
		++lane.violations.schedule;
		t = lane.now + 1;
	}
	next_[id] = t;
}

Whereabouts MobilitySim::place_kind(uint32_t id) const {
	return pop_.place[id] >= net_->buildings ? Whereabouts::outside : Whereabouts::place;
}

Whereabouts MobilitySim::origin_of(uint32_t id) const {
	switch (kind(id)) {
		case TripKind::back:
			return place_kind(id);
		case TripKind::visit_back:
		case TripKind::clinic_back:
			return Whereabouts::visit;
		default:
			return Whereabouts::home;
	}
}

Whereabouts MobilitySim::destination_of(uint32_t id) const {
	switch (kind(id)) {
		case TripKind::outbound:
			return place_kind(id);
		case TripKind::visit:
		case TripKind::clinic:
			return Whereabouts::visit;
		default:
			return Whereabouts::home;
	}
}

// ---------- Разовые поездки (#116) ----------

size_t MobilitySim::errand_index(uint32_t id) const {
	return size_t(std::lower_bound(errands_.begin(), errands_.end(), id,
			[](const ActiveErrand &e, uint32_t v) { return e.errand.id < v; }) - errands_.begin());
}

const Errand &MobilitySim::errand(uint32_t id) const {
	return errands_[errand_index(id)].errand;
}

void MobilitySim::finish_errand(Lane &lane, uint32_t id, uint32_t t) {
	ActiveErrand &e = errands_[errand_index(id)];
	e.done = true;
	const uint64_t lost = shifts_between(id, e.since, t);
	lane.lost.illness_s += lost;
	lane.lost.planned_s += lost;
	kind_[id] = uint8_t(TripKind::outbound);
}

Status MobilitySim::plan_trips(const std::vector<TripRequest> &requests, TripPlan *out) {
	if (requests.empty()) {
		return Status::success();
	}
	if (pop_.cordons == nullptr) {
		return plan_usual(requests, out);
	}
	const std::vector<RouteWorkspace *> workspaces = lane_workspaces();
	return pop_.cordons->route(requests, out, { pool_.get(), &workspaces });
}

// Без кордонов.
Status MobilitySim::plan_usual(const std::vector<TripRequest> &requests, TripPlan *out) {
	const std::vector<RouteWorkspace *> workspaces = lane_workspaces();
	PlanOptions options;
	options.pool = pool_.get();
	options.workspaces = &workspaces;
	PlanStats stats;
	return planner_->plan(requests.data(), requests.size(), out, cache_, options, stats);
}

Status MobilitySim::start_errands(const std::vector<Errand> &list, std::vector<uint8_t> &started) {
	started.assign(list.size(), 0);
	errands_.erase(std::remove_if(errands_.begin(), errands_.end(), [](const ActiveErrand &e) { return e.done; }), errands_.end());
	const size_t kept = errands_.size();
	for (size_t i = 0; i < list.size(); ++i) {
		const Errand &e = list[i];
		if (e.id >= pop_.persons || e.depart < now_ || e.building >= net_->buildings || e.there.mode == TripMode::none ||
				e.back.mode == TripMode::none) {
			return Status::error(StatusCode::invalid_argument, "движение: неверная разовая поездка");
		}
		if (loc_[e.id] != uint8_t(Whereabouts::home) || kind(e.id) == TripKind::clinic || e.depart >= options_.horizon) {
			continue;
		}
		if (next_[e.id] != kNoEvent) {
			replaced_[next_[e.id] / kSecondsPerMinute].push_back(e.id);
		}
		kind_[e.id] = uint8_t(TripKind::clinic);
		next_[e.id] = e.depart;
		residents_due_->push(0, e.depart, e.id);
		errands_.push_back({ e, now_ });
		started[i] = 1;
	}
	auto by_id = [](const ActiveErrand &a, const ActiveErrand &b) { return a.errand.id < b.errand.id; };
	std::sort(errands_.begin() + std::ptrdiff_t(kept), errands_.end(), by_id);
	std::inplace_merge(errands_.begin(), errands_.begin() + std::ptrdiff_t(kept), errands_.end(), by_id);
	// Записи прошлых суток строились по прежним правилам: пути берутся заново.
	return pop_.cordons != nullptr && pop_.cordons->ever() && errands_.size() > kept ? plan_errands() : Status::success();
}

// ---------- Пропавшие смены (#146) ----------

LostWork::Zone &LostWork::zone(uint32_t decree) {
	auto it = std::lower_bound(zones.begin(), zones.end(), decree, [](const Zone &z, uint32_t v) { return z.decree < v; });
	if (it == zones.end() || it->decree != decree) {
		it = zones.insert(it, Zone{ decree, 0, 0 });
	}
	return *it;
}

void LostWork::add(const LostWork &other) {
	illness_s += other.illness_s;
	remote_s += other.remote_s;
	cordon_s += other.cordon_s;
	planned_s += other.planned_s;
	for (const Zone &z : other.zones) {
		Zone &mine = zone(z.decree);
		mine.cancelled += z.cancelled;
		mine.lost_s += z.lost_s;
	}
}

uint64_t MobilitySim::shifts_between(uint32_t id, uint32_t from, uint32_t to) const {
	uint64_t sum = 0;
	Shift shift;
	while (to > from) {
		if (!schedule_->last_shift(id, to - 1, shift)) {
			to = to - from > kDay ? to - kDay : from;  // выходной
		} else if (shift.out >= from) {
			sum += shift.length_s;
			to = shift.out;
		} else {
			break;
		}
	}
	return sum;
}

// Поездка не состоялась из-за зоны указа decree (kRouteNone — обе точки вне зон, а пути нет).
// queued — житель уже ехал: смена посчитана в planned_s при выезде.
void MobilitySim::lose_to_cordon(Lane &lane, uint32_t id, uint32_t decree, bool queued) {
	Shift shift;
	const uint64_t lost = kind(id) == TripKind::outbound && schedule_->last_shift(id, lane.now, shift) ? shift.length_s : 0;
	lane.lost.cordon_s += lost;
	lane.lost.planned_s += queued ? 0 : lost;
	if (decree != kRouteNone) {
		LostWork::Zone &zone = lane.lost.zone(decree);
		++zone.cancelled;
		zone.lost_s += lost;
	}
}

LostWork MobilitySim::take_lost_work() {
	LostWork out;
	for (const std::unique_ptr<Lane> &lane : lanes_) {
		out.add(lane->lost);
		lane->lost = LostWork();
	}
	for (auto &[id, since] : in_hospital_) {
		const uint64_t lost = shifts_between(id, since, now_);
		out.illness_s += lost;
		out.planned_s += lost;
		since = now_;
	}
	for (ActiveErrand &e : errands_) {  // приём, который ещё не закончился
		if (!e.done && e.since != UINT32_MAX) {
			const uint64_t lost = shifts_between(e.errand.id, e.since, now_);
			out.illness_s += lost;
			out.planned_s += lost;
			e.since = now_;
		}
	}
	return out;
}

// ---------- Больница (#117) ----------

void MobilitySim::death(uint32_t id, uint32_t t) {
	const auto stay = in_hospital_.find(id);
	if (stay != in_hospital_.end()) {
		const uint64_t lost = shifts_between(id, stay->second, t);
		lanes_[0]->lost.illness_s += lost;
		lanes_[0]->lost.planned_s += lost;
		in_hospital_.erase(stay);
	}
	const size_t i = errand_index(id);
	if (i < errands_.size() && errands_[i].errand.id == id && !errands_[i].done) {
		const uint64_t lost = shifts_between(id, errands_[i].since, t);
		lanes_[0]->lost.illness_s += lost;
		lanes_[0]->lost.planned_s += lost;
		errands_[i].since = UINT32_MAX;
	}
}

Status MobilitySim::move_hospital(const std::vector<HospitalMove> &moves) {
	for (const HospitalMove &m : moves) {
		if (m.id >= pop_.persons || (m.admitted && (m.building >= net_->buildings || !can_admit(m.id))) ||
				(!m.admitted && loc_[m.id] != uint8_t(Whereabouts::hospital))) {
			return Status::error(StatusCode::invalid_argument, "движение: неверное поступление или выписка");
		}
	}
	moves_.insert(moves_.end(), moves.begin(), moves.end());
	return Status::success();
}

// До событий окна и в одном потоке: выезд, назначенный на эту же минуту, уступает поступлению, а выезд
// после выписки попадает в минутное колесо раньше, чем из него заберут эту минуту.
void MobilitySim::run_hospital_moves() {
	if (moves_.empty()) {
		return;
	}
	Lane &lane = *lanes_[0];
	initializing_ = true;  // выезд ровно в момент выписки — событием, а не сразу
	for (const HospitalMove &m : moves_) {
		const uint32_t id = m.id;
		lane.start_event(event_key(now_, id), 0, true);
		if (!m.admitted) {
			const auto stay = in_hospital_.find(id);
			const uint64_t lost = shifts_between(id, stay->second, now_);
			lane.lost.illness_s += lost;
			lane.lost.planned_s += lost;
			in_hospital_.erase(stay);
			set_loc(lane, id, Whereabouts::home);
			report(lane, id, standing_group(id), true);
			record(lane, id, LogEvent::discharged);
			settle(lane, id, now_);
			if (next_[id] != kNoEvent) {
				residents_due_->push(0, next_[id], id);
			}
			continue;
		}
		if (next_[id] != kNoEvent) {
			replaced_[next_[id] / kSecondsPerMinute].push_back(id);
			next_[id] = kNoEvent;
		}
		report(lane, id, standing_group(id), false);
		if (kind(id) == TripKind::clinic || kind(id) == TripKind::clinic_back) {
			finish_errand(lane, id, now_);
		}
		in_hospital_[id] = now_;
		kind_[id] = uint8_t(TripKind::outbound);
		ref_[id] = m.building;
		set_loc(lane, id, Whereabouts::hospital);
		record(lane, id, LogEvent::hospital, m.building);
	}
	initializing_ = false;
	moves_.clear();
}

// Убрать по одной записи на каждый уступивший выезд этой минуты.
void MobilitySim::drop_replaced(uint32_t minute, std::vector<uint32_t> &due) {
	const auto it = replaced_.find(minute);
	if (it == replaced_.end()) {
		return;
	}
	std::vector<uint32_t> &ids = it->second;
	std::sort(ids.begin(), ids.end());
	std::vector<uint8_t> dropped(ids.size(), 0);
	size_t keep = 0;
	for (uint32_t id : due) {
		size_t i = size_t(std::lower_bound(ids.begin(), ids.end(), id) - ids.begin());
		while (i < ids.size() && ids[i] == id && dropped[i]) {
			++i;
		}
		if (i < ids.size() && ids[i] == id) {
			dropped[i] = 1;
		} else {
			due[keep++] = id;
		}
	}
	due.resize(keep);
	replaced_.erase(it);
}

void MobilitySim::begin_at(Lane &lane, uint32_t id, uint32_t t) {
	if (t == lane.now) {
		begin_trip(lane, id);
	} else {
		schedule_resident(lane, id, t);
	}
}

// Житель стоит в доме, на месте или вне региона: следующая поездка из этой точки по расписанию.
void MobilitySim::settle(Lane &lane, uint32_t id, uint32_t t) {
	const Whereabouts w = Whereabouts(loc_[id]);
	if (w == Whereabouts::visit) {
		if (kind(id) == TripKind::clinic_back) {  // обратная поездка отменена: снова от этого здания
			kind_[id] = uint8_t(TripKind::clinic_back);
			ref_[id] = errand(id).building;
			begin_at(lane, id, t > lane.now ? lane.now + 60 * kSecondsPerMinute : t);
		} else {
			++lane.violations.state;  // уход с посещения назначает прибытие (after_arrival)
		}
		return;
	}
	if (kind(id) == TripKind::clinic || kind(id) == TripKind::clinic_back) {
		finish_errand(lane, id, t);
	}
	ScheduledTrip trip;
	if (!schedule_->next_trip(id, w == Whereabouts::home, t, trip) || trip.time >= options_.horizon) {
		return;
	}
	if (trip.time < t) {
		++lane.violations.schedule;
		return;
	}
	kind_[id] = uint8_t(trip.kind);
	if (trip.kind == TripKind::visit || trip.kind == TripKind::visit_back) {
		ref_[id] = trip.target;
	}
	if (trip.time == lane.now && !initializing_) {
		begin_trip(lane, id);
	} else {
		schedule_resident(lane, id, trip.time);
	}
}

void MobilitySim::after_arrival(Lane &lane, uint32_t id, TripKind arrived) {
	if (arrived == TripKind::clinic) {
		const Errand &e = errand(id);
		kind_[id] = uint8_t(TripKind::clinic_back);
		begin_at(lane, id, lane.now < e.by ? e.until : lane.now);
		return;
	}
	ScheduledTrip trip;
	if (arrived != TripKind::clinic_back && schedule_->after_arrival(id, arrived, lane.now, ref_[id], trip)) {
		if (trip.time >= options_.horizon) {
			return;
		}
		if (trip.time < lane.now) {
			++lane.violations.schedule;
			return;
		}
		kind_[id] = uint8_t(trip.kind);
		if (trip.kind == TripKind::visit || trip.kind == TripKind::visit_back) {
			ref_[id] = trip.target;
		}
		if (trip.time == lane.now) {
			begin_trip(lane, id);
		} else {
			schedule_resident(lane, id, trip.time);
		}
		return;
	}
	settle(lane, id, lane.now);
}

bool MobilitySim::moving(uint32_t id) const {
	switch (Whereabouts(loc_[id])) {
		case Whereabouts::home:
		case Whereabouts::place:
		case Whereabouts::outside:
		case Whereabouts::visit:
		case Whereabouts::hospital:
			return false;
		default:
			return true;
	}
}

// Поездка целиком: у начатой — по правилам времени выезда, у следующей — по действующим. Путь домой есть
// всегда: если кордон его отрезал — прежний.
void MobilitySim::whole_plan(uint32_t id, TripPlan &plan, TripRequest &request) const {
	const TripKind kind = this->kind(id);
	const uint8_t regime = plan_regime(id);
	request.car = pop_.car[id];
	if (kind == TripKind::outbound || kind == TripKind::back) {
		const uint32_t k = pop_.plan_index[id] + (kind == TripKind::back ? 1 : 0);
		plan = regime == 0 ? pop_.plans[k] : pop_.cordons->plan(regime, k);
		if (plan.mode == TripMode::none && kind == TripKind::back) {
			plan = pop_.plans[k];
		}
		request.from = kind == TripKind::outbound ? pop_.home[id] : pop_.place[id];
		request.to = kind == TripKind::outbound ? pop_.place[id] : pop_.home[id];
		request.period = plan.period;
		return;
	}
	if (kind == TripKind::clinic || kind == TripKind::clinic_back) {
		const Errand &e = errand(id);
		plan = kind == TripKind::clinic ? e.there : e.back;
		request.from = kind == TripKind::clinic ? pop_.home[id] : e.building;
		request.to = kind == TripKind::clinic ? e.building : pop_.home[id];
		request.period = plan.period;
		return;
	}
	if (kind == TripKind::visit_back) {
		const VisitBack *cut = visit_back(id);
		if (cut != nullptr) {
			plan = cut->plan;
			request.from = cut->building;
			request.to = pop_.home[id];
			request.period = plan.period;
			return;
		}
	}
	// Посещение — пешком по прямой с коэффициентом пешего пути, при кордоне — в обход зоны.
	request.from = kind == TripKind::visit ? pop_.home[id] : ref_[id];
	request.to = kind == TripKind::visit ? ref_[id] : pop_.home[id];
	request.period = 0;
	plan = TripPlan();
	plan.mode = TripMode::walk;
	const RoutePoint &a = net_->endpoint_pos[request.from], &b = net_->endpoint_pos[request.to];
	plan.time_s = regime == 0 ? UINT32_MAX : route_walk_time(pop_.cordons->planner(regime).network(), a, b);
	if (plan.time_s == UINT32_MAX) {
		plan.time_s = route_walk_s(net_->params, route_distance(a, b));
	}
}

const CordonTrip *MobilitySim::cordon_trip(uint32_t id) const {
	const uint8_t regime = plan_regime(id);
	if (regime == 0) {
		return nullptr;
	}
	TripPlan plan;
	TripRequest request;
	whole_plan(id, plan, request);
	return plan.mode == TripMode::cordon ? &pop_.cordons->trip(regime, plan) : nullptr;
}

// Текущий участок поездки: сама поездка или её часть между постами.
void MobilitySim::plan_for(uint32_t id, TripPlan &plan, TripRequest &request) const {
	whole_plan(id, plan, request);
	if (plan.mode == TripMode::cordon) {
		const CordonTrip &trip = pop_.cordons->trip(plan_regime(id), plan);
		plan = trip.leg[stage(id)];
		request = trip.request[stage(id)];
	}
}

const RoutePoint &MobilitySim::point(uint32_t code) const {
	return code < net_->endpoint_count() ? net_->endpoint_pos[code] : pop_.cordons->point(code);
}

void MobilitySim::begin_trip(Lane &lane, uint32_t id) {
	if (gate_ != nullptr) {
		const TripDecision decision = gate_->decide(id, kind(id), lane.now);
		if (decision != TripDecision::go) {
			++lane.stats.skipped;
			if (kind(id) == TripKind::outbound && decision != TripDecision::never) {
				const uint64_t lost = shifts_between(id, lane.now, lane.now + 1);
				(decision == TripDecision::remote ? lane.lost.remote_s : lane.lost.illness_s) += lost;
				lane.lost.planned_s += lost;
			}
			ScheduledTrip trip;
			if (decision == TripDecision::remote && schedule_->after_remote(id, lane.now, trip) && trip.time > lane.now) {
				if (trip.time < options_.horizon) {
					kind_[id] = uint8_t(trip.kind);
					ref_[id] = trip.target;
					schedule_resident(lane, id, trip.time);
				}
			} else if (decision != TripDecision::never) {
				settle(lane, id, lane.now + 1);
			} else if (kind(id) == TripKind::clinic) {
				finish_errand(lane, id, lane.now);
			}
			return;
		}
	}
	if (kind(id) == TripKind::visit) {
		forget_visit_back(id);
	}
	bool free = false;
	if (pop_.cordons != nullptr && !begin_cordon(lane, id, free)) {
		return;
	}
	TripPlan plan;
	TripRequest request;
	plan_for(id, plan, request);
	if (plan.mode == TripMode::transit && !acquire_path(lane, id, plan, request)) {
		if (path_[id] == kPathFailed) {
			path_[id] = kRouteNone;
			++lane.violations.path;
			settle(lane, id, lane.now + 1);  // поездка пропускается, житель остаётся в своей точке
		}
		return;
	}
	const TripMode mode = cordon_trip(id) != nullptr ? TripMode::cordon : plan.mode;
	report(lane, id, standing_group(id), false);
	moved_[id] = lane.now;
	++lane.stats.trips;
	++lane.stats.by_mode[size_t(mode)];
	if (free) {
		++lane.stats.free_ways;
		record(lane, id, LogEvent::free_way);
	}
	record(lane, id, LogEvent::depart, uint32_t(mode), uint32_t(kind(id)));
	if (kind(id) == TripKind::outbound) {
		lane.lost.planned_s += shifts_between(id, lane.now, lane.now + 1);
	}
	begin_leg(lane, id, plan);
}

// Путь участка закрепляется в path_. false — его нет: либо считается здесь и вставляется между фазами, затем
// участок продолжит resume, либо не восстанавливается (path_ — kPathFailed).
bool MobilitySim::acquire_path(Lane &lane, uint32_t id, const TripPlan &plan, const TripRequest &request) {
	if (path_[id] != kRouteNone) {
		return path_[id] != kPathFailed;
	}
	const TripPlanner &planner = planner_of(plan);
	const PathKey key = trip_path_key(planner.network(), request, plan);
	const uint32_t slot = cache_->pin_shared(key, lane.cache);
	if (slot != kRouteNone) {
		const bool rides = cache_->ride_count(slot) > 0;
		if (!rides) {
			cache_->unpin_shared(slot, lane.cache);
		}
		path_[id] = rides ? slot : kPathFailed;
		return rides;
	}
	Lane::FoundPath found;
	found.id = id;
	found.key = key;
	found.ok = planner.rebuild_path(lane.workspace(*net_), request, plan, found.path);
	lane.paths.push_back(std::move(found));
	next_[id] = lane.now;
	if (!lane.in_run) {  // иначе продолжит событие рейса (run_event)
		StopEvent e;
		e.key = event_key(lane.now, id);
		e.type = StopEvent::begin;
		lane.blocked.push_back(e);
	}
	return false;
}

void MobilitySim::begin_leg(Lane &lane, uint32_t id, const TripPlan &plan) {
	if (plan.mode == TripMode::transit) {
		ride_ix_[id] = 0;
		walk(lane, id, plan.access_s, kToStop);
		return;
	}
	leg_[id] = last_leg(id);
	set_loc(lane, id, plan.mode == TripMode::car ? Whereabouts::car : Whereabouts::walk);
	after(lane, id, plan.time_s);
}

// Продолжить то, что ждало пути: выезд или участок после поста.
void MobilitySim::resume(Lane &lane, uint32_t id) {
	if (moving(id)) {
		next_leg(lane, id);
	} else {
		begin_trip(lane, id);
	}
}

void MobilitySim::after(Lane &lane, uint32_t id, uint32_t secs) {
	const uint32_t cluster = event_cluster(id);
	if (cluster != kRouteNone) {
		if (lane.cluster == kRouteNone) {
			if (secs == 0) {  // приход в очередь или к посту в том же событии исполнит группа остановок
				StopEvent e;
				e.key = event_key(lane.now, id);
				e.type = StopEvent::arrival;
				next_[id] = lane.now;
				forward(lane, cluster, e);
				return;
			}
		} else if (lane.now + secs < window_end_ && cluster != lane.cluster) {
			// Быстрее минуты в другую группу: по построению групп так не бывает.
			++lane.violations.schedule;
			secs = window_end_ - lane.now;
		}
	}
	if (secs > 0) {
		schedule_resident(lane, id, lane.now + secs);
	} else {
		leg_done(lane, id);
	}
}

void MobilitySim::walk(Lane &lane, uint32_t id, uint32_t secs, uint8_t leg) {
	leg_[id] = leg;
	set_loc(lane, id, Whereabouts::walk);
	after(lane, id, secs);
}

void MobilitySim::release_path(Lane &lane, uint32_t id) {
	if (path_[id] != kRouteNone) {
		cache_->unpin_shared(path_[id], lane.cache);
		path_[id] = kRouteNone;
	}
}

void MobilitySim::leg_done(Lane &lane, uint32_t id) {
	if (loc_[id] == uint8_t(Whereabouts::back)) {
		if (kind(id) == TripKind::clinic_back) {
			ref_[id] = errand(id).building;
		}
		set_loc(lane, id, origin_of(id));
		report(lane, id, standing_group(id), true);
		record(lane, id, LogEvent::returned);
		++lane.stats.returned;
		settle(lane, id, lane.now);
	} else if (leg_[id] == kToStop) {
		enqueue(lane, id);
	} else if (leg_[id] == kToPost) {
		reach_post(lane, id);
	} else {
		arrive(lane, id);
	}
}

void MobilitySim::arrive(Lane &lane, uint32_t id) {
	const Whereabouts w = destination_of(id);
	if (kind(id) == TripKind::clinic) {
		ref_[id] = errand(id).building;
	}
	set_loc(lane, id, w);
	report(lane, id, standing_group(id), true);
	record(lane, id, LogEvent::arrive, uint32_t(w));
	++lane.stats.arrivals;
	release_path(lane, id);
	after_arrival(lane, id, kind(id));
}

uint32_t MobilitySim::boarding_pos(uint32_t id) const {
	const TransitRide ride = cache_->rides(path_[id])[ride_ix_[id]];
	return net_->route_first[ride.route] + ride.board;
}

void MobilitySim::enqueue(Lane &lane, uint32_t id) {
	const TransitRide ride = cache_->rides(path_[id])[ride_ix_[id]];
	const uint32_t k = net_->route_first[ride.route] + ride.board;
	const uint32_t limit = lane.now + fleet_.max_wait_s;
	// Очередь — в порядке (время прихода, ID): пересаживающийся без пешего участка приходит в
	// событии рейса, то есть позже по обработке, чем житель с большим ID в тот же момент.
	StopQueue &q = waiting_[k];
	size_t i = q.items.size();
	while (i > q.head && q.items[i - 1].limit == limit && q.items[i - 1].id > id) {
		--i;
	}
	q.items.insert(q.items.begin() + std::ptrdiff_t(i), Waiting{ id, limit, ride.alight });
	lane.stats.max_queue = std::max<uint64_t>(lane.stats.max_queue, q.size());
	ref_[id] = k;
	set_loc(lane, id, Whereabouts::wait);
	record(lane, id, LogEvent::queue, ride.route, ride.board);
	schedule_resident(lane, id, limit);  // предел ожидания; севшего он уже не касается
	if (limit < window_end_) {
		StopEvent e;
		e.key = event_key(limit, id);
		e.arg = k;
		e.type = StopEvent::limit;
		lane.late.push_back(e);
		std::push_heap(lane.late.begin(), lane.late.end(), std::greater<StopEvent>());
	} else if (!q.checked) {
		q.checked = true;
		checks_due_->push(lane.index, limit, k);
	}
}

void MobilitySim::resident_event(Lane &lane, uint32_t id) {
	switch (Whereabouts(loc_[id])) {
		case Whereabouts::home:
		case Whereabouts::place:
		case Whereabouts::outside:
		case Whereabouts::visit:
			begin_trip(lane, id);
			break;
		case Whereabouts::walk:
		case Whereabouts::car:
		case Whereabouts::back:
			leg_done(lane, id);
			break;
		case Whereabouts::wait:
			wait_limit(lane, id);
			break;
		case Whereabouts::post:
			post_limit(lane, id);
			break;
		default:
			++lane.violations.state;
			break;
	}
}

// ---------- Кордон (#144, #145) ----------

const MobilitySim::VisitBack *MobilitySim::visit_back(uint32_t id) const {
	const auto it = std::lower_bound(visit_backs_.begin(), visit_backs_.end(), id, [](const VisitBack &v, uint32_t x) { return v.id < x; });
	return it != visit_backs_.end() && it->id == id && !it->done ? &*it : nullptr;
}

// Каждый житель меняет только свою запись, поэтому потоки не мешают друг другу.
void MobilitySim::forget_visit_back(uint32_t id) {
	if (const VisitBack *v = visit_back(id)) {
		visit_backs_[size_t(v - visit_backs_.data())].done = true;
	}
}

uint32_t MobilitySim::walk_time(uint32_t id, const RoutePoint &a, const RoutePoint &b) const {
	const uint32_t t = route_walk_time(planner_of(id).network(), a, b);
	return t == UINT32_MAX ? route_walk_s(net_->params, route_distance(a, b)) : t;
}

uint8_t MobilitySim::last_leg(uint32_t id) const {
	const CordonTrip *trip = cordon_trip(id);
	return trip != nullptr && stage(id) + 1 < trip->legs ? kToPost : kToDest;
}

// Группа остановок, которая исполнит следующее событие жителя в пути; kRouteNone — он зависит только от себя.
uint32_t MobilitySim::event_cluster(uint32_t id) const {
	const Whereabouts w = Whereabouts(loc_[id]);
	if (w == Whereabouts::walk && leg_[id] == kToStop) {
		return pos_cluster_[boarding_pos(id)];
	}
	return (w == Whereabouts::walk || w == Whereabouts::car) && leg_[id] == kToPost ? post_cluster_ : kRouteNone;
}

// Можно ли начать поездку при действующих кордонах; free — домой прежним путём без контроля.
bool MobilitySim::begin_cordon(Lane &lane, uint32_t id, bool &free) {
	const Cordons &cordons = *pop_.cordons;
	const uint8_t current = cordons.current();
	regime_[id] = current;
	if (current == 0) {
		return true;
	}
	bool denied = false, no_way = false;
	auto side = [&](uint32_t code) { return cordons.side(net_->endpoint_pos[code]); };
	switch (kind(id)) {
		case TripKind::outbound: {
			const TripPlan &p = cordons.plan(current, pop_.plan_index[id]);
			denied = p.mode == TripMode::none;
			no_way = denied && !Cordons::no_pass(p);
			break;
		}
		case TripKind::back: {
			const TripPlan &p = cordons.plan(current, pop_.plan_index[id] + 1);
			free = p.mode == TripMode::none;
			lane.violations.state += Cordons::no_pass(p);  // путь назад считается каждому, кого кордон застал не дома
			break;
		}
		case TripKind::clinic:
			denied = no_way = errand(id).there.mode == TripMode::none;
			break;
		case TripKind::clinic_back:
			free = errands_[errand_index(id)].free;
			break;
		case TripKind::visit:
			denied = side(pop_.home[id]) != side(ref_[id]);
			break;
		default:
			free = visit_back(id) == nullptr && side(ref_[id]) != side(pop_.home[id]);
			break;
	}
	if (denied) {
		++lane.stats.denied;
		lane.stats.denied_work += kind(id) == TripKind::outbound;
		record(lane, id, LogEvent::denied, no_way ? 1 : 0);
		uint32_t zone = side(pop_.home[id]);
		if (zone == kRouteNone) {
			zone = side(kind(id) == TripKind::outbound ? pop_.place[id] : kind(id) == TripKind::clinic ? errand(id).building : ref_[id]);
		}
		lose_to_cordon(lane, id, zone == kRouteNone ? kRouteNone : cordons.zones()[zone].decree, false);
		settle(lane, id, lane.now + 1);
		return false;
	}
	if (free) {
		regime_[id] = 0;
	}
	return true;
}

// События постов этого окна — группе постов.
void MobilitySim::forward_posts(Lane &lane) {
	for (uint32_t g = 0; g < posts_.size(); ++g) {
		PostQueue &q = posts_[g];
		StopEvent e;
		e.arg = g;
		if (q.wake < window_end_) {
			e.key = event_key(q.wake, kPostEntityBase + g);
			e.type = StopEvent::post;
			forward(lane, post_cluster_, e);
		}
		e.type = StopEvent::patience;
		for (; q.limit_head < q.limits.size() && q.limits[q.limit_head].first < window_end_; ++q.limit_head) {
			e.key = event_key(q.limits[q.limit_head].first, q.limits[q.limit_head].second);
			forward(lane, post_cluster_, e);
		}
		if (q.limit_head == q.limits.size() || q.limit_head >= 4096) {
			q.limits.erase(q.limits.begin(), q.limits.begin() + std::ptrdiff_t(q.limit_head));
			q.limit_head = 0;
		}
	}
}

void MobilitySim::reach_post(Lane &lane, uint32_t id) {
	const uint32_t g = cordon_trip(id)->post[stage(id)];
	const bool medical = kind(id) == TripKind::clinic || kind(id) == TripKind::clinic_back;
	if (!pop_.cordons->posts()[g].standing) {  // зону сняли, пока житель ехал
		pass_post(lane, id, g, nullptr);
		return;
	}
	PostQueue &q = posts_[g];
	const PostEntry entry{ uint8_t(medical ? 0 : 1), lane.now, id };
	q.waiting.insert(std::upper_bound(q.waiting.begin(), q.waiting.end(), entry), entry);
	lane.stats.max_post_queue = std::max<uint64_t>(lane.stats.max_post_queue, q.waiting.size() + (q.busy ? 1 : 0));
	release_path(lane, id);
	set_loc(lane, id, Whereabouts::post);
	record(lane, id, LogEvent::post_queue, g);
	if (kind(id) == TripKind::outbound || kind(id) == TripKind::clinic) {  // домой ждут, пока не пройдут
		const uint32_t limit = lane.now + pop_.cordons->rules().patience_s;
		schedule_resident(lane, id, limit);
		q.limits.push_back({ limit, id });
	}
	if (q.wake == kNoEvent) {
		q.wake = lane.now;
		StopEvent e;
		e.key = event_key(lane.now, kPostEntityBase + g);
		e.arg = g;
		e.type = StopEvent::post;
		lane.late.push_back(e);
		std::push_heap(lane.late.begin(), lane.late.end(), std::greater<StopEvent>());
	}
}

// Проверенный проходит, затем пост берёт первого из очереди.
void MobilitySim::post_event(Lane &lane, uint32_t g) {
	PostQueue &q = posts_[g];
	q.wake = kNoEvent;
	if (q.busy) {
		q.busy = false;
		const PostEntry passed = q.serving;
		pass_post(lane, passed.id, g, &passed);
		if (next_[passed.id] != lane.now) {
			dispatch(lane, passed.id);
		}
	}
	if (q.waiting.empty()) {
		return;
	}
	q.serving = q.waiting.front();
	q.waiting.erase(q.waiting.begin());
	q.busy = true;
	next_[q.serving.id] = kNoEvent;
	q.wake = lane.now + pop_.cordons->rules().service_s;
	if (q.wake < window_end_) {
		StopEvent e;
		e.key = event_key(q.wake, kPostEntityBase + g);
		e.arg = g;
		e.type = StopEvent::post;
		lane.late.push_back(e);
		std::push_heap(lane.late.begin(), lane.late.end(), std::greater<StopEvent>());
	}
}

void MobilitySim::pass_post(Lane &lane, uint32_t id, uint32_t g, const PostEntry *entry) {
	release_path(lane, id);
	next_[id] = kNoEvent;
	if (entry != nullptr) {
		const uint32_t waited = lane.now - entry->since;
		moved_[id] += waited;
		lane.stats.post_wait_s += waited;
		PostQueue &q = posts_[g];
		if (q.day != lane.now / kDay) {
			q.day = lane.now / kDay;
			q.today = PostStatus();
		}
		++q.today.passed;
		q.today.max_wait_s = std::max(q.today.max_wait_s, waited);
	}
	++lane.stats.post_passed;
	record(lane, id, LogEvent::post_pass, g);
	kind_[id] = uint8_t((kind_[id] & ~kRerouted) + kStage);
	next_leg(lane, id);
}

void MobilitySim::next_leg(Lane &lane, uint32_t id) {
	TripPlan plan;
	TripRequest request;
	plan_for(id, plan, request);
	if (plan.mode == TripMode::transit && !acquire_path(lane, id, plan, request)) {
		if (path_[id] != kPathFailed) {
			return;
		}
		path_[id] = kRouteNone;  // не должно случаться: пешком за то же время
		++lane.violations.path;
		plan.mode = TripMode::walk;
	}
	begin_leg(lane, id, plan);
}

// Терпение кончилось: домой тем же путём; через уже пройденный пост — без очереди.
void MobilitySim::post_limit(Lane &lane, uint32_t id) {
	const uint32_t g = cordon_trip(id)->post[stage(id)];
	PostQueue &q = posts_[g];
	const auto it = std::find_if(q.waiting.begin(), q.waiting.end(), [id](const PostEntry &e) { return e.id == id; });
	moved_[id] += lane.now - it->since;
	q.waiting.erase(it);
	++lane.stats.post_cancelled;
	record(lane, id, LogEvent::post_cancel, g);
	lose_to_cordon(lane, id, pop_.cordons->posts()[g].decree, true);
	ref_[id] = kAtPost | g;
	set_loc(lane, id, Whereabouts::back);
	after(lane, id, lane.now - moved_[id]);
}

PostStatus MobilitySim::post_status(uint32_t g) const {
	PostStatus out;
	if (g < posts_.size()) {
		const PostQueue &q = posts_[g];
		if (now_ > 0 && q.day == (now_ - 1) / kDay) {
			out = q.today;
		}
		out.waiting = uint32_t(q.waiting.size()) + (q.busy ? 1 : 0);
	}
	return out;
}

std::vector<RouteWorkspace *> MobilitySim::lane_workspaces() {
	std::vector<RouteWorkspace *> out;
	for (const std::unique_ptr<Lane> &lane : lanes_) {
		out.push_back(&lane->workspace(*net_));
	}
	return out;
}

// Зоны или посты меняются раньше остальных событий секунды и в одном потоке. Начатые поездки идут по прежним
// правилам, стоящие получают новые пути и время выезда.
Status MobilitySim::run_cordon_change() {
	if (!zones_changed_) {
		return Status::success();
	}
	zones_changed_ = false;
	cordon_changed_at_ = now_;
	if (pop_.cordons == nullptr) {
		return Status::error(StatusCode::invalid_state, "движение: кордонов в партии нет");
	}
	Cordons &cordons = *pop_.cordons;
	posts_.resize(cordons.posts().size());
	Status st = build_clusters();
	if (!st.ok()) {
		return st;
	}
	Lane &lane = *lanes_[0];
	// Очередь снятой зоны проходит сразу.
	for (uint32_t g = 0; g < posts_.size(); ++g) {
		PostQueue &q = posts_[g];
		if (cordons.posts()[g].standing) {
			continue;
		}
		std::vector<PostEntry> all;
		if (q.busy) {
			all.push_back(q.serving);
		}
		all.insert(all.end(), q.waiting.begin(), q.waiting.end());
		q.busy = false;
		q.wake = kNoEvent;
		q.waiting.clear();
		q.limits.clear();
		q.limit_head = 0;
		for (const PostEntry &e : all) {
			lane.start_event(event_key(now_, e.id), 0, true);
			pass_post(lane, e.id, g, &e);
			if (next_[e.id] != kNoEvent && next_[e.id] != now_) {
				residents_due_->push(0, next_[e.id], e.id);
			}
		}
	}
	const uint8_t before = cordons.current();
	std::vector<std::array<uint8_t, 256>> seen(pool_->size());
	pool_->run(pop_.persons, 65536, [&](size_t a, size_t b, unsigned w) {
		for (size_t id = a; id < b; ++id) {
			if (regime_[id] != 0 && moving(uint32_t(id))) {
				seen[w][regime_[id]] = 1;
			}
		}
	});
	std::vector<uint8_t> used(256, 0);
	for (const auto &part : seen) {
		for (size_t r = 0; r < used.size(); ++r) {
			used[r] |= part[r];
		}
	}
	const std::vector<RouteWorkspace *> workspaces = lane_workspaces();
	st = cordons.change(zones_, loc_.data(), used, { pool_.get(), &workspaces });
	if (st.ok()) {
		trees_.erase(std::remove_if(trees_.begin(), trees_.end(), [](const KeptTree &t) { return (t.key >> 40) != 0; }), trees_.end());
		st = plan_errands();
	}
	if (st.ok()) {
		st = plan_visit_backs();
	}
	if (st.ok()) {
		settle_affected(before);
	}
	return st;
}

Status MobilitySim::prepare_cordons(const std::vector<CordonZone> &zones, const std::vector<uint32_t> &open, uint32_t steps) {
	if (pop_.cordons == nullptr || zones_changed_) {
		return Status::success();  // смена этой границы ещё не исполнена и возьмёт готовое
	}
	const std::vector<RouteWorkspace *> workspaces = lane_workspaces();
	return pop_.cordons->prepare(zones, open, steps, { pool_.get(), &workspaces });
}

// Новое время выезда стоящим, чей план изменился.
void MobilitySim::settle_affected(uint8_t before) {
	const Cordons &cordons = *pop_.cordons;
	const uint8_t after = cordons.current();
	std::vector<std::vector<uint32_t>> found(pool_->size());
	pool_->run(pop_.persons, 4096, [&](size_t a, size_t b, unsigned w) {
		for (size_t i = a; i < b; ++i) {
			const uint32_t id = uint32_t(i), k = pop_.plan_index[id];
			const TripKind kind = this->kind(id);
			if (k == kRouteNone || moving(id) || loc_[id] == uint8_t(Whereabouts::hospital) ||
					(kind != TripKind::outbound && kind != TripKind::back)) {
				continue;
			}
			if (cordons.changed(before, k) || cordons.changed(before, k + 1) || cordons.changed(after, k) || cordons.changed(after, k + 1)) {
				found[w].push_back(id);
			}
		}
	});
	std::vector<uint32_t> ids;
	for (const std::vector<uint32_t> &part : found) {
		ids.insert(ids.end(), part.begin(), part.end());
	}
	std::sort(ids.begin(), ids.end());
	Lane &lane = *lanes_[0];
	initializing_ = true;  // выезды этой секунды — событиями
	for (uint32_t id : ids) {
		lane.start_event(event_key(now_, id), 0, true);
		if (next_[id] != kNoEvent) {
			replaced_[next_[id] / kSecondsPerMinute].push_back(id);
			next_[id] = kNoEvent;
		}
		settle(lane, id, now_);
		if (next_[id] != kNoEvent) {
			residents_due_->push(0, next_[id], id);
		}
	}
	initializing_ = false;
}

// Пути разовых поездок, которые ещё не начались, — по действующим правилам; обратный без пути — прежний.
Status MobilitySim::plan_errands() {
	std::vector<TripRequest> requests;
	std::vector<std::pair<ActiveErrand *, bool>> of;
	for (ActiveErrand &a : errands_) {
		const uint32_t id = a.errand.id;
		if (a.done || (kind(id) == TripKind::clinic_back && moving(id))) {
			continue;
		}
		if (kind(id) == TripKind::clinic && !moving(id)) {
			requests.push_back({ pop_.home[id], a.errand.building, pop_.car[id], a.errand.there.period });
			of.push_back({ &a, false });
		}
		requests.push_back({ a.errand.building, pop_.home[id], pop_.car[id], a.errand.back.period });
		of.push_back({ &a, true });
	}
	std::vector<TripPlan> plans(requests.size());
	Status st = plan_trips(requests, plans.data());
	std::vector<TripRequest> cut;
	std::vector<ActiveErrand *> cut_of;
	for (size_t i = 0; st.ok() && i < requests.size(); ++i) {
		ActiveErrand &a = *of[i].first;
		(of[i].second ? a.errand.back : a.errand.there) = plans[i];
		if (of[i].second) {
			a.free = plans[i].mode == TripMode::none;
			if (a.free) {
				cut.push_back(requests[i]);
				cut_of.push_back(&a);
			}
		}
	}
	if (st.ok() && !cut.empty()) {
		std::vector<TripPlan> usual(cut.size());
		st = plan_usual(cut, usual.data());
		for (size_t i = 0; i < cut.size(); ++i) {
			cut_of[i]->errand.back = usual[i];
		}
	}
	return st;
}

// Обратный путь через посты тем, кого кордон застал на посещении по другую сторону границы.
Status MobilitySim::plan_visit_backs() {
	const Cordons &cordons = *pop_.cordons;
	std::vector<VisitBack> kept;
	for (const VisitBack &v : visit_backs_) {
		if (!v.done && kind(v.id) == TripKind::visit_back && moving(v.id)) {
			kept.push_back(v);
		}
	}
	std::vector<std::vector<uint32_t>> found(pool_->size());
	if (cordons.current() != 0) {
		pool_->run(pop_.persons, 4096, [&](size_t a, size_t b, unsigned w) {
			for (size_t i = a; i < b; ++i) {
				const uint32_t id = uint32_t(i);
				const bool there = kind(id) == TripKind::visit && moving(id);
				const bool stays = kind(id) == TripKind::visit_back && loc_[id] == uint8_t(Whereabouts::visit);
				if ((there || stays) && cordons.side(net_->endpoint_pos[pop_.home[id]]) != cordons.side(net_->endpoint_pos[ref_[id]])) {
					found[w].push_back(id);
				}
			}
		});
	}
	std::vector<VisitBack> made;
	for (const std::vector<uint32_t> &part : found) {
		for (uint32_t id : part) {
			made.push_back({ id, ref_[id], TripPlan(), false });
		}
	}
	std::sort(made.begin(), made.end(), [](const VisitBack &a, const VisitBack &b) { return a.id < b.id; });
	std::vector<TripRequest> requests;
	for (const VisitBack &v : made) {
		requests.push_back({ v.building, pop_.home[v.id], pop_.car[v.id], uint8_t(route_period_at(*net_, now_)) });
	}
	std::vector<TripPlan> plans(made.size());
	const Status st = plan_trips(requests, plans.data());
	for (size_t i = 0; i < made.size(); ++i) {
		made[i].plan = plans[i];
		if (plans[i].mode != TripMode::none) {
			kept.push_back(made[i]);
		}
	}
	std::sort(kept.begin(), kept.end(), [](const VisitBack &a, const VisitBack &b) { return a.id < b.id; });
	visit_backs_.swap(kept);
	return st;
}

// ---------- Новый путь после предела ожидания (#44) ----------

uint32_t MobilitySim::destination_endpoint(uint32_t id) const {
	TripPlan plan;
	TripRequest request;
	plan_for(id, plan, request);
	return request.to;
}

// Предел ожидания. Первый раз за поездку — новый путь от остановки ожидания к той же цели без куска
// маршрута, на котором житель ждал: транспортом (подход от этой остановки) или пешком. Если пути нет
// или предел превышен второй раз — отмена и возвращение в начало поездки пройденным путём без
// времени ожидания (с первой остановки — это подход пешком).
void MobilitySim::wait_limit(Lane &lane, uint32_t id) {
	const uint32_t k = ref_[id];
	Reroute r;
	const bool first = !(kind_[id] & kRerouteUsed);
	if (first && !take_reroute(lane, id, k, r)) {
		StopEvent e;
		e.key = event_key(lane.now, id);
		e.arg = k;
		e.type = StopEvent::limit;
		e.counted = true;
		lane.blocked.push_back(e);
		next_[id] = lane.now;
		return;
	}
	StopQueue &q = waiting_[k];
	const auto it = std::find_if(q.items.begin() + std::ptrdiff_t(q.head), q.items.end(), [&](const Waiting &w) { return w.id == id; });
	if (it == q.items.begin() + std::ptrdiff_t(q.head)) {
		q.drop(1);
	} else {
		q.items.erase(it);
	}
	moved_[id] += fleet_.max_wait_s;  // событие предела: ждал ровно max_wait
	// ref_ остаётся позицией очереди: от этой остановки идёт новый путь или возвращение (положение в снимке).
	if (first && r.plan.mode != TripMode::none) {
		release_path(lane, id);
		kind_[id] |= kRerouted | kRerouteUsed;
		++lane.stats.rerouted;
		if (r.plan.mode == TripMode::transit) {
			path_[id] = r.slot;
			ride_ix_[id] = 0;
			record(lane, id, LogEvent::reroute, uint32_t(r.plan.mode), cache_->start_stop(r.slot), r.plan.end_stop);
			walk(lane, id, r.plan.access_s, kToStop);
		} else {
			++lane.stats.rerouted_walk;
			record(lane, id, LogEvent::reroute, uint32_t(r.plan.mode), 0, 0);
			walk(lane, id, r.plan.time_s, last_leg(id));
		}
		return;
	}
	const uint32_t back = lane.now - moved_[id];
	record(lane, id, LogEvent::cancel, net_->pos_route[k], net_->pos_index[k]);
	++lane.stats.cancelled;
	if (kind(id) == TripKind::back) {
		++lane.stats.cancelled_back;
	}
	++lane.stats.cancelled_by_mode[std::min<uint32_t>(net_->route_mode[net_->pos_route[k]], 15)];
	release_path(lane, id);
	set_loc(lane, id, Whereabouts::back);
	after(lane, id, back);
}

// Новый путь жителя, посчитанный заранее для этой позиции и этого момента (вида none — пути нет ни
// транспортом, ни пешком); путь транспорта закреплён в кеше. false — не посчитан: считается здесь тем же
// расчётом, вставляется в кеш между фазами, затем событие повторяется.
bool MobilitySim::take_reroute(Lane &lane, uint32_t id, uint32_t pos, Reroute &out) {
	auto it = std::lower_bound(ready_.begin(), ready_.end(), std::make_pair(id, lane.now),
			[](const Reroute &r, const std::pair<uint32_t, uint32_t> &v) { return r.id != v.first ? r.id < v.first : r.time < v.second; });
	if (it != ready_.end() && it->id == id && it->pos == pos && it->time == lane.now) {
		out = *it;
		it->slot = kRouteNone;  // закрепление переходит к поездке
		lane.stats.reroute_ready += it->early;
		return true;
	}
	const RouteNetwork &net = *net_;
	const uint32_t to = destination_endpoint(id);
	Lane::FoundReroute found;
	found.reroute.id = id;
	found.reroute.pos = pos;
	found.reroute.time = lane.now;
	planner_of(id).reroute(lane.workspace(net), net.pos_stop[pos], net.pos_route[pos], uint8_t(route_period_at(net, lane.now)),
			&to, 1, &found.reroute.plan, &found.path);
	++lane.stats.reroute_trees;
	lane.reroutes.push_back(std::move(found));
	return false;
}

// Положить путь транспорта в кеш и закрепить.
void MobilitySim::insert_reroute(Reroute &r, const TransitPath &path) {
	if (r.plan.mode != TripMode::transit) {
		return;
	}
	PathKey key;
	key.tree = r.plan.tree;
	key.origin = reroute_origin(net_->pos_stop[r.pos], net_->pos_route[r.pos]);
	key.end_stop = r.plan.end_stop;
	key.period = r.plan.period;
	r.slot = cache_->insert(key, path);
	cache_->pin(r.slot);
}

void MobilitySim::release_ready() {
	if (cache_ != nullptr) {
		for (const Reroute &r : ready_) {
			if (r.slot != kRouteNone) {
				cache_->unpin(r.slot);
			}
		}
	}
	ready_.clear();
}

// Новые пути ждущих с пределом ожидания в [begin, end): группы (позиция очереди, период предела),
// одно дерево на группу, группы — в нескольких потоках; пути кладутся в кеш в порядке групп.
void MobilitySim::prepare_reroutes(uint32_t begin, uint32_t end) {
	release_ready();
	if (net_ == nullptr || begin >= end) {
		return;
	}
	const auto t0 = std::chrono::steady_clock::now();
	struct Timer {
		double &out;
		std::chrono::steady_clock::time_point t0;
		~Timer() { out += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count(); }
	} timer{ stats_.reroute_s, t0 };
	const RouteNetwork &net = *net_;
	struct Job {
		uint32_t tag, pos, period, id, time, to;
	};
	std::vector<Job> jobs;
	for (uint32_t k = 0; k < waiting_.size(); ++k) {
		const StopQueue &q = waiting_[k];  // пределы не убывают
		for (size_t i = q.head; i < q.items.size() && q.items[i].limit < end; ++i) {
			const uint32_t id = q.items[i].id;
			if (!(kind_[id] & kRerouteUsed)) {
				jobs.push_back(Job{ planner_of(id).tag(), k, route_period_at(net, q.items[i].limit), id, q.items[i].limit, destination_endpoint(id) });
			}
		}
	}
	if (jobs.empty()) {
		return;
	}
	std::sort(jobs.begin(), jobs.end(), [](const Job &a, const Job &b) {
		return std::tie(a.tag, a.pos, a.period, a.id) < std::tie(b.tag, b.pos, b.period, b.id);
	});
	std::vector<size_t> first;
	for (size_t i = 0; i < jobs.size(); ++i) {
		if (i == 0 || jobs[i].tag != jobs[i - 1].tag || jobs[i].pos != jobs[i - 1].pos || jobs[i].period != jobs[i - 1].period) {
			first.push_back(i);
		}
	}
	first.push_back(jobs.size());
	const size_t groups = first.size() - 1;
	std::vector<TripPlan> plans(jobs.size());
	std::vector<TransitPath> paths(jobs.size());
	std::vector<uint32_t> to(jobs.size());
	for (size_t i = 0; i < jobs.size(); ++i) {
		to[i] = jobs[i].to;
	}
	std::vector<uint64_t> keys(groups);
	for (size_t g = 0; g < groups; ++g) {
		keys[g] = uint64_t(jobs[first[g]].tag) << 40 | uint64_t(jobs[first[g]].pos) << 8 | jobs[first[g]].period;
	}
	const std::vector<const StopTree *> trees = reroute_trees(keys);
	pool_->run(groups, 1, [&](size_t g0, size_t g1, unsigned w) {
		for (size_t g = g0; g < g1; ++g) {
			const size_t a = first[g];
			const Job &j = jobs[a];
			tagged_planner(j.tag).reroute(lanes_[w]->workspace(net), *trees[g], net.pos_stop[j.pos], uint8_t(j.period), to.data() + a,
					first[g + 1] - a, plans.data() + a, paths.data() + a);
		}
	});
	ready_.reserve(jobs.size());
	for (size_t i = 0; i < jobs.size(); ++i) {
		Reroute r;
		r.id = jobs[i].id;
		r.pos = jobs[i].pos;
		r.time = jobs[i].time;
		r.plan = plans[i];
		r.early = true;
		insert_reroute(r, paths[i]);
		ready_.push_back(r);
	}
	std::sort(ready_.begin(), ready_.end(), [](const Reroute &a, const Reroute &b) { return a.id < b.id; });
}

// Деревья для ключей (метка сети << 40 | позиция << 8 | период, по возрастанию): сохранённые с прошлых окон и построенные
// сейчас в нескольких потоках. Сверх предела памяти уходят деревья, которые дольше всех не нужны, но не
// нужные сейчас.
std::vector<const StopTree *> MobilitySim::reroute_trees(const std::vector<uint64_t> &keys) {
	const RouteNetwork &net = *net_;
	++tree_window_;
	std::vector<size_t> missing;
	for (size_t g = 0, i = 0; g < keys.size(); ++g) {
		while (i < trees_.size() && trees_[i].key < keys[g]) {
			++i;
		}
		if (i < trees_.size() && trees_[i].key == keys[g]) {
			trees_[i].used = tree_window_;
		} else {
			missing.push_back(g);
		}
	}
	const size_t limit = std::max<size_t>(keys.size(),
			size_t(options_.reroute_tree_bytes / StopTree::bytes(net.stop_count(), net.pos_count())));
	std::vector<std::unique_ptr<StopTree>> spare;
	if (trees_.size() + missing.size() > limit) {
		const size_t drop = trees_.size() + missing.size() - limit;
		std::vector<std::pair<uint32_t, uint64_t>> age;
		for (const KeptTree &t : trees_) {
			age.push_back({ t.used, t.key });
		}
		std::nth_element(age.begin(), age.begin() + std::ptrdiff_t(drop - 1), age.end());
		const std::pair<uint32_t, uint64_t> last = age[drop - 1];
		size_t keep = 0;
		for (KeptTree &t : trees_) {
			if (std::make_pair(t.used, t.key) <= last) {
				spare.push_back(std::move(t.tree));
			} else if (&trees_[keep] != &t) {
				trees_[keep++] = std::move(t);
			} else {
				++keep;
			}
		}
		trees_.resize(keep);
	}
	for (size_t g : missing) {
		KeptTree t;
		t.key = keys[g];
		t.used = tree_window_;
		if (!spare.empty()) {
			t.tree = std::move(spare.back());
			spare.pop_back();
		} else {
			t.tree.reset(new StopTree());
		}
		trees_.push_back(std::move(t));
	}
	std::sort(trees_.begin(), trees_.end(), [](const KeptTree &a, const KeptTree &b) { return a.key < b.key; });
	std::vector<const StopTree *> out;
	std::vector<StopTree *> build;
	for (size_t g = 0, i = 0, m = 0; g < keys.size(); ++g) {
		while (trees_[i].key < keys[g]) {
			++i;
		}
		out.push_back(trees_[i].tree.get());
		if (m < missing.size() && missing[m] == g) {
			build.push_back(trees_[i].tree.get());
			++m;
		}
	}
	pool_->run(build.size(), 1, [&](size_t a, size_t b, unsigned w) {
		for (size_t m = a; m < b; ++m) {
			const uint32_t pos = uint32_t(keys[missing[m]] >> 8);  // без метки сети
			tagged_planner(uint32_t(keys[missing[m]] >> 40)).reroute_tree(lanes_[w]->workspace(net), net.pos_stop[pos], net.pos_route[pos], uint8_t(keys[missing[m]]),
					*build[m]);
		}
	});
	stats_.reroute_trees += build.size();
	return out;
}

// ---------- Рейсы ----------

// Рейсы суток: от первой остановки с интервалом периода; фаза — розыгрыш в первом периоде с
// движением (и заново после периода без движения); интервал через границу периода — уже новый.
// Состояние маршрута переходит через полночь. Номер рейса — порядок (отправление, маршрут) в сутках.
Status MobilitySim::generate_day(uint32_t day) {
	const RouteNetwork &net = *net_;
	merge_lanes();  // свободные слоты рейсов
	const uint64_t limit = std::min<uint64_t>(uint64_t(day + 1) * kDay, options_.horizon);
	std::vector<std::pair<uint32_t, uint32_t>> all;
	for (uint32_t r = 0; r < net.route_count(); ++r) {
		RouteGen &g = gen_[r];
		uint64_t tm = g.tm;
		while (tm < limit) {
			const uint32_t h = net.route_headway(r, route_period_at(net, tm));
			if (h == 0) {
				tm = next_boundary(net, tm);
				g.phased = false;
				continue;
			}
			if (!g.phased) {
				// Розыгрыш фазы: счётчик (маршрут, n, время начала розыгрыша, 1).
				const uint32_t shift = RngDraws(transit_key_, r, uint32_t(tm), 1).below(h);
				const uint64_t b = next_boundary(net, tm);
				if (tm + shift >= b) {
					tm = b;
					continue;
				}
				tm += shift;
				g.phased = true;
				continue;
			}
			all.push_back({ uint32_t(tm), r });
			uint64_t nxt = tm + h;
			uint64_t b = next_boundary(net, tm);
			while (nxt >= b) {
				const uint32_t h2 = net.route_headway(r, route_period_at(net, b));
				if (h2 == 0) {
					nxt = b;
					break;
				}
				nxt = std::max(b, tm + h2);
				b = next_boundary(net, b);
			}
			tm = nxt;
		}
		g.tm = uint32_t(std::min<uint64_t>(tm, 0xFFFFFFFFu));
	}
	std::sort(all.begin(), all.end());
	if (all.size() > numbers_) {
		return Status::error(StatusCode::limit_exceeded, "движение: рейсов в сутках больше предела номеров");
	}
	const bool presence = layout_.rides > 0;
	RideBlock unused;
	RideBlock &block = presence ? blocks_[day % layout_.ride_blocks] : unused;
	if (presence) {
		for (const Run &run : runs_) {
			if (run.active && run.day + layout_.ride_blocks <= day) {
				return Status::error(StatusCode::limit_exceeded, "движение: рейс не закончился до повторного использования его групп");
			}
		}
		block.day = day;
		block.first.clear();
		block.slot.clear();
		block.route.clear();
	}
	uint32_t next_group = 0;
	for (uint32_t number = 0; number < all.size(); ++number) {
		uint32_t slot;
		if (!free_runs_.empty()) {
			slot = free_runs_.back();
			free_runs_.pop_back();
		} else {
			slot = uint32_t(runs_.size());
			runs_.emplace_back();
		}
		Run &run = runs_[slot];
		run.route = all[number].second;
		run.day = day;
		run.number = number;
		run.depart = all[number].first;
		run.pos = 0;
		run.active = true;
		run.onboard.clear();
		run.wagon_riders.fill(0);
		if (presence) {
			run.first_group = layout_.first_ride(day) + next_group;
			block.first.push_back(next_group);
			block.slot.push_back(slot);
			block.route.push_back(run.route);
			next_group += fleet_.wagons[net.route_mode[run.route]];
		}
		if (options_.keep_runs) {
			run_list_.push_back(RunInfo{ day, number, run.route, run.depart });
		}
		++stats_.runs;
		run.next_time = run.depart;
		runs_due_->push(0, run.next_time, slot);
	}
	return Status::success();
}

void MobilitySim::run_event(Lane &lane, const StopEvent &event) {
	const RouteNetwork &net = *net_;
	const uint32_t slot = event.arg;
	Run &run = runs_[slot];
	// Вышедший мог сразу начать следующую поездку, пути которой нет в кеше. Тогда событие прерывается на
	// нём: остальные выходы и посадка ждут вставки пути, иначе он опоздал бы на этот же рейс.
	auto paused = [&](uint32_t id) {
		if (next_[id] != lane.now) {
			dispatch(lane, id);
			return false;
		}
		run.paused = id;
		run.paused_seq = lane.order_seq;
		StopEvent rest = event;
		rest.counted = true;
		lane.blocked.push_back(rest);
		return true;
	};
	if (run.paused != kRouteNone) {
		const uint32_t id = run.paused;
		run.paused = kRouteNone;
		lane.order_seq = run.paused_seq;
		next_[id] = kNoEvent;
		resume(lane, id);
		if (paused(id)) {
			return;
		}
	} else {
		++lane.stats.run_events;
	}
	const uint32_t r = run.route;
	const uint32_t k = net.route_first[r] + run.pos;
	const bool last = k + 1 >= net.route_first[r + 1];
	// Сначала выходят приехавшие (по возрастанию ID), затем садятся ждущие по порядку прихода.
	std::vector<Rider> &leaving = lane.leaving;
	leaving.clear();
	size_t keep = 0;
	for (const Rider &rider : run.onboard) {
		if (rider.alight == run.pos) {
			leaving.push_back(rider);
		} else {
			run.onboard[keep++] = rider;
		}
	}
	run.onboard.resize(keep);
	std::sort(leaving.begin(), leaving.end(), [](const Rider &a, const Rider &b) { return a.id < b.id; });
	for (size_t i = 0; i < leaving.size(); ++i) {
		if (i + 8 < leaving.size()) {
			const uint32_t ahead = leaving[i + 8].id;
			prefetch_line(&path_[ahead]);
			prefetch_line(&loc_[ahead]);
			prefetch_line(&kind_[ahead]);
			prefetch_line(&ride_ix_[ahead]);
			prefetch_line(&leg_[ahead]);
			prefetch_line(&next_[ahead]);
			prefetch_line(&ref_[ahead]);
			prefetch_line(pop_.plan_index + ahead);
		}
		const Rider rider = leaving[i];
		const uint32_t id = rider.id;
		if (options_.keep_intervals) {
			lane.intervals.push_back({ lane.order_key, lane.order_day, lane.order_seq++, PresenceInterval{ run.day, run.number, r, rider.wagon, id, rider.board_pos, run.pos,
					rider.board_t, lane.now } });
		}
		report(lane, id, run.first_group + rider.wagon, false);
		++lane.stats.intervals;
		ref_[id] = kRouteNone;
		record(lane, id, LogEvent::alight, run.day, run.number, rider.wagon);
		const uint32_t rides = cache_->ride_count(path_[id]);
		const uint32_t ix = ride_ix_[id];
		uint32_t walk_after = 0;
		if (ix + 1 < rides) {
			walk_after = cache_->rides(path_[id])[ix].walk_after_s;
		} else if (kind_[id] & kRerouted) {
			// Отход нового пути — от остановки выхода к цели (в плане его нет).
			walk_after = walk_time(id, net.stop_pos[net.pos_stop[k]], point(destination_endpoint(id)));
		} else {
			TripPlan plan;
			TripRequest request;
			plan_for(id, plan, request);
			walk_after = plan.egress_s;
		}
		ride_ix_[id] = uint8_t(ix + 1);
		walk(lane, id, walk_after, ix + 1 < rides ? kToStop : last_leg(id));
		if (paused(id)) {
			run.onboard.insert(run.onboard.end(), leaving.begin() + std::ptrdiff_t(i + 1), leaving.end());
			return;
		}
	}
	if (!last) {
		const uint32_t mode = net.route_mode[r];
		const uint32_t capacity = fleet_.capacity[mode];
		const uint32_t wagons = fleet_.wagons[mode];
		StopQueue &q = waiting_[k];
		size_t taken = 0;
		while (taken < q.size() && run.onboard.size() < capacity) {
			const size_t at = q.head + taken++;
			if (at + 8 < q.items.size()) {
				const uint32_t ahead = q.items[at + 8].id;
				prefetch_line(&moved_[ahead]);
				prefetch_line(&ref_[ahead]);
				prefetch_line(&next_[ahead]);
				prefetch_line(&loc_[ahead]);
			}
			const Waiting &w = q.items[at];
			const uint32_t id = w.id;
			// Вагон — розыгрыш по (житель, n, время посадки, 0).
			const uint32_t wagon = RngDraws(transit_key_, id, lane.now, 0).below(wagons);
			run.onboard.push_back(Rider{ id, lane.now, w.alight, uint8_t(wagon), uint8_t(run.pos) });
			report(lane, id, run.first_group + wagon, true);
			++run.wagon_riders[wagon];
			moved_[id] += lane.now - (w.limit - fleet_.max_wait_s);
			ref_[id] = slot;
			next_[id] = kNoEvent;
			set_loc(lane, id, Whereabouts::ride);
			record(lane, id, LogEvent::board, run.day, run.number, wagon);
			++lane.stats.boardings;
		}
		q.drop(taken);
		lane.stats.left_behind += q.size();
		lane.stats.max_onboard = std::max<uint64_t>(lane.stats.max_onboard, run.onboard.size());
		if (run.onboard.size() > capacity) {
			++lane.violations.capacity;
		}
		run.next_time = lane.now + net.pos_ride_s[k];
		++run.pos;
		if (run.next_time >= window_end_) {
			runs_due_->push(lane.index, run.next_time, slot);
		} else {
			StopEvent e;  // перегон короче минуты — та же группа остановок
			e.key = event_key(run.next_time, kOtherEntityBase + run.number);
			e.arg = slot;
			e.day = run.day;
			e.type = StopEvent::run;
			lane.late.push_back(e);
			std::push_heap(lane.late.begin(), lane.late.end(), std::greater<StopEvent>());
		}
	} else {
		if (!run.onboard.empty()) {
			++lane.violations.terminus;
		}
		for (uint32_t &n : run.wagon_riders) {
			lane.stats.groups += n > 0;
			lane.stats.max_group = std::max<uint64_t>(lane.stats.max_group, n);
			n = 0;
		}
		run.active = false;
		run.onboard.clear();
		run.onboard.shrink_to_fit();
		lane.free_runs.push_back(slot);
	}
}

// ---------- Группы присутствия (#113) ----------

uint32_t MobilitySim::standing_group(uint32_t id) const {
	const PresenceGroups &groups = options_.presence;
	if (groups.household == nullptr) {
		return kNoGroup;
	}
	switch (Whereabouts(loc_[id])) {
		case Whereabouts::home:
			return groups.household[id];
		case Whereabouts::place:
			return groups.collective[id] == kNoGroup ? kNoGroup : layout_.households + groups.collective[id];
		case Whereabouts::visit:
			return layout_.first_visit() + ref_[id];
		default:
			return kNoGroup;
	}
}

void MobilitySim::report(Lane &lane, uint32_t id, uint32_t group, bool enter) {
	if (observer_ != nullptr && group != kNoGroup) {
		lane.presence.push_back(PresenceEvent::make(lane.now, id, group, enter));
	}
}

void MobilitySim::standing_groups(uint32_t first, uint32_t count, uint32_t *out) const {
	for (uint32_t i = 0; i < count; ++i) {
		out[i] = standing_group(first + i);
	}
}

uint32_t MobilitySim::present_group(uint32_t id) const {
	if (loc_[id] != uint8_t(Whereabouts::ride) || layout_.rides == 0) {
		return standing_group(id);
	}
	const Run &run = runs_[ref_[id]];
	for (const Rider &rider : run.onboard) {
		if (rider.id == id) {
			return run.first_group + rider.wagon;
		}
	}
	return kNoGroup;
}

void MobilitySim::riders(size_t carrier, std::vector<PresentRider> &out) const {
	out.clear();
	const Run &run = runs_[carrier];
	for (const Rider &rider : run.onboard) {
		out.push_back({ rider.id, run.first_group + rider.wagon });
	}
}

PresencePlace MobilitySim::describe(uint32_t group) const {
	PresencePlace out;
	out.kind = layout_.kind(group);
	switch (out.kind) {
		case PresenceKind::household:
			out.a = group;
			break;
		case PresenceKind::collective:
			out.a = group - layout_.households;
			break;
		case PresenceKind::visit:
			out.a = group - layout_.first_visit();
			break;
		default: {
			const uint32_t in_rides = group - layout_.first_ride(0);
			const RideBlock &block = blocks_[in_rides / layout_.rides];
			const uint32_t at = in_rides % layout_.rides;
			out.a = block.day;
			out.b = uint32_t(std::upper_bound(block.first.begin(), block.first.end(), at) - block.first.begin()) - 1;
			out.c = at - block.first[out.b];
			out.route = block.route[out.b];
			break;
		}
	}
	return out;
}

bool MobilitySim::members(uint32_t group, std::vector<uint32_t> &out) const {
	out.clear();
	const PresenceGroups &groups = options_.presence;
	const PresencePlace place = describe(group);
	auto add = [&](uint32_t id) {
		if (standing_group(id) == group) {
			out.push_back(id);
		}
	};
	switch (place.kind) {
		case PresenceKind::household:
			for (uint32_t id = groups.household_first[place.a]; id < groups.household_first[place.a + 1]; ++id) {
				add(id);
			}
			return true;
		case PresenceKind::collective:
			for (uint32_t i = groups.collective_first[place.a]; i < groups.collective_first[place.a + 1]; ++i) {
				add(groups.collective_members[i]);
			}
			return true;
		case PresenceKind::visit:
			return false;
		default: {
			const Run &run = runs_[blocks_[place.a % layout_.ride_blocks].slot[place.b]];
			if (run.active && run.day == place.a && run.number == place.b) {
				for (const Rider &rider : run.onboard) {
					if (rider.wagon == place.c) {
						out.push_back(rider.id);
					}
				}
			}
			return true;
		}
	}
}

// ---------- Снимки ----------

Location MobilitySim::location(uint32_t id) const {
	Location out;
	out.where = Whereabouts(loc_[id]);
	switch (out.where) {
		case Whereabouts::home:
			out.a = pop_.home[id];
			break;
		case Whereabouts::place:
			out.a = pop_.place[id];
			break;
		case Whereabouts::outside:
			out.a = pop_.place[id] - net_->buildings;
			break;
		case Whereabouts::visit:
		case Whereabouts::hospital:
			out.a = ref_[id];
			break;
		case Whereabouts::wait:
			out.a = net_->pos_route[ref_[id]];
			out.b = net_->pos_index[ref_[id]];
			out.c = next_[id];
			break;
		case Whereabouts::post:
			out.a = cordon_trip(id)->post[stage(id)];
			out.c = next_[id];
			break;
		case Whereabouts::ride: {
			const Run &run = runs_[ref_[id]];
			out.a = run.day;
			out.b = run.number;
			out.c = kRouteNone;
			for (const Rider &rider : run.onboard) {
				if (rider.id == id) {
					out.c = rider.wagon;
				}
			}
			break;
		}
		default:
			out.a = next_[id];
			break;
	}
	return out;
}

uint32_t MobilitySim::trip_endpoint(uint32_t id, bool origin) const {
	switch (kind(id)) {
		case TripKind::outbound:
			return origin ? pop_.home[id] : pop_.place[id];
		case TripKind::back:
			return origin ? pop_.place[id] : pop_.home[id];
		case TripKind::visit:
			return origin ? pop_.home[id] : ref_[id];  // посещения пешком: ref_ — здание
		case TripKind::visit_back: {
			const VisitBack *cut = visit_back(id);
			return !origin ? pop_.home[id] : cut != nullptr ? cut->building : ref_[id];
		}
		case TripKind::clinic:
			return origin ? pop_.home[id] : errand(id).building;
		case TripKind::clinic_back:
			return origin ? errand(id).building : pop_.home[id];
		default:
			return origin ? ref_[id] : pop_.home[id];
	}
}

Anchor MobilitySim::anchor(uint32_t id) const {
	Anchor out;
	switch (Whereabouts(loc_[id])) {
		case Whereabouts::home:
			out.index = pop_.home[id];
			break;
		case Whereabouts::place:
		case Whereabouts::outside:
			out.index = pop_.place[id];
			break;
		case Whereabouts::visit:
		case Whereabouts::hospital:
			out.index = ref_[id];
			break;
		case Whereabouts::wait:
			out.stop = true;
			out.index = net_->pos_stop[ref_[id]];
			break;
		case Whereabouts::ride: {
			const Run &run = runs_[ref_[id]];
			out.stop = true;
			out.index = net_->pos_stop[net_->route_first[run.route] + run.pos];
			break;
		}
		case Whereabouts::post:
			out.index = pop_.cordons->post_code(cordon_trip(id)->post[stage(id)], false);
			break;
		case Whereabouts::walk:
			if (leg_[id] == kToStop && ride_ix_[id] > 0 && path_[id] != kRouteNone && ride_ix_[id] < cache_->ride_count(path_[id])) {
				const TransitRide ride = cache_->rides(path_[id])[ride_ix_[id]];
				out.stop = true;
				out.index = net_->pos_stop[net_->route_first[ride.route] + ride.board];
			} else {
				TripPlan plan;
				TripRequest request;
				plan_for(id, plan, request);
				out.index = leg_[id] != kToStop && path_[id] != kRouteNone ? request.to : request.from;
			}
			break;
		case Whereabouts::car: {
			TripPlan plan;
			TripRequest request;
			plan_for(id, plan, request);
			out.index = request.from;
			break;
		}
		default:  // возвращение после отмены
			out.index = trip_endpoint(id, true);
			break;
	}
	return out;
}

// Откуда возвращается после отмены: остановка очереди или пост.
Anchor MobilitySim::returns_from(uint32_t id) const {
	const uint32_t at = ref_[id];
	return (at & kAtPost) != 0 ? Anchor{ false, pop_.cordons->post_code(at & ~kAtPost, false) } : Anchor{ true, net_->pos_stop[at] };
}

Placement MobilitySim::placement(uint32_t id) const {
	Placement out;
	const RouteNetwork &net = *net_;
	auto endpoint = [](uint32_t index) { return Anchor{ false, index }; };
	auto stop_at = [&](uint32_t route, uint32_t index) { return Anchor{ true, net.pos_stop[net.route_first[route] + index] }; };
	auto point = [&](const Anchor &a) -> const RoutePoint & { return a.stop ? net.stop_pos[a.index] : this->point(a.index); };
	auto walk_s = [&](const Anchor &a, const Anchor &b) { return walk_time(id, point(a), point(b)); };
	// Доля участка [end − duration, end] на now_.
	auto along = [&](uint32_t end, uint32_t duration) {
		if (duration == 0 || end <= now_) {
			return 1.0f;
		}
		const uint32_t left = end - now_;
		return left >= duration ? 0.0f : float(double(duration - left) / double(duration));
	};
	const bool rerouted = kind_[id] & kRerouted;
	switch (Whereabouts(loc_[id])) {
		case Whereabouts::ride: {
			const Run &run = runs_[ref_[id]];
			const uint32_t k = net.route_first[run.route] + run.pos;  // следующая позиция рейса
			out.from = Anchor{ true, net.pos_stop[k - 1] };
			out.to = Anchor{ true, net.pos_stop[k] };
			out.along = along(run.next_time, net.pos_ride_s[k - 1]);
			return out;
		}
		case Whereabouts::walk: {
			const uint32_t end = next_[id];
			const uint32_t ix = ride_ix_[id];
			const TransitRide *rides = path_[id] != kRouteNone ? cache_->rides(path_[id]) : nullptr;
			TripPlan plan;
			TripRequest request;
			plan_for(id, plan, request);
			uint32_t duration = 0;
			if (leg_[id] == kToStop && rides != nullptr) {
				out.to = stop_at(rides[ix].route, rides[ix].board);
				if (ix > 0) {  // пересадка
					out.from = stop_at(rides[ix - 1].route, rides[ix - 1].alight);
					duration = rides[ix - 1].walk_after_s;
				} else if (rerouted) {  // подход нового пути от остановки ожидания
					out.from = Anchor{ true, net.pos_stop[ref_[id]] };
					duration = walk_s(out.from, out.to);
				} else {
					out.from = endpoint(request.from);
					duration = plan.access_s;
				}
			} else if (leg_[id] != kToStop && rides != nullptr && ix > 0) {  // от остановки выхода к цели
				out.from = stop_at(rides[ix - 1].route, rides[ix - 1].alight);
				out.to = endpoint(request.to);
				duration = rerouted ? walk_s(out.from, out.to) : plan.egress_s;
			} else if (leg_[id] != kToStop && rides == nullptr) {  // вся поездка пешком
				out.to = endpoint(request.to);
				out.from = rerouted ? Anchor{ true, net.pos_stop[ref_[id]] } : endpoint(request.from);
				duration = rerouted ? walk_s(out.from, out.to) : plan.time_s;
			} else {
				out.from = out.to = anchor(id);
				return out;
			}
			out.along = along(end, duration);
			return out;
		}
		case Whereabouts::car: {
			TripPlan plan;
			TripRequest request;
			plan_for(id, plan, request);
			out.from = endpoint(request.from);
			out.to = endpoint(request.to);
			out.along = along(next_[id], plan.time_s);
			return out;
		}
		case Whereabouts::back: {
			// Возвращение длится столько, сколько житель был в пути без ожидания: moved_ — начало поездки
			// плюс ожидание, конец = отмена + (отмена − moved_), отсюда отмена = (конец + moved_) / 2.
			const uint32_t end = next_[id];
			out.from = returns_from(id);
			out.to = endpoint(trip_endpoint(id, true));
			const uint32_t start = uint32_t((uint64_t(end) + moved_[id]) / 2);
			out.along = along(end, end - start);
			return out;
		}
		default:
			out.from = out.to = anchor(id);
			return out;
	}
}

uint32_t MobilitySim::current_route(uint32_t id) const {
	switch (Whereabouts(loc_[id])) {
		case Whereabouts::wait:
			return net_->pos_route[ref_[id]];
		case Whereabouts::ride:
			return runs_[ref_[id]].route;
		default:
			return kRouteNone;
	}
}

Status MobilitySim::trip_route(uint32_t id, RouteWorkspace &ws, TripRoute &out) const {
	out = TripRoute();
	if (net_ == nullptr || id >= pop_.persons) {
		return Status::error(StatusCode::invalid_argument, "маршрут: нет жителя");
	}
	const Whereabouts w = Whereabouts(loc_[id]);
	out.current = moving(id);
	if (!out.current) {
		out.depart = next_[id];
		if (out.depart == kNoEvent) {
			return Status::success();  // поездок больше нет
		}
	}
	TripPlan plan;
	TripRequest request;
	whole_plan(id, plan, request);
	out.kind = kind(id);
	out.from = request.from;
	out.to = request.to;
	if (w == Whereabouts::back) {
		// Как положение в снимке: от остановки ожидания или поста к началу поездки, столько, сколько ехал без ожидания.
		const uint32_t end = next_[id];
		const uint32_t start = uint32_t((uint64_t(end) + moved_[id]) / 2);
		const Anchor from = returns_from(id);
		out.returning = true;
		out.mode = TripMode::walk;
		out.to = trip_endpoint(id, true);
		walk_leg(out.geometry, from.stop ? net_->stop_pos[from.index] : point(from.index), net_->endpoint_pos[out.to], end - start);
		return Status::success();
	}
	out.mode = plan.mode;
	if (plan.mode == TripMode::cordon) {
		return cordon_route(id, ws, pop_.cordons->trip(plan_regime(id), plan), request, out);
	}
	return leg_route(id, ws, plan, request, out.current, out);
}

// Поездка через посты: участки подряд; у текущего — его новый путь после ожидания, если он был.
Status MobilitySim::cordon_route(uint32_t id, RouteWorkspace &ws, const CordonTrip &trip, const TripRequest &whole, TripRoute &out) const {
	const TripPlanner &planner = pop_.cordons->planner(plan_regime(id));
	const RouteNetwork &net = planner.network();
	auto parking = [&](uint32_t code) { return net.endpoint_parking[code] ? net.params.parking_s : 0; };
	bool inside = net.side(net.endpoint_pos[whole.from]) != kRouteNone;
	uint32_t node = net.endpoint_depart[whole.from], extra = parking(whole.from);
	for (uint32_t i = 0; i < trip.legs; ++i) {
		const TripRequest &request = trip.request[i];
		uint32_t end = net.endpoint_arrive[whole.to], next = kRouteNone, half = parking(whole.to), rest = 0;
		if (i + 1u < trip.legs) {
			const PostSite &site = pop_.cordons->posts()[trip.post[i]].site;
			end = inside ? site.inner : site.outer;
			next = inside ? site.outer : site.inner;
			half = site.edge_s / 2;
			rest = site.edge_s - half;
			inside = !inside;
		}
		const Status st = trip.leg[i].mode == TripMode::car
				? planner.expand_car(ws, point(request.from), point(request.to), node, end, extra + half, trip.leg[i].time_s, out.geometry)
				: leg_route(id, ws, trip.leg[i], request, out.current && stage(id) == i, out);
		if (!st.ok()) {
			return st;
		}
		node = next;
		extra = rest;
	}
	return Status::success();
}

// Поездка или её участок между постами; пути добавляются к out.geometry.
Status MobilitySim::leg_route(uint32_t id, RouteWorkspace &ws, const TripPlan &plan, const TripRequest &request, bool moving_now,
		TripRoute &out) const {
	const RouteNetwork &net = *net_;
	TripGeometry g;
	Status st = Status::success();
	if (moving_now && (kind_[id] & kRerouted)) {
		out.rerouted = true;
		const bool whole = out.mode != TripMode::cordon;
		const RoutePoint &to = point(request.to);
		if (path_[id] == kRouteNone) {
			// Новый путь пешком: от остановки ожидания к цели (ref_ — позиция очереди), как и положение в
			// снимке — и после уже проеханного рейса (ride_ix_ > 0 на пересадке).
			out.mode = whole ? TripMode::walk : out.mode;
			const RoutePoint &a = net.stop_pos[net.pos_stop[ref_[id]]];
			walk_leg(g, a, to, walk_time(id, a, to));
		} else {
			// Остановка ожидания известна, пока житель идёт от неё к первой посадке нового пути (ref_ —
			// позиция очереди); дальше путь — с начальной остановки нового пути.
			const bool from_wait = loc_[id] == uint8_t(Whereabouts::walk) && ride_ix_[id] == 0;
			const TransitPath path = cache_->path(path_[id]);
			const RoutePoint &first = net.stop_pos[path.start_stop];
			const RoutePoint &a = from_wait ? net.stop_pos[net.pos_stop[ref_[id]]] : first;
			uint32_t egress = 0;
			if (!path.rides.empty()) {
				const TransitRide &last = path.rides.back();
				egress = walk_time(id, net.stop_pos[net.pos_stop[net.route_first[last.route] + last.alight]], to);
			}
			out.mode = whole ? TripMode::transit : out.mode;
			planner_->expand_transit(a, to, path, walk_time(id, a, first), egress, uint8_t(route_period_at(net, now_)), g);
		}
	} else {
		if (plan.mode == TripMode::walk) {
			walk_leg(g, point(request.from), point(request.to), plan.time_s);
		} else if (plan.mode == TripMode::transit) {
			st = planner_of(plan).expand(ws, request, plan, *cache_, g);  // сеть, по которой построен путь
		} else {
			const uint8_t regime = plan_regime(id);
			st = (regime == 0 ? *planner_ : pop_.cordons->planner(regime)).expand(ws, request, plan, *cache_, g);
			if (!st.ok() && regime != 0) {  // домой по прежнему пути без контроля
				st = planner_->expand(ws, request, plan, *cache_, g);
			}
		}
	}
	const uint32_t offset = uint32_t(out.geometry.points.size());
	for (TripLeg &leg : g.legs) {
		leg.first += offset;
	}
	out.geometry.points.insert(out.geometry.points.end(), g.points.begin(), g.points.end());
	out.geometry.legs.insert(out.geometry.legs.end(), g.legs.begin(), g.legs.end());
	out.geometry.car_arcs.insert(out.geometry.car_arcs.end(), g.car_arcs.begin(), g.car_arcs.end());
	out.geometry.time_s += g.time_s;
	return st;
}

std::vector<ActiveRun> MobilitySim::active_runs() const {
	std::vector<ActiveRun> out;
	for (const Run &run : runs_) {
		if (!run.active || run.onboard.empty()) {
			continue;
		}
		ActiveRun a;
		a.run = RunInfo{ run.day, run.number, run.route, run.depart };
		a.next_pos = run.pos;
		for (const Rider &rider : run.onboard) {
			a.riders.push_back(rider.id);
		}
		out.push_back(std::move(a));
	}
	std::sort(out.begin(), out.end(), [](const ActiveRun &a, const ActiveRun &b) {
		return a.run.day != b.run.day ? a.run.day < b.run.day : a.run.number < b.run.number;
	});
	return out;
}

std::vector<WaitingQueue> MobilitySim::queues() const {
	std::vector<WaitingQueue> out;
	for (uint32_t k = 0; k < waiting_.size(); ++k) {
		if (waiting_[k].size() > 0) {
			WaitingQueue w{ net_->pos_route[k], net_->pos_index[k], {} };
			for (size_t i = waiting_[k].head; i < waiting_[k].items.size(); ++i) {
				w.ids.push_back(waiting_[k].items[i].id);
			}
			out.push_back(std::move(w));
		}
	}
	return out;
}

uint64_t MobilitySim::violation_count() const {
	return violations_.schedule + violations_.terminus + violations_.capacity + violations_.state + violations_.path;
}

bool MobilitySim::conserved() const {
	uint64_t total = 0;
	for (int w = 0; w < kWhereabouts; ++w) {
		total += counts_[w];
	}
	return total == pop_.persons;
}

uint64_t MobilitySim::memory_bytes() const {
	uint64_t bytes = uint64_t(pop_.persons) * (4 * sizeof(uint8_t) + 3 * sizeof(uint32_t)) + event_bytes();
	for (const Run &run : runs_) {
		bytes += sizeof(Run) + run.onboard.capacity() * sizeof(Rider);
	}
	for (const auto &q : waiting_) {
		bytes += sizeof(q) + q.items.capacity() * sizeof(Waiting);
	}
	for (uint32_t c = 0; c < cluster_count_; ++c) {
		bytes += sizeof(Cluster) + clusters_[c].inbox.capacity() * sizeof(StopEvent);
	}
	bytes += errands_.capacity() * sizeof(ActiveErrand) + in_hospital_.size() * 6 * sizeof(void *) + visit_backs_.capacity() * sizeof(VisitBack) + regime_.bytes();
	for (const PostQueue &q : posts_) {
		bytes += sizeof(q) + q.waiting.capacity() * sizeof(PostEntry) + q.limits.capacity() * sizeof(q.limits[0]);
	}
	for (const auto &minute : replaced_) {
		bytes += sizeof(minute) + 4 * sizeof(void *) + minute.second.capacity() * sizeof(uint32_t);
	}
	for (const KeptTree &t : trees_) {
		bytes += sizeof(KeptTree) + t.tree->memory_bytes();
	}
	bytes += gen_.capacity() * sizeof(RouteGen) + free_runs_.capacity() * sizeof(uint32_t);
	for (const Journal &j : journals_) {
		bytes += sizeof(Journal) + j.ring.capacity() * sizeof(LogRecord);
	}
	return bytes;
}

uint64_t MobilitySim::event_bytes() const {
	uint64_t bytes = next_.bytes();
	for (const MinuteWheel *wheel : { residents_due_.get(), runs_due_.get(), checks_due_.get() }) {
		bytes += wheel != nullptr ? wheel->memory_bytes() : 0;
	}
	for (const std::vector<uint32_t> &due : due_) {
		bytes += due.capacity() * sizeof(uint32_t);
	}
	return bytes;
}

uint64_t MobilitySim::event_hash() const {
	std::vector<uint32_t> numbers(numbers_, kNoEvent);
	for (const Run &run : runs_) {
		if (run.active) {
			numbers[run.number] = std::min(numbers[run.number], run.next_time);
		}
	}
	uint64_t h = 0xcbf29ce484222325ull;
	const auto fnv = [&h](uint64_t word) {
		h ^= word;
		h *= 0x100000001b3ull;
	};
	fnv(pop_.persons);
	for (size_t id = 0; id < pop_.persons; ++id) {
		fnv(next_[id]);
	}
	fnv(numbers.size());
	for (uint32_t t : numbers) {
		fnv(t);
	}
	fnv(any_event_ ? last_key_ : ~uint64_t(0));
	return h;
}

uint64_t MobilitySim::state_hash() const {
	uint64_t h = 0x6D6F62696C697479ull;
	for (size_t id = 0; id < pop_.persons; ++id) {
		const Location l = location(uint32_t(id));
		h = mix(h, uint64_t(l.where) << 56 ^ uint64_t(l.a) << 24 ^ l.b);
		h = mix(h, uint64_t(l.c) << 32 | next_[id]);
	}
	for (const ActiveRun &a : active_runs()) {
		h = mix(h, uint64_t(a.run.day) << 32 | a.run.number);
		h = mix(h, a.next_pos);
		for (uint32_t id : a.riders) {
			h = mix(h, id);
		}
	}
	for (const WaitingQueue &q : queues()) {
		h = mix(h, uint64_t(q.route) << 32 | q.pos);
		for (uint32_t id : q.ids) {
			h = mix(h, id);
		}
	}
	for (uint32_t g = 0; g < posts_.size(); ++g) {
		const PostQueue &q = posts_[g];
		h = mix(h, uint64_t(g) << 32 | q.wake);
		h = mix(h, q.busy ? q.serving.id : kRouteNone);
		for (const PostEntry &e : q.waiting) {
			h = mix(h, uint64_t(e.since) << 32 | e.id);
		}
	}
	return mix(h, now_);
}

} // namespace mesim
