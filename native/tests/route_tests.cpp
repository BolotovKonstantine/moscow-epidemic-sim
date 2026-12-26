// Тесты маршрутов ядра (#42): планы поездок на сценах эталона #39 (tests/scenarios/mobility_*)
// совпадают с expected.json; контрольные графы — односторонняя улица, мост без ложного пересечения,
// пересадка, равные пути, изолированное здание и прочие явные «нет пути»; CH совпадает с Дейкстрой
// на случайных графах; кеш путей ограничен, закреплённые записи не вытесняются, вытесненные
// восстанавливаются тем же путём; результат не зависит от числа потоков и порядка запросов;
// мини-город пакета (tests/fixtures/sim_mini) раскрывается в исходные дуги и остановки.
// Запуск: mesim_route_tests <каталог tests/scenarios> <каталог tests/fixtures/sim_mini>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "json.h"
#include "mesim/car_router.h"
#include "mesim/city_data.h"
#include "mesim/rng.h"
#include "mesim/route_network.h"
#include "mesim/session_trips.h"
#include "mesim/transit_router.h"
#include "mesim/trip_planner.h"
#include "scene_loader.h"

using namespace mesim;
using namespace mesim::scene_test;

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

bool same_plan(const TripPlan &a, const TripPlan &b) {
	return a.time_s == b.time_s && a.end_stop == b.end_stop && a.access_s == b.access_s && a.egress_s == b.egress_s &&
			a.mode == b.mode && a.period == b.period && a.tree == b.tree && a.reasons == b.reasons;
}

// План против записи expected.json эталона.
bool plan_matches(const Scene &s, const TripRequest &req, const TripPlan &p, PathCache &cache, RouteWorkspace &ws,
		const TripPlanner &planner, const json::Value &e) {
	const std::string mode = e.get("mode")->string;
	if (mode != trip_mode_name(p.mode)) {
		return false;
	}
	if (p.mode == TripMode::none) {
		return true;
	}
	if (int64_t(p.time_s) != inum(e.get("time_s"))) {
		return false;
	}
	if (p.mode != TripMode::transit) {
		return true;
	}
	uint32_t slot = kRouteNone;
	if (!planner.acquire_path(ws, req, p, cache, slot).ok()) {
		return false;
	}
	const TransitPath path = cache.path(slot);
	cache.unpin(slot);
	const auto &rides = e.get("rides")->items;
	bool ok = int64_t(p.access_s) == inum(e.get("access_s")) && int64_t(p.egress_s) == inum(e.get("egress_s")) &&
			int64_t(path.start_stop) == inum(e.get("start_stop")) && int64_t(p.end_stop) == inum(e.get("end_stop")) &&
			e.get("tree")->string == (p.tree == TransitTree::cell ? "cell" : "origin") && rides.size() == path.rides.size();
	for (size_t i = 0; ok && i < rides.size(); ++i) {
		const TransitRide &r = path.rides[i];
		const uint32_t walk_after = i + 1 < rides.size() ? r.walk_after_s : p.egress_s;
		ok = int64_t(r.route) == inum(rides[i].get("route")) && int64_t(r.board) == inum(rides[i].get("board")) &&
				int64_t(r.alight) == inum(rides[i].get("alight")) && int64_t(walk_after) == inum(rides[i].get("walk_after_s"));
	}
	(void)s;
	return ok;
}

void test_scene(const std::string &dir, const std::string &name) {
	Scene s;
	CHECK(load_scene(dir + "/" + name + "/scene.json", s));
	json::Value expected;
	CHECK(read_json(dir + "/" + name + "/expected.json", expected));
	if (g_failures > 0) {
		return;
	}
	TripPlanner planner;
	CHECK(planner.build(s.net).ok());
	std::vector<uint32_t> owner;
	const std::vector<TripRequest> req = scene_requests(s, owner);
	for (unsigned threads : { 1u, 4u }) {
		PathCache cache;
		std::vector<TripPlan> plans(req.size());
		PlanStats stats;
		PlanOptions options;
		options.threads = threads;
		// Как в сессии: первый проход, интервалы по спросу (если включены в сцене) и новый проход;
		// итераций учёта загрузки в эталоне нет.
		CrowdingParams crowding;
		crowding.iterations = 0;
		CrowdingReport report;
		CHECK(plan_with_crowding(s.net, planner, req, plans, cache, s.fleet, crowding, options, report, stats).ok());
		RouteWorkspace ws(s.net);
		const auto &exp = expected.get("plans")->items;
		CHECK(exp.size() == s.residents.size());
		size_t k = 0;
		int mismatches = 0;
		for (uint32_t id = 0; id < s.residents.size() && id < exp.size(); ++id) {
			const auto &trips = exp[id].get("trips")->items;
			if (s.residents[id].place == kRouteNone) {
				CHECK(trips.empty());
				continue;
			}
			CHECK(trips.size() == 2);
			bool none = false;
			for (int w = 0; w < 2 && trips.size() == 2; ++w, ++k) {
				const bool ok = plan_matches(s, req[k], plans[k], cache, ws, planner, trips[w]);
				if (!ok && mismatches++ < 5) {
					std::fprintf(stderr, "%s: житель %u, поездка %d: %s %u с, ожидалось %s\n", name.c_str(), id, w,
							trip_mode_name(plans[k].mode), plans[k].time_s, trips[w].get("mode")->string.c_str());
				}
				CHECK(ok);
				none = none || plans[k].mode == TripMode::none;
				// Одна поездка без пакета даёт тот же план.
				CHECK(same_plan(planner.plan_one(ws, req[k]), plans[k]));
				// Раскрытый путь согласован со временем плана.
				TripGeometry geo;
				CHECK(planner.expand(ws, req[k], plans[k], cache, geo).ok());
			}
			CHECK(exp[id].get("no_path")->boolean == none);
		}
		CHECK(cache.stats().pinned == 0);
	}
}

