// Тесты движения ядра (#43): на сценах эталона #39 (tests/scenarios/mobility_*) рейсы, контрольные
// состояния, интервалы присутствия и журнал ядра совпадают с expected.json; нарезка продвижения,
// обратный порядок регистрации, часы сессии с интервалами и маленький кеш путей не меняют результат;
// численность сходится на каждом шаге, вместимость не превышена, никто не в двух местах сразу;
// часы сессии с интервалами 5, 10 и 15 минут дают тот же журнал, независимая вторая копия города в
// том же прогоне не меняет событий первой, сцены покрывают переполнение, отмену, новый путь,
// пересадку, возвращение и внешнее состояние (#48).
// Шаблоны расписаний и посещения — schedule_tests.cpp.
// Запуск: mesim_mobility_tests <каталог tests/scenarios>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "json.h"
#include "mesim/mobility.h"
#include "mesim/session_trips.h"
#include "mesim/sim_clock.h"
#include "mesim/trip_planner.h"
#include "placement_check.h"
#include "scene_loader.h"

using namespace mesim;
using namespace mesim::scene_test;
using mesim::placement_test::PlacementCheck;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                   \
	do {                                                                                   \
		++g_checks;                                                                        \
		if (!(condition)) {                                                                \
			++g_failures;                                                                  \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);      \
		}                                                                                  \
	} while (0)

// ---------- Канонический JSON: ключи объектов по порядку, без пробелов ----------

void canonical(const json::Value &v, std::string &out) {
	switch (v.kind) {
		case json::Kind::null:
			out += "null";
			break;
		case json::Kind::boolean:
			out += v.boolean ? "true" : "false";
			break;
		case json::Kind::integer:
			out += std::to_string(inum(&v));
			break;
		case json::Kind::real: {
			char buf[64];
			std::snprintf(buf, sizeof buf, "%.17g", v.real);
			out += buf;
			break;
		}
		case json::Kind::string:
			out += '"' + v.string + '"';
			break;
		case json::Kind::array:
			out += '[';
			for (size_t i = 0; i < v.items.size(); ++i) {
				if (i > 0) {
					out += ',';
				}
				canonical(v.items[i], out);
			}
			out += ']';
			break;
		case json::Kind::object: {
			std::vector<const std::pair<std::string, json::Value> *> m;
			for (const auto &kv : v.members) {
				m.push_back(&kv);
			}
			std::sort(m.begin(), m.end(), [](auto *a, auto *b) { return a->first < b->first; });
			out += '{';
			for (size_t i = 0; i < m.size(); ++i) {
				if (i > 0) {
					out += ',';
				}
				out += '"' + m[i]->first + "\":";
				canonical(m[i]->second, out);
			}
			out += '}';
			break;
		}
	}
}

std::string canonical_of(const json::Value *v) {
	std::string out;
	if (v != nullptr) {
		canonical(*v, out);
	}
	return out;
}

std::string q(const char *s) {
	return std::string("\"") + s + "\"";
}

std::string num(uint64_t x) {
	return std::to_string(x);
}

// ---------- Прогон сцены ----------

struct Output {
	std::vector<std::string> checkpoints;  // канонический JSON каждого снимка
	std::vector<std::string> log;
	std::vector<std::string> intervals;
	std::vector<std::string> runs;
	uint64_t violations = 0;
	bool conserved = true;
	std::vector<uint64_t> hashes;
};

std::string location_json(const Location &l) {
	const std::string kind = q(whereabouts_name(l.where));
	switch (l.where) {
		case Whereabouts::wait:
		case Whereabouts::ride:
			return "[" + kind + "," + num(l.a) + "," + num(l.b) + "," + num(l.c) + "]";
		default:
			return "[" + kind + "," + num(l.a) + "]";
	}
}

// Снимок в каноническом виде эталона (ключи по алфавиту, итоги — восемь видов эталона).
std::string snapshot_json(const MobilitySim &sim) {
	std::string counts = "{";
	const Whereabouts kinds[] = { Whereabouts::car, Whereabouts::home, Whereabouts::outside, Whereabouts::place,
		Whereabouts::back, Whereabouts::ride, Whereabouts::wait, Whereabouts::walk };
	std::vector<std::pair<std::string, uint64_t>> c;
	for (Whereabouts w : kinds) {
		c.push_back({ whereabouts_name(w), sim.counts()[size_t(w)] });
	}
	std::sort(c.begin(), c.end());
	for (size_t i = 0; i < c.size(); ++i) {
		counts += (i ? "," : "") + q(c[i].first.c_str()) + ":" + num(c[i].second);
	}
	counts += "}";
	std::string queues = "[";
	bool first = true;
	for (const WaitingQueue &w : sim.queues()) {
		queues += std::string(first ? "" : ",") + "[" + num(w.route) + "," + num(w.pos) + ",[";
		for (size_t i = 0; i < w.ids.size(); ++i) {
			queues += (i ? "," : "") + num(w.ids[i]);
		}
		queues += "]]";
		first = false;
	}
	queues += "]";
	std::string residents = "[";
	for (uint32_t id = 0; id < sim.persons(); ++id) {
		residents += (id ? "," : "") + location_json(sim.location(id));
	}
	residents += "]";
	std::string runs = "[";
	first = true;
	for (const ActiveRun &a : sim.active_runs()) {
		runs += std::string(first ? "" : ",") + "[" + num(a.run.day) + "," + num(a.run.number) + "," + num(a.run.route) +
				"," + num(a.next_pos) + ",[";
		for (size_t i = 0; i < a.riders.size(); ++i) {
			runs += (i ? "," : "") + num(a.riders[i]);
		}
		runs += "]]";
		first = false;
	}
	runs += "]";
	return "{\"counts\":" + counts + ",\"queues\":" + queues + ",\"residents\":" + residents + ",\"runs\":" + runs +
			",\"t\":" + num(sim.now()) + "}";
}

