// Планирование поездок (#42): выбор вида по docs/mobility.md и эталону #39, пакетный расчёт по
// ячейкам начала пути в нескольких потоках, кеш путей транспорта и раскрытие пути в географию.

#include "mesim/trip_planner.h"

#include "parallel.h"
#include "worker_pool.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <memory>
#include <utility>

namespace mesim {

namespace {

const char *const kTripModeNames[] = { "none", "walk", "car", "transit", "cordon" };

struct GroupItem {
	uint64_t key;
	uint32_t period;
	uint32_t index;
	bool operator<(const GroupItem &o) const {
		return key != o.key ? key < o.key : period != o.period ? period < o.period : index < o.index;
	}
};

// Группы подряд идущих элементов с одинаковыми (ключ, период): границы [first[g], first[g + 1]).
std::vector<size_t> group_bounds(const std::vector<GroupItem> &items) {
	std::vector<size_t> first;
	for (size_t i = 0; i < items.size(); ++i) {
		if (i == 0 || items[i].key != items[i - 1].key || items[i].period != items[i - 1].period) {
			first.push_back(i);
		}
	}
	first.push_back(items.size());
	return first;
}

// Путь дерева до конечной остановки, разобранный один раз на группу; start_stop = kRouteNone —
// путь не помещается в запись кеша.
uint32_t memo_path(RouteWorkspace &ws, uint32_t end_stop) {
	uint32_t &at = ws.memo_at[end_stop];
	if (at == kRouteNone) {
		at = uint32_t(ws.memo_stops.size());
		ws.memo_stops.push_back(end_stop);
		if (ws.memo.size() <= at) {
			ws.memo.emplace_back();
		}
		ws.memo_kept.resize(at + 1);
		ws.memo_kept[at] = 0;
		if (!ws.transit.extract(end_stop, ws.memo[at])) {
			ws.memo[at].start_stop = kRouteNone;
		}
	}
	return at;
}

void memo_reset(RouteWorkspace &ws) {
	for (uint32_t stop : ws.memo_stops) {
		ws.memo_at[stop] = kRouteNone;
	}
	ws.memo_stops.clear();
}

// Остановки выхода, нужные поездкам группы: дерево можно остановить, когда они просмотрены.
void add_targets(RouteWorkspace &ws, const RouteNetwork &net, const RoutePoint &to) {
	transit_end_stops(net, to, ws.ends);
	for (const auto &e : ws.ends) {
		ws.targets.push_back(e.first);
	}
}

double cell_radius(const RouteParams &p) {
	return p.access_radius_m + p.cell_size_m * std::sqrt(2.0) / 2.0;
}

constexpr size_t kGroupBatch = 4096;

} // namespace

const char *trip_mode_name(TripMode mode) {
	return kTripModeNames[size_t(mode)];
}

PathKey trip_path_key(const RouteNetwork &net, const TripRequest &request, const TripPlan &plan) {
	PathKey k;
	k.tree = plan.tree;
	k.origin = tree_kind(plan.tree) == TransitTree::cell ? cell_key(net, net.endpoint_pos[request.from]) : request.from;
	k.end_stop = plan.end_stop;
	k.period = plan.period;
	return k;
}

Status TripPlanner::build(const RouteNetwork &net) {
	net_ = nullptr;
	if (!net.finalized) {
		return Status::error(StatusCode::invalid_state, "планировщик поездок: сеть маршрутов не проверена");
	}
	crowd_.clear();
	tag_ = 0;
	Status st = car_.build(net);
	if (st.ok()) {
		net_ = &net;
	}
	return st;
}

Status TripPlanner::set_crowding(std::vector<float> crowd) {
	if (net_ == nullptr) {
		return Status::error(StatusCode::invalid_state, "планировщик поездок: сеть не задана");
	}
	if (!crowd.empty() && crowd.size() != size_t(net_->period_count()) * net_->pos_count()) {
		return Status::error(StatusCode::invalid_argument, "штраф загрузки: нужен размер периоды × позиции маршрутов");
	}
	for (float x : crowd) {
		if (!(x >= 0.0f) || !(x <= 1000.0f)) {
			return Status::error(StatusCode::invalid_argument, "штраф загрузки вне [0, 1000]");
		}
	}
	crowd_ = std::move(crowd);
	return Status::success();
}

TripPlanner::Car TripPlanner::car_trip(CarQuery &q, const TripRequest &r) const {
	Car c;
	const uint32_t a = net_->endpoint_depart[r.from];
	const uint32_t b = net_->endpoint_arrive[r.to];
	if (a == kRouteNone || b == kRouteNone) {
		c.reasons = trip_car_unattached;
		return c;
	}
	c.ds = car_.query(q, a, b);
	if (c.ds == kCarUnreachable) {
		c.reasons = trip_car_unreachable;
	}
	return c;
}

template <typename Tree>
bool TripPlanner::path_from_tree(const Tree &tree, RouteWorkspace &ws, const RoutePoint &to, uint32_t &end_stop, uint32_t &egress_s,
		uint8_t &reasons) const {
	transit_end_stops(*net_, to, ws.ends);
	if (ws.ends.empty()) {
		reasons |= trip_no_egress_stop;
		return false;
	}
	uint64_t best = 0;
	end_stop = kRouteNone;
	for (const auto &[stop, d] : ws.ends) {
		if (!tree.reached(stop)) {
			continue;
		}
		const uint32_t egress = route_walk_s(net_->params, d);
		const uint64_t total = tree.alight_cost(stop) + egress;
		if (end_stop == kRouteNone || total < best || (total == best && stop < end_stop)) {
			best = total;
			end_stop = stop;
			egress_s = egress;
		}
	}
	if (end_stop == kRouteNone) {
		reasons |= trip_transit_unreachable;
		return false;
	}
	return true;
}

// Профиль «автомобиль» едет на машине, если путь есть. Иначе пешком, если не дольше walk_only_max_s и
// не медленнее транспорта; иначе транспортом; иначе пешком до walk_fallback_max_s; иначе нет пути.
TripPlan TripPlanner::choose(const TripRequest &r, const Car &car, bool transit, uint32_t transit_s, uint32_t access_s,
		uint32_t egress_s, uint32_t end_stop, TransitTree tree, uint8_t reasons) const {
	const RouteNetwork &net = *net_;
	TripPlan p;
	p.period = r.period;
	p.reasons = uint8_t(reasons | (r.car ? car.reasons : 0));
	if (r.car && car.ds != kCarUnreachable) {
		p.mode = TripMode::car;
		p.time_s = car_seconds(car.ds) + (net.endpoint_parking[r.from] ? net.params.parking_s : 0) +
				(net.endpoint_parking[r.to] ? net.params.parking_s : 0);
		return p;
	}
	const uint32_t walk = route_walk_time(net, net.endpoint_pos[r.from], net.endpoint_pos[r.to]);
	if (walk <= net.params.walk_only_max_s && (!transit || walk <= transit_s)) {
		p.mode = TripMode::walk;
		p.time_s = walk;
		return p;
	}
	if (transit) {
		p.mode = TripMode::transit;
		p.time_s = transit_s;
		p.access_s = uint16_t(access_s);
		p.egress_s = uint16_t(egress_s);
		p.end_stop = end_stop;
		p.tree = tag_tree(tree, tag_);
		return p;
	}
	if (walk <= net.params.walk_fallback_max_s) {
		p.mode = TripMode::walk;
		p.time_s = walk;
		return p;
	}
	p.reasons |= trip_walk_too_long;
	return p;
}

TripPlan TripPlanner::plan_one(RouteWorkspace &ws, const TripRequest &r) const {
	const RouteNetwork &net = *net_;
	if (ws.car.df.size() != net.node_count()) {
		car_.prepare(ws.car);
	}
	const Car car = r.car ? car_trip(ws.car, r) : Car();
	if (r.car && car.ds != kCarUnreachable) {
		return choose(r, car, false, 0, 0, 0, kRouteNone, TransitTree::cell, 0);
	}
	const RoutePoint &origin = net.endpoint_pos[r.from];
	const RoutePoint &dest = net.endpoint_pos[r.to];
	uint8_t reasons = 0;
	TransitTree tree = TransitTree::cell;
	ws.bind(net);
	ws.targets.clear();
	add_targets(ws, net, dest);
	const RoutePoint center = cell_center(net, cell_key(net, origin));
	const bool usable = route_cell_usable(net, center, origin);
	bool ok = true;
	uint32_t end_stop = kRouteNone, egress = 0;
	TransitPath path;
	if (usable) {
		transit_seeds(net, center, cell_radius(net.params), ws.seeds);
		ok = !ws.seeds.empty();
	}
	if (!ok) {
		reasons |= trip_no_access_stop;
	} else {
		if (usable) {
			ws.transit.run(ws.seeds, r.period, &ws.targets, crowd_row(r.period));
			ok = path_from_tree(ws.transit, ws, dest, end_stop, egress, reasons) && ws.transit.extract(end_stop, path);
		}
		if (!usable || (ok && route_walk_m(net, origin, net.stop_pos[path.start_stop]) > net.params.access_radius_m)) {
			tree = TransitTree::origin;
			reasons |= trip_origin_tree;
			transit_seeds(net, origin, net.params.access_radius_m, ws.seeds);
			ws.transit.run(ws.seeds, r.period, &ws.targets, crowd_row(r.period));
			ok = path_from_tree(ws.transit, ws, dest, end_stop, egress, reasons) && ws.transit.extract(end_stop, path);
		}
	}
	if (!ok && end_stop != kRouteNone) {
		reasons |= trip_transit_unreachable;  // путь не помещается в запись
	}
	uint32_t access = 0, total = 0;
	if (ok) {
		access = route_walk_time(net, origin, net.stop_pos[path.start_stop]);
		total = access + path.core_s + egress;
	}
	return choose(r, car, ok, total, access, egress, end_stop, tree, reasons);
}

void TripPlanner::reroute(RouteWorkspace &ws, uint32_t stop, uint32_t skip_route, uint8_t period, const uint32_t *to,
		size_t n, TripPlan *plans, TransitPath *paths) const {
	const RouteNetwork &net = *net_;
	ws.bind(net);
	transit_seeds(net, net.stop_pos[stop], net.params.access_radius_m, ws.seeds);
	ws.targets.clear();
	if (!ws.seeds.empty()) {
		for (size_t i = 0; i < n; ++i) {
			add_targets(ws, net, net.endpoint_pos[to[i]]);
		}
		if (!ws.targets.empty()) {
			ws.transit.run(ws.seeds, period, &ws.targets, crowd_row(period), skip_route);
		}
	}
	reroute_plans(ws.transit, !ws.seeds.empty(), ws, stop, period, to, n, plans, paths);
}

void TripPlanner::reroute_tree(RouteWorkspace &ws, uint32_t stop, uint32_t skip_route, uint8_t period, StopTree &out) const {
	const RouteNetwork &net = *net_;
	ws.bind(net);
	transit_seeds(net, net.stop_pos[stop], net.params.access_radius_m, ws.seeds);
	ws.transit.run(ws.seeds, period, nullptr, crowd_row(period), skip_route);
	ws.transit.save(period, !ws.seeds.empty(), out);
}

void TripPlanner::reroute(RouteWorkspace &ws, const StopTree &tree, uint32_t stop, uint8_t period, const uint32_t *to,
		size_t n, TripPlan *plans, TransitPath *paths) const {
	reroute_plans(tree, tree.seeded(), ws, stop, period, to, n, plans, paths);
}

// Планы новых путей от остановки stop по готовому дереву.
template <typename Tree>
void TripPlanner::reroute_plans(const Tree &tree, bool seeded, RouteWorkspace &ws, uint32_t stop, uint8_t period,
		const uint32_t *to, size_t n, TripPlan *plans, TransitPath *paths) const {
	const RouteNetwork &net = *net_;
	const RoutePoint &from = net.stop_pos[stop];
	for (size_t i = 0; i < n; ++i) {
		const RoutePoint &dest = net.endpoint_pos[to[i]];
		TransitPath &path = paths[i];
		path = TransitPath();
		uint8_t reasons = 0;
		uint32_t end_stop = kRouteNone, egress = 0, access = 0, total = 0;
		bool ok = false;
		if (!seeded) {
			reasons |= trip_no_access_stop;
		} else {
			// Без целей дерево не строилось: path_from_tree тогда отвечает «нет остановки у цели».
			ok = path_from_tree(tree, ws, dest, end_stop, egress, reasons) && tree.extract(end_stop, path);
			if (!ok && end_stop != kRouteNone) {
				reasons |= trip_transit_unreachable;  // путь не помещается в запись
			}
		}
		if (ok) {
			access = route_walk_time(net, from, net.stop_pos[path.start_stop]);
			total = access + path.core_s + egress;
		}
		TripPlan &p = plans[i];
		p = TripPlan();
		p.period = period;
		p.reasons = reasons;
		const uint32_t walk = route_walk_time(net, from, dest);
		if ((walk <= net.params.walk_only_max_s && (!ok || walk <= total)) || (!ok && walk <= net.params.walk_fallback_max_s)) {
			p.mode = TripMode::walk;
			p.time_s = walk;
		} else if (ok) {
			p.mode = TripMode::transit;
			p.time_s = total;
			p.access_s = uint16_t(access);
			p.egress_s = uint16_t(egress);
			p.end_stop = end_stop;
			p.tree = tag_tree(TransitTree::reroute, tag_);
		} else {
			p.reasons |= trip_walk_too_long;
		}
		if (p.mode != TripMode::transit) {
			path = TransitPath();
		}
	}
}

Status TripPlanner::plan(const TripRequest *requests, size_t n, TripPlan *out, PathCache *cache,
		const PlanOptions &options, PlanStats &stats) const {
	stats = PlanStats();
	if (net_ == nullptr) {
		return Status::error(StatusCode::invalid_state, "планировщик поездок: сеть не построена");
	}
	const RouteNetwork &net = *net_;
	for (size_t i = 0; i < n; ++i) {
		const TripRequest &r = requests[i];
		if (r.from >= net.endpoint_count() || r.to >= net.endpoint_count() || r.period >= net.period_count()) {
			return Status::error(StatusCode::invalid_argument, "планировщик поездок: запрос вне сети");
		}
	}
	const size_t load_size = size_t(net.period_count()) * net.pos_count();
	if (options.segment_load != nullptr && options.segment_load->size() != load_size) {
		return Status::error(StatusCode::invalid_argument, "планирование: размер загрузки — периоды × позиции маршрутов");
	}
	const unsigned threads = options.pool != nullptr ? options.pool->size() : worker_threads(options.threads);
	std::vector<std::unique_ptr<RouteWorkspace>> own;
	std::vector<RouteWorkspace *> ws;
	if (options.pool != nullptr) {
		if (options.workspaces == nullptr || options.workspaces->size() < threads) {
			return Status::error(StatusCode::invalid_argument, "планировщик поездок: нужен буфер на каждый поток");
		}
		ws = *options.workspaces;
	}
	while (ws.size() < threads) {
		own.emplace_back(new RouteWorkspace(net));
		ws.push_back(own.back().get());
	}
	auto each = [&](size_t count, size_t chunk, auto &&f) {
		if (options.pool == nullptr) {
			parallel_for(count, threads, chunk, f);
			return;
		}
		options.pool->run(count, chunk, [&](size_t a, size_t b, unsigned w) {
			for (size_t i = a; i < b; ++i) {
				f(i, w);
			}
		});
	};
	for (RouteWorkspace *w : ws) {
		w->bind(net);
	}
	stats.trips = n;
	auto cancelled = [&options]() { return options.cancel != nullptr && options.cancel->load(std::memory_order_relaxed); };
	const Status cancel_status = Status::error(StatusCode::cancelled, "Планирование поездок прервано");

	// 1. Машина для профиля «автомобиль»; кто без пути на машине — к транспорту и пешком.
	auto t0 = std::chrono::steady_clock::now();
	std::vector<Car> cars(n);
	each(n, std::min<size_t>(1024, n / (size_t(threads) * 4) + 1), [&](size_t i, unsigned w) {
		if (!requests[i].car) {
			return;
		}
		if (ws[w]->car.df.size() != net.node_count()) {
			car_.prepare(ws[w]->car);
		}
		cars[i] = car_trip(ws[w]->car, requests[i]);
	});
	std::vector<GroupItem> items;
	std::vector<uint8_t> need_origin(n, 0);
	for (size_t i = 0; i < n; ++i) {
		const TripRequest &r = requests[i];
		if (r.car) {
			++stats.car_queries;
		}
		if (r.car && cars[i].ds != kCarUnreachable) {
			out[i] = choose(r, cars[i], false, 0, 0, 0, kRouteNone, TransitTree::cell, 0);
		} else {
			const uint64_t key = cell_key(net, net.endpoint_pos[r.from]);
			if (route_cell_usable(net, cell_center(net, key), net.endpoint_pos[r.from])) {
				items.push_back(GroupItem{ key, r.period, uint32_t(i) });
			} else {
				need_origin[i] = 1;
			}
		}
	}
	stats.car_s = seconds_since(t0);

	// Пути для кеша по группам: (ключ, путь) в порядке групп и конечных остановок.
	using Found = std::vector<std::pair<PathKey, TransitPath>>;
	auto keep = [&](RouteWorkspace &s, Found &found, const PathKey &key, uint32_t memo) {
		if (!s.memo_kept[memo]) {
			s.memo_kept[memo] = 1;
			found.emplace_back(key, s.memo[memo]);
		}
	};
	auto flush = [&](std::vector<Found> &found) {
		const auto t = std::chrono::steady_clock::now();
		for (Found &f : found) {
			std::sort(f.begin(), f.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
			for (const auto &[key, path] : f) {
				cache->insert(key, path);
				++stats.paths;
			}
			Found().swap(f);
		}
		stats.cache_s += seconds_since(t);
	};
	const bool fill = cache != nullptr && options.fill_cache;
	// Загрузка перегонов по потокам; сливается в конце.
	std::vector<std::vector<uint32_t>> loads(options.segment_load != nullptr ? threads : 0);
	auto add_load = [&](unsigned w, uint32_t period, const TransitPath &path) {
		std::vector<uint32_t> &l = loads[w];
		if (l.empty()) {
			l.assign(load_size, 0);
		}
		uint32_t *row = l.data() + size_t(period) * net.pos_count();
		for (const TransitRide &ride : path.rides) {
			const uint32_t first = net.route_first[ride.route];
			for (uint32_t pos = ride.board; pos < ride.alight; ++pos) {
				++row[first + pos];
			}
		}
	};

	// 2. Деревья ячеек начала пути: одно на (ячейка, период), группы — в порядке ключей.
	t0 = std::chrono::steady_clock::now();
	std::sort(items.begin(), items.end());
	std::vector<size_t> bounds = group_bounds(items);
	const size_t groups = bounds.size() - 1;
	stats.cell_trees = groups;
	std::vector<uint64_t> settled(threads, 0);
	for (size_t g0 = 0; g0 < groups; g0 += kGroupBatch) {
		if (cancelled()) {
			return cancel_status;
		}
		const size_t g1 = std::min(groups, g0 + kGroupBatch);
		std::vector<Found> found(g1 - g0);
		each(g1 - g0, 1, [&](size_t gi, unsigned w) {
			RouteWorkspace &s = *ws[w];
			const size_t a = bounds[g0 + gi], b = bounds[g0 + gi + 1];
			const uint64_t key = items[a].key;
			const uint32_t period = items[a].period;
			transit_seeds(net, cell_center(net, key), cell_radius(net.params), s.seeds);
			const bool seeded = !s.seeds.empty();
			if (seeded) {
				s.targets.clear();
				for (size_t j = a; j < b; ++j) {
					add_targets(s, net, net.endpoint_pos[requests[items[j].index].to]);
				}
				s.transit.run(s.seeds, period, &s.targets, crowd_row(period));
				settled[w] += s.transit.settled();
			}
			for (size_t j = a; j < b; ++j) {
				const uint32_t i = items[j].index;
				const TripRequest &r = requests[i];
				const RoutePoint &origin = net.endpoint_pos[r.from];
				uint8_t reasons = 0;
				uint32_t end_stop = kRouteNone, egress = 0, memo = kRouteNone;
				const TransitPath *path = nullptr;
				bool ok = false;
				if (!seeded) {
					reasons |= trip_no_access_stop;
				} else if (path_from_tree(s.transit, s, net.endpoint_pos[r.to], end_stop, egress, reasons)) {
					memo = memo_path(s, end_stop);
					path = &s.memo[memo];
					ok = path->start_stop != kRouteNone;
					if (!ok) {
						reasons |= trip_transit_unreachable;  // не помещается в запись
					}
				}
				if (ok && route_walk_m(net, origin, net.stop_pos[path->start_stop]) > net.params.access_radius_m) {
					need_origin[i] = 1;
					continue;
				}
				uint32_t access = 0, total = 0;
				if (ok) {
					access = route_walk_time(net, origin, net.stop_pos[path->start_stop]);
					total = access + path->core_s + egress;
				}
				out[i] = choose(r, cars[i], ok, total, access, egress, end_stop, TransitTree::cell, reasons);
				if (!loads.empty() && out[i].mode == TripMode::transit) {
					add_load(w, period, s.memo[memo]);
				}
				if (fill && out[i].mode == TripMode::transit) {
					keep(s, found[gi], PathKey{ key, end_stop, uint8_t(period), tag_tree(TransitTree::cell, tag_) }, memo);
				}
			}
			memo_reset(s);
		});
		if (fill) {
			flush(found);
		}
	}
	stats.cell_s = seconds_since(t0);

	// 3. Деревья от самой точки начала: начальная остановка дерева ячейки дальше радиуса подхода.
	t0 = std::chrono::steady_clock::now();
	items.clear();
	for (size_t i = 0; i < n; ++i) {
		if (need_origin[i]) {
			items.push_back(GroupItem{ requests[i].from, requests[i].period, uint32_t(i) });
		}
	}
	std::vector<uint8_t>().swap(need_origin);
	std::sort(items.begin(), items.end());
	bounds = group_bounds(items);
	const size_t origin_groups = bounds.size() - 1;
	stats.origin_trees = origin_groups;
	for (size_t g0 = 0; g0 < origin_groups; g0 += kGroupBatch) {
		if (cancelled()) {
			return cancel_status;
		}
		const size_t g1 = std::min(origin_groups, g0 + kGroupBatch);
		std::vector<Found> found(g1 - g0);
		each(g1 - g0, 1, [&](size_t gi, unsigned w) {
			RouteWorkspace &s = *ws[w];
			const size_t a = bounds[g0 + gi], b = bounds[g0 + gi + 1];
			const uint32_t from = uint32_t(items[a].key);
			const uint32_t period = items[a].period;
			const RoutePoint &origin = net.endpoint_pos[from];
			transit_seeds(net, origin, net.params.access_radius_m, s.seeds);
			s.targets.clear();
			for (size_t j = a; j < b; ++j) {
				add_targets(s, net, net.endpoint_pos[requests[items[j].index].to]);
			}
			s.transit.run(s.seeds, period, &s.targets, crowd_row(period));
			settled[w] += s.transit.settled();
			for (size_t j = a; j < b; ++j) {
				const uint32_t i = items[j].index;
				const TripRequest &r = requests[i];
				uint8_t reasons = trip_origin_tree;
				uint32_t end_stop = kRouteNone, egress = 0, memo = kRouteNone;
				bool ok = path_from_tree(s.transit, s, net.endpoint_pos[r.to], end_stop, egress, reasons);
				if (ok) {
					memo = memo_path(s, end_stop);
					if (s.memo[memo].start_stop == kRouteNone) {
						ok = false;
						reasons |= trip_transit_unreachable;
					}
				}
				uint32_t access = 0, total = 0;
				if (ok) {
					const TransitPath &path = s.memo[memo];
					access = route_walk_time(net, origin, net.stop_pos[path.start_stop]);
					total = access + path.core_s + egress;
				}
				out[i] = choose(r, cars[i], ok, total, access, egress, end_stop, TransitTree::origin, reasons);
				if (!loads.empty() && out[i].mode == TripMode::transit) {
					add_load(w, period, s.memo[memo]);
				}
				if (fill && out[i].mode == TripMode::transit) {
					keep(s, found[gi], PathKey{ from, end_stop, uint8_t(period), tag_tree(TransitTree::origin, tag_) }, memo);
				}
			}
			memo_reset(s);
		});
		if (fill) {
			flush(found);
		}
	}
	stats.origin_s = seconds_since(t0);
	for (uint64_t x : settled) {
		stats.tree_settled += x;
	}
	for (const std::vector<uint32_t> &l : loads) {
		for (size_t k = 0; k < l.size(); ++k) {
			(*options.segment_load)[k] += l[k];
		}
	}
	for (size_t i = 0; i < n; ++i) {
		++stats.by_mode[size_t(out[i].mode)];
		for (int bit = 0; bit < 8; ++bit) {
			if (out[i].reasons & (1u << bit)) {
				++stats.reasons[bit];
			}
		}
	}
	return Status::success();
}

bool TripPlanner::rebuild(RouteWorkspace &ws, const TripRequest &r, const TripPlan &plan, TransitPath &out) const {
	const RouteNetwork &net = *net_;
	const RoutePoint &origin = net.endpoint_pos[r.from];
	ws.bind(net);
	if (tree_kind(plan.tree) == TransitTree::cell) {
		transit_seeds(net, cell_center(net, cell_key(net, origin)), cell_radius(net.params), ws.seeds);
	} else {
		transit_seeds(net, origin, net.params.access_radius_m, ws.seeds);
	}
	if (plan.end_stop >= net.stop_count()) {
		return false;
	}
	ws.targets.assign(1, plan.end_stop);
	ws.transit.run(ws.seeds, plan.period, &ws.targets, crowd_row(plan.period));
	return plan.end_stop < net.stop_count() && ws.transit.reached(plan.end_stop) && ws.transit.extract(plan.end_stop, out);
}

Status TripPlanner::acquire_path(RouteWorkspace &ws, const TripRequest &request, const TripPlan &plan, PathCache &cache,
		uint32_t &slot) const {
	slot = kRouteNone;
	if (plan.mode != TripMode::transit || tree_kind(plan.tree) == TransitTree::reroute) {
		return Status::error(StatusCode::invalid_argument, "путь в кеше по запросу есть только у плана поездки транспортом");
	}
	const PathKey key = trip_path_key(*net_, request, plan);
	slot = cache.find(key);
	if (slot == kRouteNone) {
		TransitPath path;
		if (!rebuild(ws, request, plan, path)) {
			return Status::error(StatusCode::invalid_state, "путь поездки не восстанавливается деревом");
		}
		slot = cache.insert(key, path);
	}
	cache.pin(slot);
	return Status::success();
}

Status TripPlanner::expand_car(RouteWorkspace &ws, const RoutePoint &from, const RoutePoint &to, uint32_t a, uint32_t b,
		uint32_t extra_s, uint32_t time_s, TripGeometry &out) const {
	const RouteNetwork &net = *net_;
	if (ws.car.df.size() != net.node_count()) {
		car_.prepare(ws.car);
	}
	std::vector<uint32_t> arcs;
	const uint32_t ds = car_.query_path(ws.car, a, b, arcs);
	uint64_t sum = 0;
	for (uint32_t k : arcs) {
		sum += net.car_ds[k];
		out.car_arcs.push_back(net.car_source[k]);
	}
	if (ds == kCarUnreachable || sum != ds || car_seconds(ds) + extra_s != time_s) {
		return Status::error(StatusCode::invalid_state, "путь машины не согласован с планом");
	}
	TripLeg leg;
	leg.kind = LegKind::car;
	leg.first = uint32_t(out.points.size());
	leg.duration_s = time_s;
	out.points.push_back(from);
	out.points.push_back(net.node_pos[a]);
	for (uint32_t k : arcs) {
		out.points.push_back(net.node_pos[net.car_to[k]]);
	}
	out.points.push_back(to);
	leg.count = uint32_t(out.points.size()) - leg.first;
	out.legs.push_back(leg);
	out.time_s += time_s;
	return Status::success();
}

Status TripPlanner::expand(RouteWorkspace &ws, const TripRequest &r, const TripPlan &plan, PathCache &cache,
		TripGeometry &out) const {
	const RouteNetwork &net = *net_;
	out = TripGeometry();
	const RoutePoint &from = net.endpoint_pos[r.from];
	const RoutePoint &to = net.endpoint_pos[r.to];
	auto leg = [&](LegKind kind, uint32_t duration) {
		TripLeg l;
		l.kind = kind;
		l.first = uint32_t(out.points.size());
		l.duration_s = duration;
		out.legs.push_back(l);
		out.time_s += duration;
		return &out.legs.back();
	};
	auto add = [&](const RoutePoint &p) {
		out.points.push_back(p);
		++out.legs.back().count;
	};
	switch (plan.mode) {
		case TripMode::none:
		case TripMode::cordon:
			return Status::success();
		case TripMode::walk:
			leg(LegKind::walk, plan.time_s);
			add(from);
			add(to);
			break;
		case TripMode::car: {
			const uint32_t parking = (net.endpoint_parking[r.from] ? net.params.parking_s : 0) +
					(net.endpoint_parking[r.to] ? net.params.parking_s : 0);
			const Status st = expand_car(ws, from, to, net.endpoint_depart[r.from], net.endpoint_arrive[r.to], parking, plan.time_s, out);
			if (!st.ok()) {
				return st;
			}
			break;
		}
		case TripMode::transit: {
			uint32_t slot = kRouteNone;
			Status st = acquire_path(ws, r, plan, cache, slot);
			if (!st.ok()) {
				return st;
			}
			const TransitPath path = cache.path(slot);
			cache.unpin(slot);
			expand_transit(from, to, path, plan.access_s, plan.egress_s, plan.period, out);
			break;
		}
	}
	if (out.time_s != plan.time_s) {
		return Status::error(StatusCode::invalid_state, "раскрытый путь не совпадает со временем плана");
	}
	return Status::success();
}

void TripPlanner::expand_transit(const RoutePoint &from, const RoutePoint &to, const TransitPath &path, uint32_t access_s,
		uint32_t egress_s, uint8_t period, TripGeometry &out) const {
	const RouteNetwork &net = *net_;
	auto leg = [&](LegKind kind, uint32_t duration) {
		TripLeg l;
		l.kind = kind;
		l.first = uint32_t(out.points.size());
		l.duration_s = duration;
		out.legs.push_back(l);
		out.time_s += duration;
		return &out.legs.back();
	};
	auto add = [&](const RoutePoint &p) {
		out.points.push_back(p);
		++out.legs.back().count;
	};
	leg(LegKind::walk, access_s);
	add(from);
	add(net.stop_pos[path.start_stop]);
	for (size_t i = 0; i < path.rides.size(); ++i) {
		const TransitRide &ride = path.rides[i];
		const uint32_t first = net.route_first[ride.route];
		uint32_t duration = net.route_headway(ride.route, period) / 2;
		for (uint32_t k = first + ride.board; k < first + ride.alight; ++k) {
			duration += net.pos_ride_s[k];
		}
		TripLeg *l = leg(LegKind::ride, duration);
		l->route = ride.route;
		l->board = ride.board;
		l->alight = ride.alight;
		for (uint32_t k = first + ride.board; k <= first + ride.alight; ++k) {
			add(net.stop_pos[net.pos_stop[k]]);
		}
		const RoutePoint &off = net.stop_pos[net.pos_stop[first + ride.alight]];
		if (i + 1 < path.rides.size()) {
			const TransitRide &next = path.rides[i + 1];
			leg(LegKind::walk, ride.walk_after_s);
			add(off);
			add(net.stop_pos[net.pos_stop[net.route_first[next.route] + next.board]]);
		} else {
			leg(LegKind::walk, egress_s);
			add(off);
			add(to);
		}
	}
}

} // namespace mesim