// Интервалы по спросу сцены mobility_reroute — как посчитаны вручную в тесте эталона; без
// demand_load_bp — базовые; set_route_headways отклоняет движение там, где у вида его нет.
void test_demand_headways(const std::string &dir) {
	Scene s;
	CHECK(load_scene(dir + "/mobility_reroute/scene.json", s));
	if (g_failures > 0) {
		return;
	}
	TripPlanner planner;
	CHECK(planner.build(s.net).ok());
	std::vector<uint32_t> owner;
	const std::vector<TripRequest> req = scene_requests(s, owner);
	std::vector<TripPlan> plans(req.size());
	PathCache cache;
	PlanStats stats;
	CrowdingParams crowding;
	crowding.iterations = 0;
	CrowdingReport report;
	CHECK(plan_with_crowding(s.net, planner, req, plans, cache, s.fleet, crowding, PlanOptions(), report, stats).ok());
	CHECK(s.net.route_headway(0, 1) == 300 && s.net.route_headway(0, 2) == 600);  // ⌊5000 × 1800 / 50000⌋ = 180 → минимум 300
	CHECK(s.net.route_headway(9, 1) == 450);                                      // ⌊5000 × 1800 / 20000⌋ = 450
	CHECK(s.net.route_headway(2, 2) == 600 && s.net.route_headway(4, 1) == 600);  // реже базового и вместимость 0 — базовый
	CHECK(s.net.route_headway(0, 0) == 0);
	CHECK(report.demand_changed == 2 && report.replanned.size() == 2);
	// Повторный расчёт начинает с базовых интервалов: тот же результат.
	const std::vector<uint32_t> first = s.net.route_headway_s;
	CHECK(plan_with_crowding(s.net, planner, req, plans, cache, s.fleet, crowding, PlanOptions(), report, stats).ok());
	CHECK(s.net.route_headway_s == first);
	FleetParams off = s.fleet;
	off.demand_load_bp = 0;
	CHECK(plan_with_crowding(s.net, planner, req, plans, cache, off, crowding, PlanOptions(), report, stats).ok());
	CHECK(s.net.route_headway(0, 1) == 600 && s.net.route_headway(9, 1) == 600 && report.demand_changed == 0);
	std::vector<uint32_t> wrong = s.net.route_headway_s;
	wrong[0] = 60;  // ночью вид не ходит
	CHECK(set_route_headways(s.net, wrong).code == StatusCode::invalid_argument);
	CHECK(set_route_headways(s.net, std::vector<uint32_t>(3, 600)).code == StatusCode::invalid_argument);
	FleetParams bad = s.fleet;
	bad.min_headway_s.pop_back();
	std::vector<uint32_t> out;
	CHECK(demand_headways(s.net, bad, std::vector<uint32_t>(size_t(s.net.period_count()) * s.net.pos_count()), out).code ==
			StatusCode::invalid_argument);
}

// Новый путь после предела ожидания: группа целей с одним деревом даёт то же, что каждая цель
// отдельно; исключённый маршрут не используется; пешком и «нет пути» — по правилу выбора вида.
void test_reroute_group(const std::string &dir) {
	for (const char *name : { "mobility_edge", "mobility_mini", "mobility_reroute" }) {
		Scene s;
		CHECK(load_scene(dir + "/" + name + "/scene.json", s));
		if (g_failures > 0) {
			return;
		}
		TripPlanner planner;
		CHECK(planner.build(s.net).ok());
		RouteWorkspace ws(s.net);
		std::vector<uint32_t> to;
		for (uint32_t e = 0; e < s.net.endpoint_count(); ++e) {
			to.push_back(e);
		}
		std::vector<TripPlan> group(to.size()), one(1);
		std::vector<TransitPath> paths(to.size()), path(1);
		for (uint32_t k = 0; k < s.net.pos_count(); ++k) {
			const uint32_t stop = s.net.pos_stop[k], route = s.net.pos_route[k];
			for (uint32_t q = 0; q < s.net.period_count(); ++q) {
				planner.reroute(ws, stop, route, uint8_t(q), to.data(), to.size(), group.data(), paths.data());
				for (size_t i = 0; i < to.size(); ++i) {
					planner.reroute(ws, stop, route, uint8_t(q), &to[i], 1, one.data(), path.data());
					CHECK(same_plan(one[0], group[i]) && one[0].tree == group[i].tree);
					CHECK(path[0].start_stop == paths[i].start_stop && path[0].core_s == paths[i].core_s &&
							path[0].rides.size() == paths[i].rides.size());
					for (const TransitRide &r : paths[i].rides) {
						CHECK(r.route != route);
					}
					const uint32_t walk = route_walk_s(s.net.params, route_distance(s.net.stop_pos[stop], s.net.endpoint_pos[to[i]]));
					if (group[i].mode == TripMode::walk) {
						CHECK(group[i].time_s == walk && paths[i].rides.empty());
					} else if (group[i].mode == TripMode::transit) {
						CHECK(group[i].tree == TransitTree::reroute && !paths[i].rides.empty() &&
								group[i].time_s == group[i].access_s + paths[i].core_s + group[i].egress_s);
						CHECK(walk > s.net.params.walk_only_max_s || walk > group[i].time_s);
					} else {
						CHECK(group[i].mode == TripMode::none && walk > s.net.params.walk_fallback_max_s);
					}
				}
			}
		}
	}
}

// ---------- Контрольные графы ----------

// Небольшая сеть вручную: узлы, рёбра (односторонние или нет, дс), здания с привязкой, остановки, маршруты.
struct Builder {
	RouteNetwork net;
	std::vector<std::array<uint32_t, 4>> arcs;
	std::vector<std::vector<uint32_t>> routes;
	std::vector<uint8_t> modes;