std::string log_json(const Scene &s, const LogRecord &r) {
	std::string out = "[" + num(r.time) + "," + num(r.id) + ",";
	switch (r.event) {
		case LogEvent::depart:
			return out + q("depart") + "," + q(trip_mode_name(TripMode(r.a))) + "," + num(r.b) + "]";
		case LogEvent::queue:
			return out + q("queue") + "," + num(r.a) + "," + num(r.b) + "]";
		case LogEvent::board:
			return out + q("board") + "," + num(r.a) + "," + num(r.b) + "," + num(r.c) + "]";
		case LogEvent::alight:
			return out + q("alight") + "," + num(r.a) + "," + num(r.b) + "," + num(r.c) + "]";
		case LogEvent::arrive:
			return out + q("arrive") + "," + q(whereabouts_name(Whereabouts(r.a))) + "]";
		case LogEvent::cancel:
			return out + q("cancel") + "," + num(r.a) + "," + num(r.b) + "]";
		case LogEvent::returned:
			return out + q("returned") + "]";
		case LogEvent::reroute:
			if (TripMode(r.a) == TripMode::transit) {
				return out + q("reroute") + "," + q(trip_mode_name(TripMode(r.a))) + "," + num(r.b) + "," + num(r.c) + "]";
			}
			return out + q("reroute") + "," + q(trip_mode_name(TripMode(r.a))) + "]";
		case LogEvent::hospital:
			return out + q("hospital") + "]";
		case LogEvent::discharged:
			return out + q("discharged") + "]";
		default:  // кордонов в этих сценах нет
			break;
	}
	(void)s;
	return out + "]";
}

struct Prepared {
	Scene scene;
	TripPlanner planner;
	std::vector<TripPlan> plans;
	std::vector<uint32_t> home, place, plan_index, arrive_by, leave_at;
	std::vector<uint8_t> car;
	MobilityPopulation pop;
};

bool prepare(const std::string &path, Prepared &p) {
	if (!load_scene(path, p.scene)) {
		return false;
	}
	if (!p.planner.build(p.scene.net).ok()) {
		return false;
	}
	std::vector<uint32_t> owner;
	const std::vector<TripRequest> req = scene_requests(p.scene, owner);
	PathCache cache;
	PlanStats stats;
	// Как в сессии: интервалы по спросу (если включены в сцене); итераций учёта загрузки в эталоне нет.
	CrowdingParams crowding;
	crowding.iterations = 0;
	CrowdingReport report;
	if (!plan_with_crowding(p.scene.net, p.planner, req, p.plans, cache, p.scene.fleet, crowding, PlanOptions(), report,
				stats).ok()) {
		return false;
	}
	const size_t n = p.scene.residents.size();
	p.plan_index.assign(n, kRouteNone);
	for (size_t k = 0; k < owner.size(); k += 2) {
		p.plan_index[owner[k]] = uint32_t(k);
	}
	for (const Resident &r : p.scene.residents) {
		p.home.push_back(r.home);
		p.place.push_back(r.place);
		p.car.push_back(r.car ? 1 : 0);
		p.arrive_by.push_back(r.arrive_by);
		p.leave_at.push_back(r.leave_at);
	}
	p.pop.persons = n;
	p.pop.home = p.home.data();
	p.pop.place = p.place.data();
	p.pop.car = p.car.data();
	p.pop.plan_index = p.plan_index.data();
	p.pop.plans = p.plans.data();
	p.pop.plan_count = p.plans.size();
	return true;
}

struct RunMode {
	uint32_t step = 0;            // 0 — сразу до контрольного времени, иначе порциями
	bool reverse_init = false;
	uint64_t cache_limit = uint64_t(256) << 20;
	uint32_t reroute_window = 300;  // окно новых путей (#44): от него и числа потоков выход не зависит
	unsigned threads = 0;
	uint32_t chunk = 0;  // порция работы потоков; 0 — обычная
};

Output run_scene(const Prepared &p, const RunMode &mode) {
	Output out;
	PathCache cache(mode.cache_limit);
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
	MobilityOptions options;
	options.horizon = p.scene.duration;
	options.log_all = true;
	options.keep_intervals = true;
	options.keep_runs = true;
	options.reverse_init = mode.reverse_init;
	options.journal_ids = { 2, 13 };
	options.reroute_window_s = mode.reroute_window;
	options.threads = mode.threads;
	if (mode.chunk > 0) {
		options.resident_chunk = options.cluster_chunk = mode.chunk;
	}
	MobilitySim sim;
	const Status st = sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options);
	CHECK(st.ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return out;
	}
	std::vector<uint32_t> targets = p.scene.checkpoints;
	targets.push_back(p.scene.duration);
	for (size_t i = 0; i < targets.size(); ++i) {
		while (sim.now() < targets[i]) {
			const uint32_t to = mode.step == 0 ? targets[i] : std::min(targets[i], sim.now() + mode.step);
			CHECK(sim.advance_to(to).ok());
			out.conserved = out.conserved && sim.conserved();
		}
		if (i < p.scene.checkpoints.size()) {
			out.checkpoints.push_back(snapshot_json(sim));
			out.hashes.push_back(sim.state_hash());
		}
	}
	for (const LogRecord &r : sim.log()) {
		out.log.push_back(log_json(p.scene, r));
	}
	std::vector<PresenceInterval> iv = sim.intervals();
	auto key = [](const PresenceInterval &x) {
		return std::array<uint32_t, 9>{ x.day, x.number, x.route, x.wagon, x.id, x.board_pos, x.alight_pos, x.board_t,
			x.alight_t };
	};
	std::sort(iv.begin(), iv.end(), [&](const PresenceInterval &a, const PresenceInterval &b) { return key(a) < key(b); });
	for (const PresenceInterval &x : iv) {
		std::string s = "[";
		const auto k = key(x);
		for (size_t i = 0; i < k.size(); ++i) {
			s += (i ? "," : "") + num(k[i]);
		}
		out.intervals.push_back(s + "]");
	}
	for (const RunInfo &r : sim.runs()) {
		out.runs.push_back("[" + num(r.day) + "," + num(r.number) + "," + num(r.route) + "," + num(r.depart) + "]");
	}
	out.violations = sim.violation_count();
	// Журнал выбранного жителя — его записи полного журнала.
	for (uint32_t id : { 2u, 13u }) {
		std::vector<std::string> mine, all;
		for (const LogRecord &r : sim.journal(id)) {
			mine.push_back(log_json(p.scene, r));
		}
		for (const LogRecord &r : sim.log()) {
			if (r.id == id) {
				all.push_back(log_json(p.scene, r));
			}
		}
		CHECK(mine == all);
	}
	return out;
}

