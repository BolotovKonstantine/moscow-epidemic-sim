// Тесты кордона ядра (#144, #145, docs/cordon.md) сверх сцены cordon_mini (transmission_tests): геометрия зон против
// перебора; мини-город с зонами, постами и очередями — никто не проходит границу мимо поста, пост не быстрее
// заданного, жители сохраняются, а число потоков, порции времени и способ расчёта расстояний ничего не меняют.
// Запуск: mesim_cordon_tests <каталог tests/fixtures/sim_mini>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "mesim/cordon.h"
#include "mesim/geometry.h"
#include "mesim/mobility.h"
#include "mesim/rng.h"
#include "mini_world.h"

using namespace mesim;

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

constexpr uint32_t kDay = kSecondsPerDay;
constexpr uint32_t kHour = 3600;

struct Dice {
	uint32_t id;
	uint32_t n = 0;
	double operator()(double a, double b) { return a + (b - a) * double(RngDraws(77, id, 0, 0, n++).next_u32()) / 4294967296.0; }
};

double cross(const RoutePoint &a, const RoutePoint &b, const RoutePoint &p) {
	return (b.x - a.x) * (p.y - a.y) - (b.y - a.y) * (p.x - a.x);
}

// Проходит ли отрезок внутри многоугольника — по точкам вдоль него.
bool enters(const Polygon &zone, const RoutePoint &a, const RoutePoint &b) {
	for (int i = 1; i < 400; ++i) {
		const double t = i / 400.0;
		const RoutePoint p{ a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t };
		bool deep = true;
		for (size_t k = 0; k < zone.size(); ++k) {
			const RoutePoint &u = zone[k], &v = zone[(k + 1) % zone.size()];
			deep = deep && cross(u, v, p) / route_distance(u, v) > 1e-6;
		}
		if (deep) {
			return true;
		}
	}
	return false;
}

Polygon box(double x0, double y0, double x1, double y1) {
	return convex_hull({ { x0, y0 }, { x1, y0 }, { x1, y1 }, { x0, y1 } });
}