	Builder() {
		net.params.walk_speed_mps = 1.0;
		net.params.walk_detour = 1.0;
		net.params.parking_s = 0;
		net.params.board_penalty_s = 0;
		net.params.access_radius_m = 300.0;
		net.params.transfer_radius_m = 50.0;
		net.params.cell_size_m = 100.0;
		net.params.walk_only_max_s = 600;
		net.params.walk_fallback_max_s = 900;
		net.period_start = { 0 };
		net.mode_count = 2;
		net.headway_s = { 600, 600 };
	}
	uint32_t node(double x, double y) {
		net.node_pos.push_back({ x, y });
		return net.node_count() - 1;
	}
	void road(uint32_t a, uint32_t b, uint32_t ds, bool oneway) {
		const uint32_t e = uint32_t(arcs.size());
		arcs.push_back({ a, b, ds, e });
		if (!oneway) {
			arcs.push_back({ b, a, ds, e });
		}
	}
	uint32_t building(double x, double y, uint32_t node) {
		net.endpoint_pos.push_back({ x, y });
		net.endpoint_depart.push_back(node);
		net.endpoint_arrive.push_back(node);
		net.endpoint_parking.push_back(1);
		net.buildings = net.endpoint_count();
		return net.buildings - 1;
	}
	uint32_t stop(double x, double y) {
		net.stop_pos.push_back({ x, y });
		net.stop_inside.push_back(1);
		return net.stop_count() - 1;
	}
	void route(uint8_t mode, std::vector<uint32_t> stops, uint32_t ride_s) {
		net.route_first.push_back(uint32_t(net.pos_stop.size()));
		for (size_t i = 0; i < stops.size(); ++i) {
			net.pos_stop.push_back(stops[i]);
			net.pos_ride_s.push_back(i + 1 < stops.size() ? ride_s : 0);
		}
		net.route_mode.push_back(mode);
	}
	bool finish() {
		if (net.route_first.empty() || net.route_first.back() != net.pos_stop.size()) {
			net.route_first.push_back(uint32_t(net.pos_stop.size()));
		}
		car_csr(net, arcs);
		const Status st = finalize_route_network(net);
		if (!st.ok()) {
			std::fprintf(stderr, "%s\n", st.message.c_str());
		}
		return st.ok();
	}
};

// Дуги пути подряд: конец предыдущей — начало следующей, все — дуги графа.
bool arcs_chain(const RouteNetwork &net, const std::vector<uint32_t> &arcs, uint32_t from, uint32_t to) {
	uint32_t at = from;
	for (uint32_t k : arcs) {
		if (k < net.car_first[at] || k >= net.car_first[at + 1]) {
			return false;
		}
		at = net.car_to[k];
	}
	return at == to;
}

void test_oneway_and_bridge() {
	// Квадрат 0-1-2-3: 0 → 1 односторонняя (1 → 0 нельзя), остальные двусторонние. Мост 4 — 5 пересекает
	// квадрат над дорогой 1 — 2 без общего узла: съехать с моста на неё нельзя.
	Builder b;
	const uint32_t n0 = b.node(0, 0), n1 = b.node(100, 0), n2 = b.node(100, 100), n3 = b.node(0, 100);
	const uint32_t n4 = b.node(50, 50), n5 = b.node(150, 50);
	b.road(n0, n1, 100, true);
	b.road(n1, n2, 100, false);
	b.road(n2, n3, 100, false);
	b.road(n3, n0, 100, false);
	b.road(n4, n5, 50, false);  // мост: только свои концы
	const uint32_t h0 = b.building(0, 0, n0), h1 = b.building(100, 0, n1), h4 = b.building(50, 50, n4);
	b.stop(10000, 10000);
	b.stop(10100, 10000);
	b.route(0, { 0, 1 }, 60);
	CHECK(b.finish());
	TripPlanner planner;
	CHECK(planner.build(b.net).ok());
	RouteWorkspace ws(b.net);
	PathCache cache;
	// Туда — напрямую, обратно — в объезд по трём рёбрам.
	const TripPlan there = planner.plan_one(ws, TripRequest{ h0, h1, 1, 0 });
	const TripPlan back = planner.plan_one(ws, TripRequest{ h1, h0, 1, 0 });
	CHECK(there.mode == TripMode::car && there.time_s == 10);
	CHECK(back.mode == TripMode::car && back.time_s == 30);
	TripGeometry geo;
	CHECK(planner.expand(ws, TripRequest{ h1, h0, 1, 0 }, back, cache, geo).ok());
	CHECK(geo.car_arcs.size() == 3 && geo.time_s == 30);
	// С моста на квадрат пути нет, хотя линии пересекаются на плоскости.
	const TripPlan bridge = planner.plan_one(ws, TripRequest{ h4, h1, 1, 0 });
	CHECK(bridge.mode != TripMode::car && (bridge.reasons & trip_car_unreachable));
	CarQuery q;
	planner.car().prepare(q);
	std::vector<uint32_t> arcs;
	CHECK(planner.car().query_path(q, n4, n2, arcs) == kCarUnreachable && arcs.empty());
	CHECK(planner.car().query_path(q, n1, n0, arcs) == 300 && arcs_chain(b.net, arcs, n1, n0));
}