// Канонические строки массива expected.json.
std::vector<std::string> expected_items(const json::Value &expected, const char *key) {
	std::vector<std::string> out;
	const json::Value *v = expected.get(key);
	if (v != nullptr) {
		for (const json::Value &item : v->items) {
			out.push_back(canonical_of(&item));
		}
	}
	return out;
}

// Мои строки в канонический вид: разбор и обратная запись.
std::vector<std::string> canonicalize(const std::vector<std::string> &items) {
	std::vector<std::string> out;
	for (const std::string &s : items) {
		json::Value v;
		std::string error;
		if (!json::parse(s.data(), s.size(), v, error)) {
			out.push_back("<не JSON: " + s + ">");
		} else {
			out.push_back(canonical_of(&v));
		}
	}
	return out;
}

bool same_items(const char *what, const std::vector<std::string> &got, const std::vector<std::string> &want) {
	if (got == want) {
		return true;
	}
	std::fprintf(stderr, "%s: %zu записей, ожидалось %zu\n", what, got.size(), want.size());
	for (size_t i = 0; i < std::max(got.size(), want.size()); ++i) {
		const std::string a = i < got.size() ? got[i] : "<нет>";
		const std::string b = i < want.size() ? want[i] : "<нет>";
		if (a != b) {
			std::fprintf(stderr, "  [%zu] ядро:   %s\n  [%zu] эталон: %s\n", i, a.substr(0, 600).c_str(), i,
					b.substr(0, 600).c_str());
			break;
		}
	}
	return false;
}

void test_scene(const std::string &dir, const std::string &name) {
	Prepared p;
	CHECK(prepare(dir + "/" + name + "/scene.json", p));
	json::Value expected;
	CHECK(read_json(dir + "/" + name + "/expected.json", expected));
	if (g_failures > 0) {
		return;
	}
	const Output out = run_scene(p, RunMode());
	CHECK(same_items((name + " runs").c_str(), canonicalize(out.runs), expected_items(expected, "runs")));
	CHECK(same_items((name + " checkpoints").c_str(), canonicalize(out.checkpoints), expected_items(expected, "checkpoints")));
	CHECK(same_items((name + " intervals").c_str(), canonicalize(out.intervals), expected_items(expected, "intervals")));
	CHECK(same_items((name + " log").c_str(), canonicalize(out.log), expected_items(expected, "log")));
	CHECK(expected_items(expected, "violations").empty());
	CHECK(out.violations == 0);
	CHECK(out.conserved);

	// Нарезка продвижения, обратная регистрация, маленький кеш (вытеснение и восстановление путей),
	// окно новых путей (каждую секунду, сутки — почти все новые пути считаются на месте) и число
	// потоков дают тот же выход.
	for (const RunMode mode : { RunMode{ 1, false, uint64_t(256) << 20, 300, 0 },
				 RunMode{ 977, true, uint64_t(256) << 20, 1, 4 }, RunMode{ 0, true, 1, 300, 1 },
				 RunMode{ 0, false, uint64_t(256) << 20, 86400, 3 }, RunMode{ 61, false, uint64_t(256) << 20, 7, 2 },
				 // Каждый житель и каждая группа остановок — отдельная порция: малая сцена считается потоками (#49).
				 RunMode{ 0, false, uint64_t(256) << 20, 300, 8, 1 }, RunMode{ 0, true, 1, 1, 3, 1 },
				 RunMode{ 45, false, uint64_t(256) << 20, 300, 4, 1 } }) {
		const Output other = run_scene(p, mode);
		CHECK(other.checkpoints == out.checkpoints);
		CHECK(other.log == out.log);
		CHECK(other.intervals == out.intervals);
		CHECK(other.hashes == out.hashes);
		CHECK(other.violations == 0);
		CHECK(other.conserved);
	}

	// Часы сессии: продвижение интервалами по 5, 10 и 15 минут (#48) даёт тот же журнал (события и
	// их порядок) и то же игровое время.
	for (uint32_t interval : { 300u, 600u, 900u }) {
		if (p.scene.duration % interval != 0) {
			continue;
		}
		PathCache cache;
		FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
		MobilityOptions options;
		options.horizon = p.scene.duration;
		options.log_all = true;
		MobilitySim sim;
		CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
		SimClock clock;
		ClockConfig config;
		config.interval_s = interval;
		CHECK(clock.init(config, 0).ok());
		CHECK(clock.advance_to(p.scene.duration, sim).ok());
		CHECK(sim.now() == p.scene.duration && sim.conserved());
		std::vector<std::string> log;
		for (const LogRecord &r : sim.log()) {
			log.push_back(log_json(p.scene, r));
		}
		CHECK(log == out.log);
		CHECK(sim.violation_count() == 0);
	}
}

// Неверные параметры транспорта отклоняются ошибкой, а не падением.
void test_rejects(const std::string &dir) {
	Prepared p;
	CHECK(prepare(dir + "/mobility_edge/scene.json", p));
	if (g_failures > 0) {
		return;
	}
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
	PathCache cache;
	MobilitySim sim;
	FleetParams fleet = p.scene.fleet;
	fleet.wagons[0] = 0;
	CHECK(!sim.init(p.planner, cache, fleet, 1, p.pop, schedule, MobilityOptions()).ok());
	fleet = p.scene.fleet;
	fleet.capacity.pop_back();
	CHECK(!sim.init(p.planner, cache, fleet, 1, p.pop, schedule, MobilityOptions()).ok());
	fleet = p.scene.fleet;
	fleet.demand_load_bp = 10001;
	CHECK(!sim.init(p.planner, cache, fleet, 1, p.pop, schedule, MobilityOptions()).ok());
	fleet = p.scene.fleet;
	fleet.min_headway_s[0] = 0;
	CHECK(!sim.init(p.planner, cache, fleet, 1, p.pop, schedule, MobilityOptions()).ok());
	fleet = p.scene.fleet;
	fleet.capacity[0] = 0;  // вместимость 0 допустима: рейс никого не берёт
	CHECK(sim.init(p.planner, cache, fleet, 1, p.pop, schedule, MobilityOptions()).ok());
	std::vector<uint32_t> home = p.home;
	home[0] = 1u << 30;
	MobilityPopulation pop = p.pop;
	pop.home = home.data();
	CHECK(!sim.init(p.planner, cache, p.scene.fleet, 1, pop, schedule, MobilityOptions()).ok());
	CHECK(sim.init(p.planner, cache, p.scene.fleet, 1, p.pop, schedule, MobilityOptions()).ok());
	CHECK(!sim.advance_to(0).ok() || sim.now() == 0);
}