void test_geometry() {
	int crossed = 0;
	for (uint32_t k = 0; k < 400; ++k) {
		Dice dice{ k };
		std::vector<RoutePoint> points;
		for (int i = 0; i < 3 + int(k % 14); ++i) {
			points.push_back({ dice(-500, 500), dice(-500, 500) });
		}
		const Polygon zone = convex_hull(points);
		CHECK(zone.size() >= 3 && polygon_area(zone) > 0.0);
		for (const RoutePoint &p : points) {
			bool in = true;
			for (size_t i = 0; i < zone.size(); ++i) {
				in = in && cross(zone[i], zone[(i + 1) % zone.size()], p) > -1e-6;
			}
			CHECK(in);
		}
		RoutePoint a, b;
		do {
			a = { dice(-900, 900), dice(-900, 900) };
		} while (polygon_inside(zone, a));
		do {
			b = { dice(-900, 900), dice(-900, 900) };
		} while (polygon_inside(zone, b));
		const WalkZone walk(zone);
		const bool through = enters(zone, a, b);
		CHECK(!through || walk.crosses(a, b));
		if (!through) {
			continue;
		}
		++crossed;
		// Кратчайший путь по вершинам, не заходящий внутрь.
		std::vector<RoutePoint> nodes = zone;
		nodes.push_back(a);
		nodes.push_back(b);
		std::vector<double> d(nodes.size(), 1e18);
		std::vector<uint8_t> done(nodes.size(), 0);
		d[zone.size()] = 0.0;
		for (size_t round = 0; round < nodes.size(); ++round) {
			size_t u = nodes.size();
			for (size_t i = 0; i < nodes.size(); ++i) {
				if (!done[i] && (u == nodes.size() || d[i] < d[u])) {
					u = i;
				}
			}
			done[u] = 1;
			for (size_t v = 0; v < nodes.size(); ++v) {
				if (v != u && !enters(zone, nodes[u], nodes[v])) {
					d[v] = std::min(d[v], d[u] + route_distance(nodes[u], nodes[v]));
				}
			}
		}
		CHECK(std::fabs(polygon_around(zone, a, b) - d[zone.size() + 1]) < 1e-3);
	}
	CHECK(crossed > 50);
	// Несколько зон: общий путь по вершинам всех зон против того же перебора.
	int joint = 0;
	for (uint32_t k = 0; k < 300; ++k) {
		Dice dice{ 1000 + k };
		RouteNetwork net;
		std::vector<WalkZone> zones;
		for (int z = 0; z < 2 + int(k % 3); ++z) {
			std::vector<RoutePoint> points;
			for (int i = 0; i < 6; ++i) {
				points.push_back({ 600.0 * z + dice(-280, 280), dice(-500, 500) });
			}
			zones.push_back(WalkZone(convex_hull(points)));
		}
		const RoutePoint a{ dice(-600, -300), dice(-300, 300) }, b{ 600.0 * double(zones.size()) + dice(-280, 0), dice(-300, 300) };
		route_set_zones(net, zones);
		const auto open = [&](const RoutePoint &u, const RoutePoint &v) {
			return std::none_of(zones.begin(), zones.end(), [&](const WalkZone &z) { return enters(z.polygon, u, v); });
		};
		joint += std::count_if(zones.begin(), zones.end(), [&](const WalkZone &z) { return enters(z.polygon, a, b); }) > 1;
		std::vector<RoutePoint> nodes;
		for (const WalkZone &z : zones) {
			nodes.insert(nodes.end(), z.polygon.begin(), z.polygon.end());
		}
		nodes.push_back(a);
		nodes.push_back(b);
		std::vector<double> d(nodes.size(), 1e18);
		d[nodes.size() - 2] = 0.0;
		for (bool better = true; better;) {
			better = false;
			for (size_t u = 0; u < nodes.size(); ++u) {
				for (size_t v = 0; v < nodes.size(); ++v) {
					const double via = d[u] + route_distance(nodes[u], nodes[v]);
					if (via < d[v] - 1e-9 && open(nodes[u], nodes[v])) {
						d[v] = via;
						better = true;
					}
				}
			}
		}
		// Перебор смотрит на точки через несколько метров и может не заметить срезанный угол в сантиметры.
		const double walk = route_walk_m(net, a, b);
		CHECK(walk >= d.back() - 1e-6 && walk < d.back() + 0.05);
	}
	CHECK(joint > 50);
	{
		RouteNetwork net;
		route_set_zones(net, { WalkZone(box(-1200, -1000, -800, 1000)), WalkZone(box(800, -1000, 1200, 1000)) });
		CHECK(std::fabs(route_walk_m(net, { -2000, 0 }, { 2000, 0 }) - (2400.0 + 2.0 * std::hypot(800.0, 1000.0))) < 1e-9);
	}
	const Polygon left = convex_hull({ { 0, 0 }, { 10, 0 }, { 10, 10 }, { 0, 10 } }), right = convex_hull({ { 11, 0 }, { 20, 0 }, { 20, 10 }, { 11, 10 } });
	const Polygon touching = convex_hull({ { 10, 5 }, { 15, 5 }, { 15, 9 } });
	CHECK(!polygons_overlap(left, right) && polygons_overlap(left, touching) && polygons_overlap(left, left));
}

// ---------- Мини-город ----------

struct Plan {
	std::vector<CordonZone> zones;          // зона 0 действует [day, 5 day), зона 1 — [2 day, 4 day)
	std::vector<CordonPost> posts;
	std::vector<std::pair<uint32_t, uint32_t>> span;  // когда пост берёт новые поездки
};

struct Outcome {
	std::vector<uint64_t> hashes;
	std::vector<LogRecord> log;
	MobilityStats stats;
	Cordons::Stats cordons;
	int caught = 0;  // следующие посещения тех, кого кордон застал в гостях, жителей-часов
};