void test_transfer_and_equal_paths() {
	// Маршрут 0: 0 → 1; пешая пересадка 1 → 2 (40 м); маршрут 1: 2 → 3. Маршруты 2 и 3 одинаковы: 4 → 5.
	Builder b;
	const uint32_t n = b.node(0, 0);
	const uint32_t s0 = b.stop(0, 0), s1 = b.stop(1000, 0), s2 = b.stop(1040, 0), s3 = b.stop(2000, 0);
	const uint32_t s4 = b.stop(0, 3000), s5 = b.stop(1000, 3000);
	b.route(0, { s0, s1 }, 100);
	b.route(1, { s2, s3 }, 100);
	b.route(0, { s4, s5 }, 100);
	b.route(0, { s4, s5 }, 100);
	const uint32_t home = b.building(0, 10, n), work = b.building(2000, 10, n);
	const uint32_t home2 = b.building(0, 3010, n), work2 = b.building(1000, 3010, n);
	CHECK(b.finish());
	TripPlanner planner;
	CHECK(planner.build(b.net).ok());
	RouteWorkspace ws(b.net);
	PathCache cache;
	const TripRequest req{ home, work, 0, 0 };
	const TripPlan p = planner.plan_one(ws, req);
	CHECK(p.mode == TripMode::transit);
	uint32_t slot = kRouteNone;
	CHECK(planner.acquire_path(ws, req, p, cache, slot).ok());
	const TransitPath path = cache.path(slot);
	cache.unpin(slot);
	CHECK(path.rides.size() == 2 && path.rides[0].route == 0 && path.rides[1].route == 1);
	CHECK(path.rides.size() == 2 && path.rides[0].walk_after_s == 40);
	// 10 подход + (300 ожидание + 100) + 40 + (300 + 100) + 10 отход.
	CHECK(p.time_s == 860 && p.access_s == 10 && p.egress_s == 10);
	// Равные пути: выбирается маршрут с меньшим номером, при каждом запросе одинаково.
	const TripRequest eq{ home2, work2, 0, 0 };
	const TripPlan e1 = planner.plan_one(ws, eq);
	CHECK(e1.mode == TripMode::transit);
	CHECK(planner.acquire_path(ws, eq, e1, cache, slot).ok());
	CHECK(cache.path(slot).rides.size() == 1 && cache.path(slot).rides[0].route == 2);
	cache.unpin(slot);
	CHECK(same_plan(planner.plan_one(ws, eq), e1));
}

void test_end_stop_needs_alight() {
	// У цели ближе всех остановка, с которой маршрут только начинается: выйти на ней нельзя, и место
	// единственной конечной (access_stops_max = 1) занимает следующая — с выходом.
	Builder b;
	b.net.params.access_stops_max = 1;
	const uint32_t n = b.node(0, 0);
	const uint32_t s0 = b.stop(0, 0), s1 = b.stop(1000, 200), first_only = b.stop(1000, 10), s3 = b.stop(3000, 0);
	b.route(0, { s0, s1 }, 100);
	b.route(0, { first_only, s3 }, 100);
	const uint32_t home = b.building(0, 0, n), work = b.building(1000, 0, n);
	CHECK(b.finish());
	CHECK(!b.net.stop_alight[first_only] && b.net.stop_alight[s1]);
	TripPlanner planner;
	CHECK(planner.build(b.net).ok());
	RouteWorkspace ws(b.net);
	const TripPlan p = planner.plan_one(ws, TripRequest{ home, work, 0, 0 });
	CHECK(p.mode == TripMode::transit && p.end_stop == s1);
}

void test_no_path_reasons() {
	Builder b;
	const uint32_t n0 = b.node(0, 0), n1 = b.node(100, 0), n2 = b.node(5000, 0), n3 = b.node(5100, 0);
	b.road(n0, n1, 100, false);
	b.road(n2, n3, 100, false);  // отдельная компонента
	const uint32_t s0 = b.stop(0, 0), s1 = b.stop(100, 0), s2 = b.stop(8000, 0), s3 = b.stop(8100, 0);
	b.route(0, { s0, s1 }, 60);
	b.route(0, { s2, s3 }, 60);  // не связан с первым
	const uint32_t a = b.building(0, 0, n0);
	const uint32_t far = b.building(5000, 0, n2);       // другая компонента дорог, нет остановок
	const uint32_t isolated = b.building(20000, 0, kRouteNone);  // нет узла дороги и остановок
	const uint32_t other = b.building(8100, 0, n3);     // остановка есть, но путь не связан
	CHECK(b.finish());
	TripPlanner planner;
	CHECK(planner.build(b.net).ok());
	RouteWorkspace ws(b.net);
	const TripPlan p1 = planner.plan_one(ws, TripRequest{ a, isolated, 1, 0 });
	CHECK(p1.mode == TripMode::none);
	CHECK(p1.reasons & trip_car_unattached);
	CHECK(p1.reasons & trip_no_egress_stop);
	CHECK(p1.reasons & trip_walk_too_long);
	const TripPlan p2 = planner.plan_one(ws, TripRequest{ a, far, 1, 0 });
	CHECK(p2.mode == TripMode::none && (p2.reasons & trip_car_unreachable) && (p2.reasons & trip_no_egress_stop));
	const TripPlan p3 = planner.plan_one(ws, TripRequest{ far, a, 0, 0 });
	CHECK(p3.mode == TripMode::none && (p3.reasons & trip_no_access_stop));
	const TripPlan p4 = planner.plan_one(ws, TripRequest{ a, other, 0, 0 });
	CHECK(p4.mode == TripMode::none && (p4.reasons & trip_transit_unreachable));
	// Пакетный расчёт даёт те же планы и счётчики причин.
	const std::vector<TripRequest> req{ { a, isolated, 1, 0 }, { a, far, 1, 0 }, { far, a, 0, 0 }, { a, other, 0, 0 } };
	std::vector<TripPlan> plans(req.size());
	PlanStats st;
	CHECK(planner.plan(req.data(), req.size(), plans.data(), nullptr, PlanOptions(), st).ok());
	CHECK(same_plan(plans[0], p1) && same_plan(plans[1], p2) && same_plan(plans[2], p3) && same_plan(plans[3], p4));
	CHECK(st.by_mode[size_t(TripMode::none)] == 4);
	// Неполный вход: ссылка вне сети — ошибка, а не падение.
	const TripRequest bad{ a, 999, 0, 0 };
	CHECK(planner.plan(&bad, 1, plans.data(), nullptr, PlanOptions(), st).code == StatusCode::invalid_argument);
	RouteNetwork broken = b.net;
	broken.pos_stop[0] = 999;
	CHECK(finalize_route_network(broken).code == StatusCode::invalid_argument);
	// Испорченные смещения CSR и непредставимые времена отклоняются до обхода, без чтения за массивом.
	RouteNetwork csr = b.net;
	csr.car_first = { 0, 2, 1, csr.car_first[3], csr.car_first[4] };
	CHECK(finalize_route_network(csr).code == StatusCode::invalid_argument);
	RouteNetwork routes = b.net;
	routes.route_first = { 0, 100, 2, 4 };
	CHECK(finalize_route_network(routes).code == StatusCode::invalid_argument);
	RouteNetwork slow = b.net;
	slow.params.walk_speed_mps = 0.001;  // подход на радиус — больше 65 535 с: в u16 плана не помещается
	slow.params.walk_only_max_s = 0;
	CHECK(finalize_route_network(slow).code == StatusCode::invalid_argument);
	RouteNetwork unfinished;
	TripPlanner none;
	CHECK(none.build(unfinished).code == StatusCode::invalid_state);
}