// Приём, который тянется через полночь: смены каждых суток попадают в счёт этих суток, а не дня возвращения. У умершего (dies) больше ничего не пропадает.
void test_long_errand(const std::string &dir, bool dies) {
	Prepared p;
	CHECK(prepare(dir + "/mobility_mini/scene.json", p));
	if (g_failures > 0) {
		return;
	}
	const std::vector<uint8_t> worker(p.pop.persons, 1);
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), 4 * 86400, worker.data());
	MobilityOptions options;
	options.horizon = 4 * 86400;
	PathCache cache;
	MobilitySim sim;
	CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
	CHECK(sim.advance_to(3600).ok());
	Errand e;
	for (; e.id < p.pop.persons; ++e.id) {
		if (sim.location(e.id).where == Whereabouts::home && has_regular_trips(p.pop, e.id) && p.pop.place[e.id] < p.scene.net.buildings) {
			break;
		}
	}
	CHECK(e.id < p.pop.persons);
	if (e.id == p.pop.persons) {
		return;
	}
	e.depart = 7 * 3600;
	e.by = 20 * 3600;
	e.until = 2 * 86400 + 20 * 3600;
	e.building = p.pop.place[e.id];
	e.there = p.pop.plans[p.pop.plan_index[e.id]];
	e.back = p.pop.plans[p.pop.plan_index[e.id] + 1];
	std::vector<uint8_t> started;
	CHECK(sim.start_errands({ e }, started).ok() && started[0] == 1);
	for (uint32_t day = 1; day <= 3; ++day) {
		if (day == 3 && dies) {
			sim.death(e.id, sim.now());
		}
		CHECK(sim.advance_to(day * 86400).ok());
		Shift shift;
		CHECK(schedule.last_shift(e.id, day * 86400 - 1, shift));
		CHECK(shift.length_s > 0 && sim.take_lost_work().illness_s == (day == 3 && dies ? 0 : shift.length_s));
	}
	CHECK(sim.advance_to(4 * 86400).ok());
	CHECK(sim.take_lost_work().illness_s == 0);
}

// Закрепления путей снимаются при повторной инициализации и уничтожении симуляции посреди поездок:
// общий кеш переживает симуляцию, и брошенные закрепления навсегда исключили бы записи из вытеснения.
void test_release_pins(const std::string &dir) {
	Prepared p;
	CHECK(prepare(dir + "/mobility_edge/scene.json", p));
	if (g_failures > 0) {
		return;
	}
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
	MobilityOptions options;
	options.horizon = p.scene.duration;
	PathCache cache;
	uint64_t pinned_mid = 0;
	{
		MobilitySim sim;
		CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
		for (uint32_t t = 0; t < p.scene.duration && pinned_mid == 0; t += 60) {
			CHECK(sim.advance_to(t).ok());
			pinned_mid = cache.stats().pinned;
		}
		CHECK(pinned_mid > 0);
		CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
		CHECK(cache.stats().pinned == 0);
		uint64_t again = 0;
		for (uint32_t t = 0; t < p.scene.duration && again == 0; t += 60) {
			CHECK(sim.advance_to(t).ok());
			again = cache.stats().pinned;
		}
		CHECK(again > 0);
	}
	CHECK(cache.stats().pinned == 0);
}

// Маршрут жителя для карточки (#47, MobilitySim::trip_route) на каждом шаге: в пути — концы текущего
// участка положения (placement) — точки маршрута, у обычного пути время участков — время плана, путь
// идёт от начала к цели поездки; стоящий — следующая поездка не раньше now() из его точки.
struct RouteCheck {
	const RouteNetwork *net;
	uint64_t current = 0, next = 0, rerouted = 0, returning = 0, failures = 0;
	explicit RouteCheck(const RouteNetwork &network) : net(&network) {}

	const RoutePoint &point(const Anchor &a) const { return a.stop ? net->stop_pos[a.index] : net->endpoint_pos[a.index]; }
	static bool has(const TripGeometry &g, const RoutePoint &p) {
		for (const RoutePoint &q : g.points) {
			if (route_distance(p, q) < 1e-6) {
				return true;
			}
		}
		return false;
	}
	bool fail(const MobilitySim &sim, uint32_t id, const char *why) {
		if (++failures <= 5) {
			std::fprintf(stderr, "маршрут: t=%u житель %u (%s): %s\n", sim.now(), id, whereabouts_name(sim.where(id)), why);
		}
		return false;
	}

	void observe(const MobilitySim &sim, RouteWorkspace &ws) {
		for (uint32_t id = 0; id < sim.persons(); ++id) {
			TripRoute r;
			if (!sim.trip_route(id, ws, r).ok()) {
				fail(sim, id, "ошибка trip_route");
				continue;
			}
			const Whereabouts w = sim.where(id);
			const bool stationary = w == Whereabouts::home || w == Whereabouts::place || w == Whereabouts::outside ||
					w == Whereabouts::visit;
			if (stationary) {
				if (r.current || (r.mode != TripMode::none && (r.depart == kNoEvent || r.depart < sim.now()))) {
					fail(sim, id, "время следующей поездки");
				}
				if (r.mode != TripMode::none) {
					++next;
					const Anchor a = sim.anchor(id);
					if (a.stop || a.index != r.from || r.geometry.points.empty() ||
							route_distance(r.geometry.points.front(), net->endpoint_pos[r.from]) > 1e-6) {
						fail(sim, id, "следующая не из точки жителя");
					}
				}
				continue;
			}
			++current;
			rerouted += r.rerouted;
			returning += r.returning;
			if (!r.current || r.geometry.legs.empty()) {
				fail(sim, id, "нет текущего маршрута");
				continue;
			}
			const Placement pl = sim.placement(id);
			if (!has(r.geometry, point(pl.from)) || !has(r.geometry, point(pl.to))) {
				fail(sim, id, r.rerouted ? "участок положения не на маршруте (новый путь)" : "участок положения не на маршруте");
			}
			if (!r.rerouted && !r.returning) {
				const TripGeometry &g = r.geometry;
				if (route_distance(g.points.front(), net->endpoint_pos[r.from]) > 1e-6 ||
						route_distance(g.points.back(), net->endpoint_pos[r.to]) > 1e-6) {
					fail(sim, id, "концы маршрута");
				}
			}
			if (r.returning && route_distance(r.geometry.points.back(), net->endpoint_pos[r.to]) > 1e-6) {
				fail(sim, id, "конец возвращения");
			}
		}
	}
};