// Зона 0 — дома 1 и 2 (почти все жители) и узел 2, через границу идут улицы 1–2 и 2–3; зона 1 — рядом, место 13 и
// узел 1 с улицей 1–2, внешний узел которой лежит в зоне 0. Из дома на место 13 проходят два поста.
Plan make_plan(const mini_world::World &w) {
	Plan plan;
	plan.zones = { { 0, box(35950, 36500, 36300, 36900) }, { 1, box(35300, 36000, 35900, 37000) } };
	auto add = [&](uint32_t zone, uint32_t a, uint32_t b, uint32_t from, uint32_t to) {
		CordonPost post;
		post.decree = zone;
		CHECK(cordon_site(w.net, plan.zones[zone].polygon, a, b, post.site));
		plan.posts.push_back(post);
		plan.span.push_back({ from, to });
	};
	const uint32_t noon = 2 * kDay + 9 * kHour;
	add(0, 1, 2, 0, UINT32_MAX);
	add(0, 3, 2, 0, noon);  // закрывается, а на той же улице уже открыт другой
	add(0, 3, 2, noon - 2 * kHour, UINT32_MAX);
	add(1, 1, 2, 0, UINT32_MAX);
	PostSite none;
	CHECK(!cordon_site(w.net, plan.zones[0].polygon, 2, 5, none));  // односторонняя
	CHECK(!cordon_site(w.net, plan.zones[0].polygon, 6, 7, none));  // границу не пересекает
	CHECK(cordon_sites(w.net, plan.zones[0].polygon).size() == 2 && cordon_sites(w.net, plan.zones[1].polygon).size() == 1);
	return plan;
}

struct Run {
	mini_world::World &w;
	const Plan &plan;
	uint32_t days;
	uint32_t service_s, patience_s;
	unsigned threads;
	uint32_t step;
	uint32_t batch_cars;
	bool watch;  // проверять каждого жителя каждый час
	uint32_t ahead = 0;     // за сколько часов готовить смену; 0 — считать её целиком в свою секунду
	uint32_t wrong = 0;     // каждые столько часов на пять минут готовить другую смену: мэр передумал
	uint32_t enter = kDay;  // ввод зоны 0; другое время — вечером, одна зона, люди ещё в гостях
};

// Расписание мини-города, но с since ходят в другой жилой дом на своей стороне: место посещений там одно, за границей.
struct Neighbours : Schedule {
	const mini_world::World &w;
	const Polygon &zone;
	uint32_t since;
	Neighbours(const mini_world::World &w, const Polygon &zone, uint32_t since) : w(w), zone(zone), since(since) {}
	bool next_trip(uint32_t id, bool at_home, uint32_t t, ScheduledTrip &out) const override {
		return w.schedule.next_trip(id, at_home, t, out) && move(id, out);
	}
	bool after_arrival(uint32_t id, TripKind arrived, uint32_t now, uint32_t target, ScheduledTrip &out) const override {
		return w.schedule.after_arrival(id, arrived, now, target, out) && move(id, out);
	}
	bool move(uint32_t id, ScheduledTrip &out) const {
		const uint32_t home = w.population.home[id];
		for (size_t i = 0; out.kind == TripKind::visit && out.time >= since && i < w.population.home.size(); ++i) {
			const uint32_t other = w.population.home[i];
			if (other != home && polygon_inside(zone, w.net.endpoint_pos[other]) == polygon_inside(zone, w.net.endpoint_pos[home])) {
				out.target = other;
				break;
			}
		}
		return true;
	}
};