void test_ch_random() {
	for (uint64_t seed = 1; seed <= 6; ++seed) {
		RngDraws draws(rng_stream_key(seed, RngStream::population), 0, 99, 0);
		auto below = [&](uint32_t n) { return draws.below(n); };
		Builder b;
		const uint32_t n = 120 + below(80);
		for (uint32_t i = 0; i < n; ++i) {
			b.node(below(1000), below(1000));
		}
		const uint32_t edges = n * 2;
		for (uint32_t e = 0; e < edges; ++e) {
			const uint32_t a = below(n), c = below(n);
			if (a != c) {
				// Малые веса дают много равных путей.
				b.road(a, c, 1 + below(seed % 2 == 0 ? 5 : 500), below(3) == 0);
			}
		}
		b.stop(0, 0);
		b.stop(1, 0);
		b.route(0, { 0, 1 }, 10);
		CHECK(b.finish());
		CarRouter ch;
		CHECK(ch.build(b.net).ok());
		CarQuery q;
		ch.prepare(q);
		int bad = 0;
		std::vector<uint32_t> arcs;
		for (uint32_t s = 0; s < n; ++s) {
			for (uint32_t t = 0; t < n; ++t) {
				const uint32_t d = ch.query_path(q, s, t, arcs);
				uint64_t sum = 0;
				for (uint32_t k : arcs) {
					sum += b.net.car_ds[k];
				}
				const bool ok = d == car_dijkstra(b.net, s, t) &&
						(d == kCarUnreachable || (sum == d && arcs_chain(b.net, arcs, s, t)));
				bad += ok ? 0 : 1;
			}
		}
		CHECK(bad == 0);
		// Повторное построение даёт ту же иерархию и те же пути.
		CarRouter again;
		CHECK(again.build(b.net).ok());
		CarQuery q2;
		again.prepare(q2);
		std::vector<uint32_t> arcs2;
		for (uint32_t s = 0; s < n; s += 7) {
			for (uint32_t t = 0; t < n; t += 5) {
				ch.query_path(q, s, t, arcs);
				again.query_path(q2, s, t, arcs2);
				CHECK(arcs == arcs2);
			}
		}
		CHECK(again.shortcuts() == ch.shortcuts());
	}
}