// Маршрут после предела ожидания на пересадке (#47): вид с нулевой вместимостью — после первого рейса
// житель упирается в предел ожидания и уходит новым путём (в том числе пешком к цели); маршрут для
// карточки должен остаться на каждом шаге.
void test_route_after_transfer(const std::string &dir, const std::string &name) {
	Prepared p;
	CHECK(prepare(dir + "/" + name + "/scene.json", p));
	if (g_failures > 0) {
		return;
	}
	uint64_t rerouted = 0;
	for (size_t mode = 0; mode < p.scene.fleet.capacity.size(); ++mode) {
		FleetParams fleet = p.scene.fleet;
		fleet.capacity[mode] = 0;
		PathCache cache;
		FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
		MobilityOptions options;
		options.horizon = p.scene.duration;
		MobilitySim sim;
		CHECK(sim.init(p.planner, cache, fleet, p.scene.seed, p.pop, schedule, options).ok());
		RouteCheck routes(p.scene.net);
		RouteWorkspace ws(p.scene.net);
		for (uint32_t t = 1; t <= p.scene.duration; t += 5) {
			CHECK(sim.advance_to(t).ok());
			routes.observe(sim, ws);
		}
		CHECK(routes.failures == 0);
		rerouted += routes.rerouted;
	}
	std::printf("%s: маршрут при закрытом виде транспорта — шагов с новым путём %llu\n", name.c_str(), (unsigned long long)rerouted);
}