Outcome run_city(const Run &run) {
	Outcome out;
	mini_world::World &w = run.w;
	const uint32_t n = uint32_t(w.population.persons());
	PathCache cache;
	Cordons cordons;
	Cordons::Rules rules;
	rules.service_s = run.service_s;
	rules.patience_s = run.patience_s;
	rules.batch_cars = run.batch_cars;
	rules.reuse = !run.watch;
	std::vector<uint64_t> pass((n + 63) / 64, 0);
	for (uint32_t id = 0; id < n; ++id) {
		pass[id >> 6] |= uint64_t(id % 3 != 0) << (id & 63);
	}
	w.trips.pop.cordons = &cordons;
	CHECK(cordons.init(w.planner, cache, w.trips.pop, rules, pass).ok());
	MobilityOptions options;
	options.horizon = run.days * kDay;
	options.threads = run.threads;
	options.log_all = true;
	options.keep_intervals = run.watch;
	MobilitySim sim;
	const Neighbours neighbours(w, run.plan.zones[0].polygon, run.enter);
	const Schedule &schedule = run.enter == kDay ? static_cast<const Schedule &>(w.schedule) : neighbours;
	const Status st = sim.init(w.planner, cache, w.fleet, mini_world::kSeed, w.trips.pop, schedule, options);
	CHECK(st.ok());
	CHECK(cordons.posts().empty() && cordons.current() == 0);
	std::vector<CordonZone> last;
	size_t read = 0;
	std::vector<uint32_t> departed(n, 0), outing(n, kRouteNone);  // начало текущей или последней поездки, вид
	std::vector<uint8_t> caught(n, 0);  // кордон застал в гостях за границей
	RouteWorkspace ws(w.net);
	auto active = [&](uint32_t zone, uint32_t t) { return zone == 0 ? t >= run.enter && t < 5 * kDay : run.enter == kDay && t >= 2 * kDay && t < 4 * kDay; };
	for (uint32_t t = 0; t < options.horizon;) {
		const uint32_t boundary = (t / 300 + 1) * 300;
		if (t % 300 == 0) {
			std::vector<CordonZone> zones;
			for (const CordonZone &z : run.plan.zones) {
				if (active(z.decree, t)) {
					zones.push_back(z);
				}
			}
			bool changed = zones.size() != last.size();
			for (size_t g = 0; g < run.plan.posts.size(); ++g) {
				if (cordons.posts().size() <= g) {
					cordons.add_post(run.plan.posts[g]);
				}
				CordonPost &post = cordons.posts()[g];
				const bool standing = active(post.decree, t);
				const bool accepting = standing && t >= run.plan.span[g].first && t < run.plan.span[g].second;
				changed = changed || standing != post.standing || accepting != post.accepting;
				post.standing = standing;
				post.accepting = accepting;
			}
			if (changed) {
				last = zones;
				sim.change_cordons(zones);
			}
		}
		if (run.ahead > 0 && t % 300 == 0) {
			const auto prepare = [&](uint32_t at) {
				std::vector<CordonZone> zones;
				std::vector<uint32_t> open;
				for (const CordonZone &z : run.plan.zones) {
					if (active(z.decree, at)) {
						zones.push_back(z);
					}
				}
				for (uint32_t g = 0; g < run.plan.posts.size(); ++g) {
					if (active(run.plan.posts[g].decree, at) && at >= run.plan.span[g].first && at < run.plan.span[g].second) {
						open.push_back(g);
					}
				}
				CHECK(sim.prepare_cordons(zones, open, (at - t + 299) / 300).ok());
			};
			for (uint32_t at : { kDay, 2 * kDay, 2 * kDay + 7 * kHour, 2 * kDay + 9 * kHour, 4 * kDay, 5 * kDay }) {
				if (at > t && at - t <= run.ahead * kHour) {
					prepare(run.wrong > 0 && t % (run.wrong * kHour) == 0 ? (at == 4 * kDay ? 3 * kDay : 4 * kDay + 1) : at);
					break;
				}
			}
		}
		const uint32_t to = std::min(boundary, t + run.step);
		const Status moved = sim.advance_to(to);
		CHECK(moved.ok());
		if (!moved.ok()) {
			std::fprintf(stderr, "%s\n", moved.message.c_str());
			break;
		}
		t = to;
		if (t % kHour != 0) {
			continue;
		}
		CHECK(sim.conserved() && sim.violation_count() == 0);
		out.hashes.push_back(sim.state_hash());
		for (uint32_t id = 0; id < n && run.enter != kDay; ++id) {
			TripRoute route;
			if (sim.where(id) != Whereabouts::visit || !sim.trip_route(id, ws, route).ok() || route.kind != TripKind::visit_back) {
				continue;
			}
			CHECK(route.from == sim.anchor(id).index);  // домой — от этого здания, а не от прошлого
			caught[id] = caught[id] || route.mode == TripMode::cordon;
			out.caught += caught[id] && route.mode != TripMode::cordon;
		}
		if (!run.watch) {
			continue;
		}
		const std::vector<LogRecord> &log = sim.log();
		for (; read < log.size(); ++read) {
			if (log[read].event == LogEvent::depart) {
				departed[log[read].id] = log[read].time;
				outing[log[read].id] = log[read].b;
			}
		}
		for (uint32_t id = 0; id < n; ++id) {
			TripRoute route;
			const Status drawn = sim.trip_route(id, ws, route);
			CHECK(drawn.ok());
			if (!drawn.ok()) {
				std::fprintf(stderr, "t=%u житель %u (%s, поездка %u): %s\n", t, id, whereabouts_name(sim.where(id)), uint32_t(route.kind), drawn.message.c_str());
				return out;
			}
			const Placement p = sim.placement(id);
			CHECK(p.along >= 0.0f && p.along <= 1.0f);
			if (sim.where(id) == Whereabouts::visit) {
				// Посещение, начатое при кордоне, — на своей стороне.
				const RoutePoint &home = w.net.endpoint_pos[w.population.home[id]], &there = w.net.endpoint_pos[sim.anchor(id).index];
				for (const CordonZone &z : last) {
					const bool since = departed[id] >= (z.decree == 0 ? kDay : 2 * kDay);
					CHECK(!since || polygon_inside(z.polygon, home) == polygon_inside(z.polygon, there));
				}
			}
		}
	}
	CHECK(cordons.current() == 0 && sim.post_status(0).waiting == 0);
	out.log = sim.log();
	out.stats = sim.stats();
	out.cordons = cordons.stats();
	if (!run.watch) {
		w.trips.pop.cordons = nullptr;
		return out;
	}

	// Проходы границы — по журналу: поездка на работу или с работы между сторонами идёт через столько постов,
	// сколько зон на границе, кроме начатых до кордона и отпущенных домой без контроля.
	auto crossings = [&](uint32_t id, uint32_t t) {
		uint32_t count = 0;
		const RoutePoint &a = w.net.endpoint_pos[w.population.home[id]], &b = w.net.endpoint_pos[w.trips.pop.place[id]];
		for (const CordonZone &z : run.plan.zones) {
			count += active(z.decree, t) && polygon_inside(z.polygon, a) != polygon_inside(z.polygon, b);
		}
		return count;
	};
	std::vector<uint32_t> start(n, 0), kind(n, kRouteNone), passes(n, 0), waiting(n, kRouteNone), left_at(n, 0);
	std::vector<uint8_t> free(n, 0);
	std::map<uint32_t, std::vector<uint32_t>> passed;  // пост → времена
	uint64_t through = 0, denied = 0, freed = 0, cancelled = 0;
	for (const LogRecord &r : out.log) {
		switch (r.event) {
			case LogEvent::free_way:
				free[r.id] = 1;
				++freed;
				break;
			case LogEvent::depart:
				start[r.id] = r.time;
				kind[r.id] = r.b;
				passes[r.id] = 0;
				break;
			case LogEvent::denied:
				++denied;
				CHECK(active(0, r.time) || active(1, r.time));
				CHECK(waiting[r.id] == kRouteNone);
				break;
			case LogEvent::post_queue:
				CHECK(waiting[r.id] == kRouteNone && !free[r.id]);
				waiting[r.id] = r.a;
				left_at[r.id] = r.time;
				break;
			case LogEvent::post_pass:
				CHECK(waiting[r.id] == r.a && r.time >= left_at[r.id]);
				waiting[r.id] = kRouteNone;
				++passes[r.id];
				passed[r.a].push_back(r.time);
				break;
			case LogEvent::post_cancel:
				CHECK(waiting[r.id] == r.a && r.time == left_at[r.id] + run.patience_s);
				CHECK(kind[r.id] == uint32_t(TripKind::outbound));
				waiting[r.id] = kRouteNone;
				++cancelled;
				break;
			case LogEvent::arrive: {
				const bool regular = kind[r.id] == uint32_t(TripKind::outbound) || kind[r.id] == uint32_t(TripKind::back);
				if (regular) {
					const uint32_t need = free[r.id] ? 0 : crossings(r.id, start[r.id]);
					CHECK(passes[r.id] == need);
					through += need > 0;
				} else if (kind[r.id] == uint32_t(TripKind::visit)) {
					CHECK(passes[r.id] == 0);
				}
				free[r.id] = 0;
				break;
			}
			default:
				break;
		}
	}
	for (uint32_t id = 0; id < n; ++id) {
		CHECK(waiting[id] == kRouteNone);
	}
	for (auto &[post, times] : passed) {
		const uint32_t end = run.plan.posts[post].decree == 0 ? 5 * kDay : 4 * kDay;
		std::sort(times.begin(), times.end());
		for (size_t i = 1; i < times.size(); ++i) {
			CHECK(times[i] >= end || times[i] >= times[i - 1] + run.service_s);
		}
	}
	// В закрытых остановках не садятся и не выходят те, кто выехал при кордоне.
	std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> trips;  // житель → (выезд, 1 — по правилам кордона)
	std::vector<uint8_t> loose(n, 0);
	for (const LogRecord &r : out.log) {
		loose[r.id] = r.event == LogEvent::free_way ? 1 : loose[r.id];
		if (r.event == LogEvent::depart) {
			trips[r.id].push_back({ r.time, loose[r.id] ? 0u : 1u });
			loose[r.id] = 0;
		}
	}
	uint64_t rides = 0;
	for (const PresenceInterval &x : sim.intervals()) {
		const auto &list = trips[x.id];
		auto it = std::upper_bound(list.begin(), list.end(), std::make_pair(x.board_t, 2u));
		CHECK(it != list.begin());
		const auto [t, strict] = *--it;
		for (const CordonZone &z : run.plan.zones) {
			if (strict && active(z.decree, t)) {
				const uint32_t first = w.net.route_first[x.route];
				CHECK(!polygon_inside(z.polygon, w.net.stop_pos[w.net.pos_stop[first + x.board_pos]]));
				CHECK(!polygon_inside(z.polygon, w.net.stop_pos[w.net.pos_stop[first + x.alight_pos]]));
				++rides;
			}
		}
	}
	std::printf("кордон, проверка %u с, терпение %u с: через посты %llu, отказов %llu, домой без контроля %llu, ушли из очереди %llu, "
				"рейсов при кордоне %llu, наибольшая очередь %llu, ждали %.1f мин в среднем; планов по границе %llu, в обход %llu\n",
			run.service_s, run.patience_s, (unsigned long long)through, (unsigned long long)denied, (unsigned long long)freed,
			(unsigned long long)cancelled, (unsigned long long)rides, (unsigned long long)out.stats.max_post_queue,
			double(out.stats.post_wait_s) / 60.0 / double(std::max<uint64_t>(1, out.stats.post_passed)),
			(unsigned long long)out.cordons.crossing, (unsigned long long)out.cordons.replanned);
	CHECK(through > 0 && denied > 0 && rides > 0);
	CHECK(denied == out.stats.denied && cancelled == out.stats.post_cancelled && freed == out.stats.free_ways);
	w.trips.pop.cordons = nullptr;
	return out;
}