// Дерево остановок против простой Дейкстры на двоичной куче (стоимость, номер узла) — порядок эталона
// #39: случайные сети со множеством равных стоимостей, перегонами от секунды до суток (дальше кольца
// корзин), штрафом загрузки, исключённым маршрутом и ранней остановкой по целям; буферы — общие.
void test_tree_against_heap() {
	RngDraws d(rng_stream_key(49, RngStream::population), 0, 5, 0);
	int bad = 0, compared = 0;
	for (int graph = 0; graph < 12; ++graph) {
		Builder b;
		b.net.headway_s = { 600, 20 };
		b.net.params.board_penalty_s = graph % 3 == 0 ? 0 : 180;
		b.building(0, 0, b.node(0, 0));
		const uint32_t stops = 60;
		for (uint32_t i = 0; i < stops; ++i) {
			b.stop(double(d.below(40)) * 25.0, double(d.below(40)) * 25.0);
		}
		for (int r = 0; r < 40; ++r) {
			std::vector<uint32_t> line;
			for (uint32_t n = 2 + d.below(8); n > 0; --n) {
				const uint32_t x = d.below(stops - 1);
				line.push_back(!line.empty() && x == line.back() ? stops - 1 : x);
			}
			const uint32_t kind = d.below(4);
			b.route(uint8_t(r % 2), line, kind == 0 ? 1 + d.below(3) : kind == 1 ? 4000 + d.below(200) : kind == 2 ? 86400 : 60);
		}
		CHECK(b.finish());
		const RouteNetwork &net = b.net;
		const uint32_t S = net.stop_count();
		std::vector<float> crowd(net.pos_count());
		for (float &x : crowd) {
			x = d.below(3) == 0 ? float(d.below(50)) / 10.0f : 0.0f;
		}
		TransitSearch search(net);
		std::vector<TransitSeed> seeds;
		for (int run = 0; run < 60; ++run) {
			transit_seeds(net, net.stop_pos[d.below(S)], 300.0, seeds);
			const float *penalty = run % 2 ? crowd.data() : nullptr;
			const uint32_t skip = run % 3 ? kRouteNone : d.below(net.route_count());
			std::vector<uint32_t> targets;
			for (uint32_t i = 0; i < S; ++i) {
				if (run % 4 != 0 || d.below(20) == 0) {
					targets.push_back(i);
				}
			}
			search.run(seeds, 0, run % 4 == 1 ? nullptr : &targets, penalty, skip);
			StopTree tree;  // сжатое дерево отвечает так же
			if (run % 4 == 1) {
				search.save(0, true, tree);
			}

			std::vector<uint64_t> cost(2 * size_t(S) + net.pos_count(), ~uint64_t(0)), time(cost.size(), 0);
			std::vector<uint32_t> pred(cost.size(), kRouteNone);
			std::set<std::pair<uint64_t, uint32_t>> queue;
			auto relax = [&](uint32_t v, uint64_t c, uint64_t t, uint32_t from) {
				if (c < cost[v]) {
					queue.erase({ cost[v], v });
					cost[v] = c;
					time[v] = t;
					pred[v] = from;
					queue.insert({ c, v });
				}
			};
			for (const TransitSeed &x : seeds) {
				relax(x.stop, x.walk_s, x.walk_s, kRouteNone);
			}
			while (!queue.empty()) {
				const auto [c, u] = *queue.begin();
				queue.erase(queue.begin());
				const uint64_t t = time[u];
				auto ride_cost = [&](uint32_t k) {
					return penalty == nullptr ? uint64_t(net.pos_ride_s[k])
											  : uint64_t(std::llround(double(net.pos_ride_s[k]) * (1.0 + double(penalty[k]))));
				};
				if (u < S) {
					for (uint32_t k = 0; k < net.pos_count(); ++k) {
						const uint32_t r = net.pos_route[k], h = net.route_headway(r, 0);
						if (net.pos_stop[k] == u && r != skip && k + 1 < net.route_first[r + 1]) {
							relax(2 * S + k + 1, c + h / 2 + ride_cost(k) + net.params.board_penalty_s, t + h / 2 + net.pos_ride_s[k], u);
						}
					}
				} else if (u < 2 * S) {
					relax(u - S, c, t, u);
					for (uint32_t i = net.transfer_first[u - S]; i < net.transfer_first[u - S + 1]; ++i) {
						relax(net.transfer_to[i], c + net.transfer_s[i], t + net.transfer_s[i], u);
					}
				} else {
					const uint32_t k = u - 2 * S, r = net.pos_route[k];
					if (k + 1 < net.route_first[r + 1]) {
						relax(u + 1, c + ride_cost(k), t + net.pos_ride_s[k], u);
					}
					relax(S + net.pos_stop[k], c, t, u);
				}
			}
			for (uint32_t x : targets) {
				const uint32_t end = S + x;
				if (search.reached(x) != (cost[end] != ~uint64_t(0)) || (run % 4 == 1 && tree.reached(x) != search.reached(x))) {
					++bad;
					continue;
				}
				if (!search.reached(x)) {
					continue;
				}
				++compared;
				TransitPath path;
				const bool fits = search.extract(x, path);
				bool same = search.alight_cost(x) == cost[end] && search.alight_time(x) == time[end];
				if (run % 4 == 1) {
					TransitPath packed;
					same = same && tree.reached(x) && tree.alight_cost(x) == cost[end] && tree.extract(x, packed) == fits &&
							packed.start_stop == path.start_stop && packed.core_s == path.core_s && packed.rides.size() == path.rides.size();
					for (size_t i = 0; same && i < path.rides.size(); ++i) {
						const TransitRide &p = path.rides[i], &q = packed.rides[i];
						same = p.route == q.route && p.board == q.board && p.alight == q.alight && p.walk_after_s == q.walk_after_s;
					}
				}
				// Те же посадки и выходы, что в цепочке предков: от конца к началу.
				uint32_t v = end;
				for (size_t i = path.rides.size(); same && i > 0; --i) {
					const TransitRide &ride = path.rides[i - 1];
					v = pred[v];
					same = v == 2 * S + net.route_first[ride.route] + ride.alight;
					while (same && v > 2 * S + net.route_first[ride.route] + ride.board + 1) {
						same = pred[v] == v - 1;
						v = pred[v];
					}
					v = pred[v];  // остановка посадки
					same = same && v == net.pos_stop[net.route_first[ride.route] + ride.board];
					v = i > 1 ? pred[v] : v;  // выход прежней поездки
				}
				bad += same && v == path.start_stop && pred[v] == kRouteNone ? 0 : 1;
			}
		}
	}
	CHECK(bad == 0 && compared > 10000);
}

// Ранняя остановка дерева по целям не меняет пути до целей.
void test_targeted_tree(const std::string &dir) {
	for (const char *name : { "mobility_edge", "mobility_mini" }) {
		Scene s;
		CHECK(load_scene(dir + "/" + name + "/scene.json", s));
		TransitSearch full(s.net), part(s.net);
		std::vector<TransitSeed> seeds;
		int bad = 0, compared = 0;
		for (uint32_t e = 0; e < s.net.endpoint_count(); ++e) {
			transit_seeds(s.net, s.net.endpoint_pos[e], s.net.params.access_radius_m * 2, seeds);
			for (uint32_t q = 0; q < s.net.period_count(); ++q) {
				full.run(seeds, q);
				for (uint32_t t = 0; t < s.net.stop_count(); ++t) {
					const std::vector<uint32_t> targets{ t, (t * 7 + e) % s.net.stop_count() };
					part.run(seeds, q, &targets);
					for (uint32_t x : targets) {
						if (full.reached(x) != part.reached(x)) {
							++bad;
							continue;
						}
						if (!full.reached(x)) {
							continue;
						}
						TransitPath a, b;
						full.extract(x, a);
						part.extract(x, b);
						++compared;
						bool same = a.start_stop == b.start_stop && a.core_s == b.core_s && a.rides.size() == b.rides.size() &&
								full.alight_cost(x) == part.alight_cost(x);
						for (size_t k = 0; same && k < a.rides.size(); ++k) {
							same = a.rides[k].route == b.rides[k].route && a.rides[k].board == b.rides[k].board &&
									a.rides[k].alight == b.rides[k].alight && a.rides[k].walk_after_s == b.rides[k].walk_after_s;
						}
						bad += same ? 0 : 1;
					}
				}
			}
		}
		CHECK(bad == 0 && compared > 0);
	}
}