// Журнал по команде (#47): включается на границе и пишет с неё те же записи, что полный журнал;
// выключение стирает его, повторное включение начинает заново; журнал сценария не выключается;
// сверх предела — отказ; команды журнала состояние не меняют.
void test_journal_commands(const std::string &dir) {
	Prepared p;
	CHECK(prepare(dir + "/mobility_mini/scene.json", p));
	if (g_failures > 0) {
		return;
	}
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
	MobilityOptions options;
	options.horizon = p.scene.duration;
	options.log_all = true;
	options.journal_ids = { 2 };
	options.journal_limit = 3;
	PathCache cache, cache2;
	MobilitySim sim, plain;
	CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
	CHECK(plain.init(p.planner, cache2, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
	CHECK(sim.persons() > 6 && sim.journal_count() == 1 && sim.journal_since(2) == 0);
	const uint32_t t1 = p.scene.duration / 4, t2 = p.scene.duration / 2, t3 = 3 * (p.scene.duration / 4);
	CHECK(sim.advance_to(t1).ok());
	sim.apply_command(Command{ t1, kCommandJournalOn, 5, 0 });
	sim.apply_command(Command{ t1, kCommandJournalOn, 6, 0 });
	sim.apply_command(Command{ t1, kCommandJournalOn, 4, 0 });  // сверх предела 3
	sim.apply_command(Command{ t1, kCommandJournalOn, 5, 0 });  // уже ведётся — без изменений
	sim.apply_command(Command{ t1, kCommandJournalOff, 2, 0 }); // журнал сценария не выключается
	sim.apply_command(Command{ t1, 99, 5, 0 });
	sim.apply_command(Command{ t1, kCommandJournalOn, uint32_t(sim.persons()), 0 });
	CHECK(sim.journal_count() == 3 && sim.journal_refused() == 1 && sim.journal_since(5) == t1 &&
			sim.journal_since(4) == kNoEvent && sim.journal_since(2) == 0);
	CHECK(sim.advance_to(t2).ok());
	sim.apply_command(Command{ t2, kCommandJournalOff, 6, 0 });
	CHECK(sim.journal_since(6) == kNoEvent && sim.journal(6).empty() && sim.journal_count() == 2);
	CHECK(sim.advance_to(t3).ok());
	sim.apply_command(Command{ t3, kCommandJournalOn, 6, 0 });
	CHECK(sim.advance_to(p.scene.duration).ok());
	CHECK(plain.advance_to(p.scene.duration).ok());
	CHECK(sim.state_hash() == plain.state_hash());
	auto expected = [&](uint32_t id, uint32_t since) {
		std::vector<std::string> out;
		for (const LogRecord &r : sim.log()) {
			if (r.id == id && r.time >= since) {
				out.push_back(log_json(p.scene, r));
			}
		}
		return out;
	};
	auto got = [&](uint32_t id) {
		std::vector<std::string> out;
		for (const LogRecord &r : sim.journal(id)) {
			out.push_back(log_json(p.scene, r));
		}
		return out;
	};
	CHECK(got(2) == expected(2, 0) && !got(2).empty());
	CHECK(got(5) == expected(5, t1));
	CHECK(got(6) == expected(6, t3) && sim.journal_since(6) == t3);
	CHECK(expected(5, 0).size() > got(5).size() || expected(6, 0).size() > got(6).size());  // прежней истории нет
}

// Положение для снимка (#46): по секундам всей сцены доля в [0, 1], не в пути — точка привязки, доля
// на участке не убывает, конец участка — начало следующего; чтение положения не меняет состояние.
void test_placement(const std::string &dir, const std::string &name) {
	Prepared p;
	CHECK(prepare(dir + "/" + name + "/scene.json", p));
	if (g_failures > 0) {
		return;
	}
	PathCache cache;
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
	MobilityOptions options;
	options.horizon = p.scene.duration;
	MobilitySim sim;
	CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
	PlacementCheck check(p.scene.net, sim.persons());
	RouteCheck routes(p.scene.net);
	RouteWorkspace ws(p.scene.net);
	for (uint32_t t = 1; t <= p.scene.duration; ++t) {
		CHECK(sim.advance_to(t).ok());
		check.observe(sim);
		routes.observe(sim, ws);
	}
	std::printf("%s: маршрутов выбранного — в пути %llu (новый путь %llu, возвращение %llu), следующих %llu\n", name.c_str(),
			(unsigned long long)routes.current, (unsigned long long)routes.rerouted, (unsigned long long)routes.returning,
			(unsigned long long)routes.next);
	CHECK(routes.failures == 0 && routes.current > 0 && routes.next > 0);
	if (name == "mobility_reroute") {
		CHECK(routes.rerouted > 0 && routes.returning > 0);
	}
	std::printf("%s: положений в пути %llu (внутри участка %llu; пешком %llu, машина %llu, рейс %llu, возвращение %llu), "
				"наибольший сдвиг на смене участка %.3f м\n",
			name.c_str(), (unsigned long long)check.observed, (unsigned long long)check.partial,
			(unsigned long long)check.by_where[size_t(Whereabouts::walk)], (unsigned long long)check.by_where[size_t(Whereabouts::car)],
			(unsigned long long)check.by_where[size_t(Whereabouts::ride)], (unsigned long long)check.by_where[size_t(Whereabouts::back)],
			check.worst_jump_m);
	CHECK(check.failures() == 0);
	CHECK(check.partial > 0 && check.by_where[size_t(Whereabouts::ride)] > 0);
	// Тот же прогон без чтения положений — тот же хеш.
	PathCache cache2;
	MobilitySim plain;
	CHECK(plain.init(p.planner, cache2, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
	CHECK(plain.advance_to(p.scene.duration).ok());
	CHECK(plain.state_hash() == sim.state_hash());
}

} // namespace

// ---------- Независимые группы (#48) ----------

json::Value *member(json::Value &object, const char *key) {
	for (auto &kv : object.members) {
		if (kv.first == key) {
			return &kv.second;
		}
	}
	return nullptr;
}

void add_int(json::Value &v, int64_t delta) {
	const int64_t x = inum(&v) + delta;
	v.negative = x < 0;
	v.magnitude = uint64_t(x < 0 ? -x : x);
	v.real = double(x);
}

void add_num(json::Value &v, int64_t delta) {
	if (v.kind == json::Kind::integer) {
		add_int(v, delta);
	} else {
		v.real += double(delta);
	}
}

// Сцена из двух копий: вторая сдвинута на 1000 км по x и не связана с первой ни дорогами, ни
// остановками, ни входами. Её ID зданий, узлов, остановок, маршрутов, входов и жителей идут после первой.
std::string doubled_scene(const json::Value &scene) {
	json::Value out = scene;
	json::Value b = scene;
	const int64_t shift = 1000000;
	auto count = [&](const char *key) { return int64_t(scene.get(key)->items.size()); };
	const int64_t nodes = count("road_nodes"), buildings = count("buildings"), stops = count("stops"),
				  gateways = count("gateways");
	for (json::Value &p : member(b, "road_nodes")->items) {
		add_num(p.items[0], shift);
	}
	for (json::Value &e : member(b, "road_edges")->items) {
		add_int(*member(e, "from"), nodes);
		add_int(*member(e, "to"), nodes);
	}
	for (json::Value &p : member(b, "buildings")->items) {
		add_num(p.items[0], shift);
	}
	for (json::Value &s : member(b, "stops")->items) {
		add_num(*member(s, "x"), shift);
	}
	for (json::Value &area : member(b, "stop_areas")->items) {
		for (json::Value &s : area.items) {
			add_int(s, stops);
		}
	}
	for (json::Value &r : member(b, "routes")->items) {
		for (json::Value &s : member(r, "stops")->items) {
			add_int(s, stops);
		}
	}
	for (json::Value &g : member(b, "gateways")->items) {
		json::Value *node = member(g, "node");
		add_int(node != nullptr ? *node : *member(g, "stop"), node != nullptr ? nodes : stops);
	}
	for (json::Value &r : member(b, "residents")->items) {
		add_int(*member(r, "home"), buildings);
		json::Value *place = member(r, "place");
		if (place->kind == json::Kind::object) {
			json::Value *building = member(*place, "building");
			add_int(building != nullptr ? *building : *member(*place, "gateway"), building != nullptr ? buildings : gateways);
		}
	}
	for (const char *key :
			{ "road_nodes", "road_edges", "buildings", "stops", "stop_areas", "routes", "gateways", "residents" }) {
		std::vector<json::Value> &items = member(out, key)->items;
		const std::vector<json::Value> &more = member(b, key)->items;
		items.insert(items.end(), more.begin(), more.end());
	}
	member(out, "name")->string += "-doubled";
	std::string text;
	canonical(out, text);
	return text;
}

// Прогон с журналом, рейсами и интервалами; рейс в записях — (сутки, маршрут, отправление) вместо номера
// в суточном расписании: вторая копия вставляет свои рейсы в общую нумерацию суток.
struct GroupRun {
	std::vector<std::string> log, intervals, runs, locations;  // только жители и маршруты первой копии
	uint64_t violations = 0;
	bool conserved = true;
};

GroupRun run_first_copy(const Prepared &p, uint32_t persons, uint32_t routes, uint32_t step) {
	GroupRun out;
	PathCache cache;
	FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
	MobilityOptions options;
	options.horizon = p.scene.duration;
	options.log_all = true;
	options.keep_intervals = true;
	options.keep_runs = true;
	MobilitySim sim;
	CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
	auto run_key = [&](uint32_t day, uint32_t number) {
		for (const RunInfo &r : sim.runs()) {
			if (r.day == day && r.number == number) {
				return num(r.day) + "/" + num(r.route) + "/" + num(r.depart);
			}
		}
		return std::string("?");
	};
	std::vector<uint32_t> targets = p.scene.checkpoints;
	targets.push_back(p.scene.duration);
	for (uint32_t target : targets) {
		while (sim.now() < target) {
			CHECK(sim.advance_to(step == 0 ? target : std::min(target, sim.now() + step)).ok());
			out.conserved = out.conserved && sim.conserved();
		}
		std::string s = num(target) + ":";
		for (uint32_t id = 0; id < persons; ++id) {
			const Location l = sim.location(id);
			s += std::string(" ") + whereabouts_name(l.where) + "," +
					(l.where == Whereabouts::ride ? run_key(l.a, l.b) + "," + num(l.c)
												  : num(l.a) + "," + num(l.b) + "," + num(l.c));
		}
		out.locations.push_back(s);
	}
	for (const LogRecord &r : sim.log()) {
		if (r.id >= persons) {
			continue;
		}
		const bool ride = r.event == LogEvent::board || r.event == LogEvent::alight;
		out.log.push_back(num(r.time) + " " + num(r.id) + " " + num(uint32_t(r.event)) + " " +
				(ride ? run_key(r.a, r.b) + " " + num(r.c) : num(r.a) + " " + num(r.b) + " " + num(r.c)));
	}
	for (const PresenceInterval &x : sim.intervals()) {
		if (x.id < persons) {
			out.intervals.push_back(run_key(x.day, x.number) + " " + num(x.wagon) + " " + num(x.id) + " " +
					num(x.board_pos) + " " + num(x.alight_pos) + " " + num(x.board_t) + " " + num(x.alight_t));
		}
	}
	std::sort(out.intervals.begin(), out.intervals.end());
	for (const RunInfo &r : sim.runs()) {
		if (r.route < routes) {
			out.runs.push_back(num(r.day) + "/" + num(r.route) + "/" + num(r.depart));
		}
	}
	std::sort(out.runs.begin(), out.runs.end());
	out.violations = sim.violation_count();
	return out;
}

// Независимая вторая копия города в том же прогоне не меняет ни одного события первой: её жители,
// рейсы и очереди обрабатываются вперемешку с первой (одно время — в порядке ID), но ни групп, ни
// розыгрышей общих нет. Сравнение — по порциям 1 с и до контрольных времён.
void test_independent_groups(const std::string &dir, const std::string &name) {
	Prepared single, both;
	json::Value scene;
	CHECK(read_json(dir + "/" + name + "/scene.json", scene));
	const std::string path = (std::filesystem::temp_directory_path() / ("mesim-" + name + "-doubled.json")).string();
	{
		std::FILE *f = std::fopen(path.c_str(), "wb");
		CHECK(f != nullptr);
		if (f == nullptr) {
			return;
		}
		const std::string text = doubled_scene(scene);
		std::fwrite(text.data(), 1, text.size(), f);
		std::fclose(f);
	}
	CHECK(prepare(dir + "/" + name + "/scene.json", single));
	CHECK(prepare(path, both));
	std::filesystem::remove(path);
	if (g_failures > 0) {
		return;
	}
	const uint32_t persons = uint32_t(single.scene.residents.size());
	const uint32_t routes = uint32_t(scene.get("routes")->items.size());
	CHECK(both.scene.residents.size() == 2 * size_t(persons));
	const GroupRun a = run_first_copy(single, persons, routes, 0);
	for (uint32_t step : { 0u, 1u }) {
		const GroupRun b = run_first_copy(both, persons, routes, step);
		CHECK(same_items((name + " doubled log").c_str(), b.log, a.log));
		CHECK(same_items((name + " doubled locations").c_str(), b.locations, a.locations));
		CHECK(b.intervals == a.intervals);
		CHECK(b.runs == a.runs);
		CHECK(b.violations == 0 && b.conserved);
	}
	CHECK(!a.log.empty() && !a.intervals.empty());
}

// Сцены покрывают крайние случаи, на которых проверяются суммы (#48): переполнение (рейс забрал
// пассажиров с позиции, а житель, пришедший туда раньше, остался ждать), отмена, возвращение, новый
// путь, пересадка (посадка после выхода в одной поездке) и прибытие во внешнее состояние.
void test_edge_coverage(const std::string &dir) {
	struct Wait {
		uint32_t id, route, pos, from, to;
	};
	bool overflow = false, cancel = false, returned = false, reroute = false, transfer = false, outside = false;
	for (const char *name : { "mobility_edge", "mobility_mini", "mobility_reroute" }) {
		Prepared p;
		CHECK(prepare(dir + "/" + std::string(name) + "/scene.json", p));
		if (g_failures > 0) {
			return;
		}
		PathCache cache;
		FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
		MobilityOptions options;
		options.horizon = p.scene.duration;
		options.log_all = true;
		MobilitySim sim;
		CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
		CHECK(sim.advance_to(p.scene.duration).ok() && sim.conserved() && sim.violation_count() == 0);
		const size_t n = p.scene.residents.size();
		std::vector<int> alighted(n, 0);
		std::vector<Wait> waits, open(n, Wait{ 0, kRouteNone, 0, 0, 0 });
		std::vector<Wait> boardings;  // (житель, маршрут, позиция, время посадки)
		for (const LogRecord &r : sim.log()) {
			Wait &w = open[r.id];
			switch (r.event) {
				case LogEvent::depart:
					alighted[r.id] = 0;
					break;
				case LogEvent::queue:
					w = Wait{ r.id, r.a, r.b, r.time, UINT32_MAX };
					break;
				case LogEvent::board:
					transfer = transfer || alighted[r.id] > 0;
					boardings.push_back(Wait{ r.id, w.route, w.pos, r.time, r.time });
					[[fallthrough]];
				case LogEvent::cancel:
				case LogEvent::reroute:
					if (w.route != kRouteNone) {
						w.to = r.time;
						waits.push_back(w);
						w.route = kRouteNone;
					}
					cancel = cancel || r.event == LogEvent::cancel;
					reroute = reroute || r.event == LogEvent::reroute;
					break;
				case LogEvent::alight:
					++alighted[r.id];
					break;
				case LogEvent::arrive:
					outside = outside || Whereabouts(r.a) == Whereabouts::outside;
					break;
				case LogEvent::returned:
					returned = true;
					break;
				case LogEvent::hospital:  // в этих сценах медицины нет
				case LogEvent::discharged:
				default:
					CHECK(false);
					break;
			}
		}
		for (const Wait &w : open) {
			if (w.route != kRouteNone) {
				waits.push_back(w);
			}
		}
		for (const Wait &b : boardings) {
			for (const Wait &w : waits) {
				overflow = overflow ||
						(w.id != b.id && w.route == b.route && w.pos == b.pos && w.from < b.from && w.to > b.from);
			}
		}
	}
	CHECK(overflow);
	CHECK(cancel);
	CHECK(returned);
	CHECK(reroute);
	CHECK(transfer);
	CHECK(outside);
}

// Житель выходит из рейса и сразу начинает обратную поездку на нём же (маршрут A → B → A). Пути обратной
// поездки может не быть в кеше: он успевает на этот рейс при любом размере кеша.
void test_trip_in_run_event() {
	const char *kScene = R"({"schema_version": 2, "name": "mobility_same_run", "seed": 1, "duration_s": 86400,
		"checkpoints_s": [36000], "params": {"walk_speed_mps": 1.0, "walk_detour": 1.0, "parking_s": 60,
		"attach_radius_m": 500, "access_radius_m": 1000, "access_stops_max": 8, "transfer_radius_m": 250,
		"cell_size_m": 250, "board_penalty_s": 180, "max_wait_s": 1800, "walk_only_max_s": 2400,
		"walk_fallback_max_s": 4800, "demand_load_bp": 0}, "periods": [{"name": "all", "start_s": 0}],
		"modes": {"bus": {"speed_kmh": 36, "capacity": 100, "wagons": 2, "headway_s": [600], "min_headway_s": 60}},
		"road_nodes": [[0, 0], [6000, 0]],
		"road_edges": [{"from": 0, "to": 1, "length_m": 6000, "speed_kmh": 36, "oneway": false}],
		"buildings": [[0, 0], [6000, 0]],
		"stops": [{"x": 0, "y": 0, "outside": false}, {"x": 6000, "y": 0, "outside": false}], "stop_areas": [],
		"routes": [{"mode": "bus", "stops": [0, 1, 0]}], "gateways": [], "residents": [)";
	std::string text = kScene;
	const uint32_t persons = 12;
	for (uint32_t i = 0; i < persons; ++i) {
		text += std::string(i ? "," : "") + "{\"home\": 0, \"profile\": \"other\", \"place\": {\"building\": 1}, \"arrive_by_s\": " +
				num(32400 + i * 100) + ", \"leave_at_s\": 64800}";
	}
	text += "]}";
	const std::string path = (std::filesystem::temp_directory_path() / "mesim-mobility-same-run.json").string();
	{
		std::FILE *f = std::fopen(path.c_str(), "wb");
		CHECK(f != nullptr);
		if (f == nullptr) {
			return;
		}
		std::fwrite(text.data(), 1, text.size(), f);
		std::fclose(f);
	}
	Prepared p;
	const bool ok = prepare(path, p);
	std::filesystem::remove(path);
	CHECK(ok);
	if (!ok) {
		return;
	}
	auto run = [&](PathCache &cache, std::vector<LogRecord> &log) {
		FixedSchedule schedule(p.pop, p.arrive_by.data(), p.leave_at.data(), p.scene.duration);
		MobilityOptions options;
		options.horizon = p.scene.duration;
		options.log_all = true;
		options.keep_intervals = true;
		MobilitySim sim;
		CHECK(sim.init(p.planner, cache, p.scene.fleet, p.scene.seed, p.pop, schedule, options).ok());
		CHECK(sim.advance_to(p.scene.duration).ok());
		CHECK(sim.violation_count() == 0 && sim.conserved());
		log = sim.log();
		return std::make_pair(sim.state_hash(), sim.stats());
	};
	// Уход с места — в момент прибытия туда; у приехавших раньше arrive_by уход остаётся вечерним.
	std::vector<LogRecord> log;
	PathCache filled, empty, tight(1);
	run(filled, log);
	std::vector<uint32_t> leave(persons, kRouteNone);
	for (const LogRecord &r : log) {
		if (r.event == LogEvent::arrive && leave[r.id] == kRouteNone && r.time >= p.arrive_by[r.id]) {
			p.leave_at[r.id] = leave[r.id] = r.time;
		}
	}
	std::vector<LogRecord> warm;
	const auto a = run(filled, warm);
	CHECK(a.second.path_rebuilds == 0);
	uint32_t same_run = 0;
	for (const LogRecord &r : warm) {
		same_run += r.event == LogEvent::board && r.time == leave[r.id];
	}
	CHECK(same_run >= 2);
	for (PathCache *cache : { &empty, &tight }) {
		std::vector<LogRecord> other;
		const auto b = run(*cache, other);
		CHECK(a.first == b.first);
		CHECK(a.second.run_events == b.second.run_events && a.second.resident_events == b.second.resident_events &&
				a.second.boardings == b.second.boardings && a.second.trips == b.second.trips);
		CHECK(b.second.path_rebuilds > 0);
		CHECK(warm.size() == other.size());
		for (size_t i = 0; i < std::min(warm.size(), other.size()); ++i) {
			CHECK(log_json(p.scene, warm[i]) == log_json(p.scene, other[i]));
		}
	}
}

int main(int argc, char **argv) {
	if (argc < 2) {
		std::fprintf(stderr, "использование: mesim_mobility_tests <tests/scenarios>\n");
		return 2;
	}
	const std::string dir = argv[1];
	test_scene(dir, "mobility_edge");
	test_scene(dir, "mobility_mini");
	test_scene(dir, "mobility_reroute");
	test_rejects(dir);
	test_release_pins(dir);
	test_long_errand(dir, false);
	test_long_errand(dir, true);
	test_placement(dir, "mobility_edge");
	test_placement(dir, "mobility_mini");
	test_placement(dir, "mobility_reroute");
	test_journal_commands(dir);
	test_route_after_transfer(dir, "mobility_mini");
	test_route_after_transfer(dir, "mobility_edge");
	test_independent_groups(dir, "mobility_edge");
	test_independent_groups(dir, "mobility_mini");
	test_independent_groups(dir, "mobility_reroute");
	test_edge_coverage(dir);
	test_trip_in_run_event();
	std::printf("%s: %d проверок, %d ошибок\n", g_failures ? "FAIL" : "OK", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