void test_city(const std::string &fixture) {
	auto w = std::make_unique<mini_world::World>();
	PathCache cache;
	CrowdingReport report;
	const uint32_t days = 6;
	CHECK(mini_world::build_world(fixture, *w) && mini_world::plan_world(*w, cache, report, 0, days * kDay));
	if (g_failures > 0) {
		return;
	}
	const Plan plan = make_plan(*w);
	if (g_failures > 0) {
		return;
	}
	uint64_t cancelled = 0;
	for (const auto &[service, patience] : { std::pair<uint32_t, uint32_t>{ 9, 7200 }, { 240, 600 } }) {
		const Outcome base = run_city({ *w, plan, days, service, patience, 1, kHour, 1000000, true });
		cancelled += base.stats.post_cancelled;
		CHECK(base.stats.post_passed > 0);
		CHECK(run_city({ *w, plan, days, service, patience, 4, 300, 1000000, false, 0, 0, 2 * kDay + 19 * kHour }).caught > 0);
		for (const Run &mode : { Run{ *w, plan, days, service, patience, 4, 300, 1, false }, Run{ *w, plan, days, service, patience, 8, 47, 1000000, false },
					Run{ *w, plan, days, service, patience, 4, kHour, 1, false, 24 }, Run{ *w, plan, days, service, patience, 1, kHour, 1000000, false, 6, 2 } }) {
			const Outcome other = run_city(mode);
			CHECK(other.hashes == base.hashes && other.log.size() == base.log.size());
			CHECK(other.stats.post_wait_s == base.stats.post_wait_s && other.stats.max_post_queue == base.stats.max_post_queue);
			// Смены: ввод зоны 0, зоны 1, новый пост, снятие поста, снятие зоны 1; снятие последней готовить не нужно.
			CHECK(other.cordons.prepared == (mode.ahead > 0 ? 5u : 0u));
		}
	}
	CHECK(cancelled > 0);
}

} // namespace

int main(int argc, char **argv) {
	if (argc != 2) {
		std::fprintf(stderr, "Запуск: mesim_cordon_tests <каталог tests/fixtures/sim_mini>\n");
		return 2;
	}
	test_geometry();
	test_city(argv[1]);
	std::printf("%s: %d проверок кордона, %d ошибок\n", g_failures ? "FAIL" : "OK", g_checks, g_failures);
	return g_failures ? 1 : 0;
}