// Кеш на случайных операциях против простой модели: найденная запись — та, что вставлена с этим ключом,
// закреплённые не пропадают, учтённая память не выше предела, пока закреплённых нет.
void test_cache_random() {
	RngDraws d(rng_stream_key(7, RngStream::population), 0, 77, 0);
	PathCache cache(PathCache::entry_bytes(3) * 300);
	std::map<std::pair<uint64_t, uint32_t>, uint32_t> model;  // ключ → core_s вставленного пути
	std::vector<uint32_t> pinned;
	int bad = 0;
	for (int step = 0; step < 60000; ++step) {
		PathKey k;
		k.origin = d.below(40);
		k.end_stop = d.below(40);
		k.period = uint8_t(d.below(2));
		k.tree = d.below(4) == 0 ? TransitTree::origin : TransitTree::cell;
		const uint32_t core = uint32_t(k.origin * 1000 + k.end_stop * 10 + k.period + (k.tree == TransitTree::origin ? 5 : 0));
		const auto mk = std::make_pair(k.origin << 8 | uint64_t(k.period) << 1 | uint64_t(k.tree), k.end_stop);
		const uint32_t op = d.below(10);
		if (op < 6) {
			TransitPath p;
			p.start_stop = k.end_stop;
			p.core_s = core;
			p.rides.resize(1 + d.below(4), TransitRide{ k.end_stop, 0, 1, 0 });
			const uint32_t slot = cache.insert(k, p);
			model[mk] = core;
			bad += cache.core_s(slot) == core && cache.key(slot) == k ? 0 : 1;
			if (d.below(20) == 0) {
				cache.pin(slot);
				pinned.push_back(slot);
			}
		} else if (op < 9) {
			const uint32_t slot = cache.find(k);
			if (slot != kRouteNone) {
				bad += cache.core_s(slot) == core && cache.key(slot) == k && model.count(mk) ? 0 : 1;
			}
		} else if (!pinned.empty()) {
			cache.unpin(pinned.back());
			pinned.pop_back();
		}
		for (uint32_t slot : pinned) {
			bad += cache.pins(slot) > 0 && cache.core_s(slot) == uint32_t(cache.key(slot).origin * 1000 +
					cache.key(slot).end_stop * 10 + cache.key(slot).period + (cache.key(slot).tree == TransitTree::origin ? 5 : 0)) ? 0 : 1;
		}
		if (pinned.empty()) {
			bad += cache.stats().bytes <= cache.limit_bytes() ? 0 : 1;
		}
	}
	CHECK(bad == 0);
	CHECK(cache.stats().evictions > 0 && cache.stats().entries > 0);
	CHECK(cache.allocated_bytes() > 0);

	// Серии путей разной длины: свободные участки пула входят в предел, пул уплотняется, и ёмкость
	// кеша не растёт сверх предела с запасом роста массивов.
	const uint64_t limit = uint64_t(1) << 20;
	PathCache series(limit);
	uint64_t worst = 0;
	bool within = true;
	for (uint32_t len = 1; len <= 20; ++len) {
		for (uint32_t i = 0; i < 40000; ++i) {
			PathKey k;
			k.origin = len;
			k.end_stop = i;
			TransitPath p;
			p.rides.assign(len, TransitRide{ i, 0, 1, 0 });
			const uint32_t slot = series.insert(k, p);
			within = within && series.stats().bytes <= limit && series.ride_count(slot) == len &&
					series.rides(slot)[len - 1].route == i;
		}
		worst = std::max(worst, series.allocated_bytes());
	}
	CHECK(within);
	CHECK(series.stats().compactions > 0);
	CHECK(worst < 2 * limit + (uint64_t(64) << 10));
}

// ---------- Кеш, потоки и порядок ----------

void test_cache_and_threads(const std::string &dir) {
	Scene s;
	CHECK(load_scene(dir + "/mobility_mini/scene.json", s));
	TripPlanner planner;
	CHECK(planner.build(s.net).ok());
	// Все пары зданий и входов во всех периодах, оба профиля.
	std::vector<TripRequest> req;
	for (uint32_t a = 0; a < s.net.endpoint_count(); ++a) {
		for (uint32_t b = 0; b < s.net.endpoint_count(); ++b) {
			for (uint32_t q = 0; q < s.net.period_count(); ++q) {
				if (a != b) {
					req.push_back(TripRequest{ a, b, uint8_t((a + b + q) % 2), uint8_t(q) });
				}
			}
		}
	}
	PathCache big;
	std::vector<TripPlan> base(req.size());
	PlanStats st;
	PlanOptions one;
	one.threads = 1;
	CHECK(planner.plan(req.data(), req.size(), base.data(), &big, one, st).ok());
	CHECK(st.by_mode[size_t(TripMode::transit)] > 0 && st.by_mode[size_t(TripMode::car)] > 0);
	CHECK(st.paths > 0 && big.stats().entries > 0 && big.stats().entries <= st.paths);
	// Число потоков и обратный порядок запросов не меняют планы; кеш получает те же записи.
	for (unsigned threads : { 2u, 3u, 8u }) {
		PathCache c;
		std::vector<TripRequest> rev(req.rbegin(), req.rend());
		std::vector<TripPlan> plans(req.size());
		PlanOptions o;
		o.threads = threads;
		CHECK(planner.plan(rev.data(), rev.size(), plans.data(), &c, o, st).ok());
		bool same = true;
		for (size_t i = 0; i < req.size(); ++i) {
			same = same && same_plan(plans[req.size() - 1 - i], base[i]);
		}
		CHECK(same);
		CHECK(c.stats().entries == big.stats().entries);
	}
	// Малый предел: записи вытесняются, закреплённые остаются; вытесненный путь восстанавливается тем же.
	RouteWorkspace ws(s.net);
	std::vector<size_t> transit;
	for (size_t i = 0; i < req.size(); ++i) {
		if (base[i].mode == TripMode::transit) {
			transit.push_back(i);
		}
	}
	CHECK(transit.size() > 4);
	PathCache small(PathCache::entry_bytes(2) * 2);  // две записи
	std::vector<TripPlan> plans(req.size());
	CHECK(planner.plan(req.data(), req.size(), plans.data(), &small, one, st).ok());
	CHECK(small.stats().evictions > 0 && small.stats().bytes <= small.limit_bytes());
	uint32_t active = kRouteNone;
	CHECK(planner.acquire_path(ws, req[transit[0]], plans[transit[0]], small, active).ok());
	const PathKey active_key = small.key(active);
	const TransitPath active_path = small.path(active);
	bool all_same = true;
	for (size_t i : transit) {
		uint32_t slot = kRouteNone;
		CHECK(planner.acquire_path(ws, req[i], plans[i], small, slot).ok());
		const uint32_t expected_slot = big.find(trip_path_key(s.net, req[i], base[i]));
		const TransitPath &a = small.path(slot);
		const TransitPath &e = big.path(expected_slot);
		bool same = a.start_stop == e.start_stop && a.core_s == e.core_s && a.rides.size() == e.rides.size();
		for (size_t k = 0; same && k < a.rides.size(); ++k) {
			same = a.rides[k].route == e.rides[k].route && a.rides[k].board == e.rides[k].board &&
					a.rides[k].alight == e.rides[k].alight && a.rides[k].walk_after_s == e.rides[k].walk_after_s;
		}
		all_same = all_same && same;
		small.unpin(slot);
		// Активная поездка не теряет путь, пока её запись закреплена.
		CHECK(small.key(active) == active_key && small.path(active).core_s == active_path.core_s);
	}
	CHECK(all_same);
	CHECK(small.pins(active) == 1);
	small.unpin(active);
	CHECK(small.stats().pinned == 0);
	// Все записи закреплены — предел временно превышается, это отмечается в статистике.
	PathCache tiny(1);
	uint32_t s1 = kRouteNone, s2 = kRouteNone;
	CHECK(planner.acquire_path(ws, req[transit[0]], plans[transit[0]], tiny, s1).ok());
	CHECK(planner.acquire_path(ws, req[transit.back()], plans[transit.back()], tiny, s2).ok());
	CHECK(tiny.stats().over_limit > 0 && tiny.stats().evictions == 0);
	tiny.unpin(s1);
	tiny.unpin(s2);
}

// ---------- Мини-город пакета ----------

void test_package(const std::string &fixture) {
	CityData city;
	const Status loaded = load_city_package(fixture, city);
	CHECK(loaded.ok());
	if (!loaded.ok()) {
		std::fprintf(stderr, "%s\n", loaded.message.c_str());
		return;
	}
	for (int pass = 0; pass < 2; ++pass) {
		RouteNetwork net;
		const Status built = build_route_network(city, net);
		CHECK(built.ok());
		if (!built.ok()) {
			std::fprintf(stderr, "%s\n", built.message.c_str());
			return;
		}
		if (pass == 1) {
			// В мини-городе пешком почти всегда быстрее: без поездок только пешком раскрываются и пути транспорта.
			net.params.walk_only_max_s = 0;
			CHECK(finalize_route_network(net).ok());
		}
		CHECK(net.buildings == city.table(TableId::buildings).rows());
		CHECK(net.endpoint_count() == net.buildings + city.table(TableId::gateways).rows());
		CHECK(net.period_count() == city.periods().size());
		TripPlanner planner;
		CHECK(planner.build(net).ok());
		std::vector<TripRequest> req;
		for (uint32_t a = 0; a < net.endpoint_count(); ++a) {
			for (uint32_t b = 0; b < net.endpoint_count(); ++b) {
				for (uint32_t q = 0; q < net.period_count(); ++q) {
					if (a != b) {
						req.push_back(TripRequest{ a, b, uint8_t(q % 2), uint8_t(q) });
					}
				}
			}
		}
		std::vector<TripPlan> plans(req.size());
		PathCache cache;
		PlanStats st;
		CHECK(planner.plan(req.data(), req.size(), plans.data(), &cache, PlanOptions(), st).ok());
		RouteWorkspace ws(net);
		const auto car = city.table(TableId::road_arcs).column<uint8_t>("car");
		const auto to = city.table(TableId::road_arcs).column<uint32_t>("to");
		int bad = 0;
		for (size_t i = 0; i < req.size(); ++i) {
			TripGeometry geo;
			if (!planner.expand(ws, req[i], plans[i], cache, geo).ok()) {
				++bad;
				continue;
			}
			for (uint32_t k : geo.car_arcs) {
				bad += car[k] ? 0 : 1;  // только дуги, проезжаемые машиной в своём направлении
			}
			for (size_t k = 0; k + 1 < geo.car_arcs.size(); ++k) {
				// конец дуги — начало следующей (узлы пакета)
				const uint32_t next = geo.car_arcs[k + 1];
				const uint32_t head = to[geo.car_arcs[k]];
				const auto offset = city.table(TableId::road_nodes).column<uint32_t>("arc_offset");
				bad += (next >= offset[head] && next < offset[head + 1]) ? 0 : 1;
			}
			CHECK(same_plan(planner.plan_one(ws, req[i]), plans[i]));
		}
		CHECK(bad == 0);
		CHECK(pass == 0 || st.by_mode[size_t(TripMode::transit)] > 0);
		std::printf("мини-город пакета: %zu поездок, машина %llu, транспорт %llu, пешком %llu, нет пути %llu\n", req.size(),
				(unsigned long long)st.by_mode[size_t(TripMode::car)], (unsigned long long)st.by_mode[size_t(TripMode::transit)],
				(unsigned long long)st.by_mode[size_t(TripMode::walk)], (unsigned long long)st.by_mode[size_t(TripMode::none)]);
	}
}

} // namespace

int main(int argc, char **argv) {
	if (argc < 3) {
		std::fprintf(stderr, "запуск: mesim_route_tests <tests/scenarios> <tests/fixtures/sim_mini>\n");
		return 2;
	}
	const std::string scenarios = argv[1];
	test_oneway_and_bridge();
	test_transfer_and_equal_paths();
	test_end_stop_needs_alight();
	test_no_path_reasons();
	test_ch_random();
	test_scene(scenarios, "mobility_edge");
	test_scene(scenarios, "mobility_mini");
	test_scene(scenarios, "mobility_reroute");
	test_demand_headways(scenarios);
	test_reroute_group(scenarios);
	test_tree_against_heap();
	test_targeted_tree(scenarios);
	test_cache_random();
	test_cache_and_threads(scenarios);
	test_package(argv[2]);
	std::printf("route_tests: %d проверок, %d ошибок\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
