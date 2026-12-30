// Пути при кордонах (#144). Правила — docs/cordon.md, порядок действий — эталон cordon_planner.gd.

#include "mesim/cordon.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <map>
#include <queue>
#include <string>
#include <tuple>
#include <utility>

#include "mesim/mobility.h"
#include "parallel.h"
#include "worker_pool.h"

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

namespace mesim {

namespace {

constexpr double kNodeGridM = 500.0;
constexpr size_t kPersonChunk = 4096;
constexpr size_t kMaxRegimes = 255;

// Кратчайшее время (дс) от источников до каждого узла; reverse — от каждого узла до источников.
struct ReverseArcs {
	std::vector<uint32_t> first, from, ds;
};

ReverseArcs reverse_arcs(const RouteNetwork &net) {
	ReverseArcs r;
	r.first.assign(size_t(net.node_count()) + 1, 0);
	r.from.resize(net.car_to.size());
	r.ds.resize(net.car_to.size());
	for (uint32_t v : net.car_to) {
		++r.first[v + 1];
	}
	for (uint32_t v = 0; v < net.node_count(); ++v) {
		r.first[v + 1] += r.first[v];
	}
	std::vector<uint32_t> fill(r.first.begin(), r.first.end() - 1);
	for (uint32_t u = 0; u < net.node_count(); ++u) {
		for (uint32_t k = net.car_first[u]; k < net.car_first[u + 1]; ++k) {
			const uint32_t at = fill[net.car_to[k]]++;
			r.from[at] = u;
			r.ds[at] = net.car_ds[k];
		}
	}
	return r;
}

void distances(const std::vector<uint32_t> &first, const std::vector<uint32_t> &to, const std::vector<uint32_t> &ds,
		const std::vector<std::pair<uint32_t, uint32_t>> &sources, std::vector<uint32_t> &d) {
	d.assign(first.size() - 1, kCarUnreachable);
	using Item = std::pair<uint32_t, uint32_t>;
	std::priority_queue<Item, std::vector<Item>, std::greater<Item>> q;
	for (const auto &[node, start] : sources) {
		if (start < d[node]) {
			d[node] = start;
			q.push({ start, node });
		}
	}
	while (!q.empty()) {
		const auto [dv, v] = q.top();
		q.pop();
		if (dv > d[v]) {
			continue;
		}
		for (uint32_t k = first[v]; k < first[v + 1]; ++k) {
			const uint32_t nd = dv + ds[k];
			if (nd < d[to[k]]) {
				d[to[k]] = nd;
				q.push({ nd, to[k] });
			}
		}
	}
}

uint32_t arc_between(const RouteNetwork &net, uint32_t a, uint32_t b) {
	const auto first = net.car_to.begin() + net.car_first[a], last = net.car_to.begin() + net.car_first[a + 1];
	const auto it = std::lower_bound(first, last, b);
	return it != last && *it == b ? uint32_t(it - net.car_to.begin()) : kRouteNone;
}

} // namespace

bool cordon_site(const RouteNetwork &net, const Polygon &polygon, uint32_t a, uint32_t b, PostSite &out) {
	if (a >= net.node_count() || b >= net.node_count() || a == b) {
		return false;
	}
	const uint32_t there = arc_between(net, a, b);
	if (there == kRouteNone || arc_between(net, b, a) == kRouteNone) {
		return false;  // улица односторонняя
	}
	const bool in = polygon_inside(polygon, net.node_pos[a]);
	if (in == polygon_inside(polygon, net.node_pos[b])) {
		return false;
	}
	out.inner = in ? a : b;
	out.outer = in ? b : a;
	const RoutePoint &p = net.node_pos[out.inner], &q = net.node_pos[out.outer];
	double t0, t1;
	const double u = polygon_clip(polygon, p, q, t0, t1) ? t1 : 0.0;
	const double v = std::min(1.0, u + 1.0 / route_distance(p, q));
	auto at = [&](double k) { return RoutePoint{ p.x + (q.x - p.x) * k, p.y + (q.y - p.y) * k }; };
	out.pos = at(u);
	out.out = at(v);
	out.edge_s = car_seconds(net.car_ds[there]);
	return true;
}

std::vector<PostSite> cordon_sites(const RouteNetwork &net, const Polygon &polygon) {
	std::vector<PostSite> out;
	const WalkZone zone(polygon);
	for (uint32_t u = 0; u < net.node_count(); ++u) {
		if (!zone.contains(net.node_pos[u])) {
			continue;
		}
		for (uint32_t k = net.car_first[u]; k < net.car_first[u + 1]; ++k) {
			PostSite site;
			if (!zone.contains(net.node_pos[net.car_to[k]]) && cordon_site(net, polygon, u, net.car_to[k], site)) {
				out.push_back(site);
			}
		}
	}
	return out;
}

// ---------- Сеть зон ----------

struct Cordons::Network {
	std::vector<CordonZone> zones;
	RouteNetwork net;
	TripPlanner planner;
	ReverseArcs back;
	std::vector<uint32_t> closed;  // убранные дуги обычной сети

	bool same(const std::vector<CordonZone> &other) const {
		return zones.size() == other.size() && std::equal(zones.begin(), zones.end(), other.begin(),
				[](const CordonZone &a, const CordonZone &b) { return a.decree == b.decree; });
	}
};

struct Cordons::Regime {
	std::shared_ptr<Network> network;
	std::vector<uint32_t> open;     // принимающие посты
	std::vector<CordonTrip> trips;
	// Планы, отличные от прежних: бит на номер плана и число битов перед каждым словом.
	std::vector<uint64_t> bits;
	std::vector<uint32_t> before;
	std::vector<TripPlan> plans;

	uint32_t find(uint32_t k) const {
		const size_t w = k >> 6;
		if (w >= bits.size() || ((bits[w] >> (k & 63)) & 1) == 0) {
			return kRouteNone;
		}
		uint32_t n = before[w];
		for (uint64_t x = bits[w] & ((uint64_t(1) << (k & 63)) - 1); x != 0; x &= x - 1) {
			++n;
		}
		return n;
	}
};

// Расстояния до постов и от них сразу для всех узлов; пустые — по запросу CH.
struct Cordons::Distances {
	std::vector<uint32_t> to_inner, from_outer, to_outer, from_inner;
};

Cordons::Cordons() = default;
Cordons::~Cordons() = default;

Status Cordons::init(const TripPlanner &planner, PathCache &cache, const MobilityPopulation &pop, const Rules &rules,
		const std::vector<uint64_t> &pass) {
	if (rules.service_s == 0 || rules.service_s > 3600 || rules.patience_s < kSecondsPerMinute || rules.patience_s > kSecondsPerDay) {
		return Status::error(StatusCode::invalid_argument, "Кордон: проверка от 1 с до часа, терпение от минуты до суток");
	}
	base_ = &planner;
	cache_ = &cache;
	pop_ = &pop;
	pass_ = &pass;
	rules_ = rules;
	base_endpoints_ = planner.network().endpoint_count();
	posts_.clear();
	zones_.clear();
	regimes_.clear();
	regimes_.emplace_back(new Regime());
	networks_.clear();
	current_ = 0;
	ever_ = false;
	stats_ = Stats();
	return Status::success();
}

uint32_t Cordons::add_post(const CordonPost &post) {
	posts_.push_back(post);
	for (const std::shared_ptr<Network> &n : networks_) {
		fit_posts(*n);
	}
	return uint32_t(posts_.size() - 1);
}

void Cordons::fit_posts(Network &n) const {
	RouteNetwork &net = n.net;
	for (size_t g = (net.endpoint_pos.size() - base_endpoints_) / 2; g < posts_.size(); ++g) {
		for (const RoutePoint &p : { posts_[g].site.pos, posts_[g].site.out }) {
			net.endpoint_pos.push_back(p);
			net.endpoint_depart.push_back(kRouteNone);
			net.endpoint_arrive.push_back(kRouteNone);
			net.endpoint_parking.push_back(0);
		}
	}
}

const RoutePoint &Cordons::point(uint32_t code) const {
	if (code < base_endpoints_) {
		return base_->network().endpoint_pos[code];
	}
	const PostSite &site = posts_[(code - base_endpoints_) / 2].site;
	return (code - base_endpoints_) % 2 == 1 ? site.out : site.pos;
}

uint32_t Cordons::side(const RoutePoint &p) const {
	return current_ == 0 ? kRouteNone : regimes_[current_]->network->net.side(p);
}

const TripPlanner &Cordons::planner(uint8_t regime) const {
	return regime == 0 ? *base_ : regimes_[regime]->network->planner;
}

const TripPlanner &Cordons::tagged(uint8_t tag) const {
	for (const std::shared_ptr<Network> &n : networks_) {
		if (n->planner.tag() == tag) {
			return n->planner;
		}
	}
	return *base_;
}

const TripPlan &Cordons::plan(uint8_t regime, uint32_t k) const {
	const uint32_t at = regimes_[regime]->find(k);
	return at == kRouteNone ? pop_->plans[k] : regimes_[regime]->plans[at];
}

bool Cordons::changed(uint8_t regime, uint32_t k) const {
	return regimes_[regime] != nullptr && regimes_[regime]->find(k) != kRouteNone;
}

const CordonTrip &Cordons::trip(uint8_t regime, const TripPlan &plan) const {
	return regimes_[regime]->trips[plan.end_stop];
}

uint32_t Cordons::time(uint32_t k) const {
	const TripPlan &p = plan(current_, k);
	return p.mode == TripMode::none ? pop_->plans[k].time_s : p.time_s;
}

// Обычная сеть без остановок зон, дуг и пересадок через границу. Номера остановок, маршрутов, позиций и узлов прежние.
Status Cordons::network(const std::vector<CordonZone> &zones, std::shared_ptr<Network> &out) {
	for (const std::shared_ptr<Network> &n : networks_) {
		if (n->same(zones)) {
			out = n;
			return Status::success();
		}
	}
	const auto start = std::chrono::steady_clock::now();
	uint8_t tag = 1;
	for (const std::shared_ptr<Network> &n : networks_) {
		tag = uint8_t(tag + (n->planner.tag() == tag ? 1 : 0));
	}
	if (tag > kMaxNetworkTag) {
		return Status::error(StatusCode::limit_exceeded, "Кордон: слишком много сочетаний зон сразу");
	}
	const RouteNetwork &base = base_->network();
	std::shared_ptr<Network> made = std::make_shared<Network>();
	made->zones = zones;
	made->net = base;
	RouteNetwork &net = made->net;
	for (const CordonZone &z : zones) {
		net.zones.push_back(WalkZone(z.polygon));
	}
	for (uint32_t s = 0; s < net.stop_count(); ++s) {
		if (net.side(net.stop_pos[s]) != kRouteNone) {
			net.stop_inside[s] = net.stop_board[s] = net.stop_alight[s] = 0;
		}
	}
	net.board_grid.build(net.stop_pos, net.stop_board, kNodeGridM);
	net.alight_grid.build(net.stop_pos, net.stop_alight, kNodeGridM);
	net.transfer_to.clear();
	net.transfer_s.clear();
	for (uint32_t s = 0; s < net.stop_count(); ++s) {
		net.transfer_first[s] = uint32_t(net.transfer_to.size());
		for (uint32_t i = base.transfer_first[s]; i < base.transfer_first[s + 1]; ++i) {
			const uint32_t other = base.transfer_to[i];
			if (net.stop_inside[s] && net.stop_inside[other] && !route_crosses(net, net.stop_pos[s], net.stop_pos[other])) {
				net.transfer_to.push_back(other);
				net.transfer_s.push_back(base.transfer_s[i]);
			}
		}
	}
	net.transfer_first[net.stop_count()] = uint32_t(net.transfer_to.size());
	std::vector<uint32_t> side(net.node_count());
	std::vector<uint8_t> out_arc(net.node_count(), 0), in_arc(net.node_count(), 0);
	for (uint32_t u = 0; u < net.node_count(); ++u) {
		side[u] = net.side(net.node_pos[u]);
	}
	net.car_to.clear();
	net.car_ds.clear();
	net.car_source.clear();
	for (uint32_t u = 0; u < net.node_count(); ++u) {
		net.car_first[u] = uint32_t(net.car_to.size());
		for (uint32_t k = base.car_first[u]; k < base.car_first[u + 1]; ++k) {
			out_arc[u] = in_arc[base.car_to[k]] = 1;
			if (side[u] != side[base.car_to[k]]) {
				made->closed.push_back(k);
				continue;
			}
			net.car_to.push_back(base.car_to[k]);
			net.car_ds.push_back(base.car_ds[k]);
			net.car_source.push_back(base.car_source[k]);
		}
	}
	net.car_first[net.node_count()] = uint32_t(net.car_to.size());
	// Здание, чей узел оказался по другую сторону границы, привязывается по обычному правилу к своей.
	std::vector<uint8_t> main_ok, depart_ok, arrive_ok;
	PointGrid nodes;
	uint32_t masks_side = 0;
	for (uint32_t e = 0; e < net.endpoint_count(); ++e) {
		const uint32_t at = net.side(net.endpoint_pos[e]);
		const uint32_t depart = net.endpoint_depart[e], arrive = net.endpoint_arrive[e];
		if ((depart == kRouteNone || side[depart] == at) && (arrive == kRouteNone || side[arrive] == at)) {
			continue;
		}
		if (nodes.empty()) {
			nodes.build(net.node_pos, {}, kNodeGridM);
		}
		if (main_ok.empty() || masks_side != at) {
			masks_side = at;
			main_ok.assign(net.node_count(), 0);
			depart_ok = arrive_ok = main_ok;
			for (uint32_t u = 0; u < net.node_count(); ++u) {
				if (side[u] == at) {
					const uint8_t use = net.node_use.empty() ? 3 : net.node_use[u];
					main_ok[u] = use & 1;
					depart_ok[u] = (use & 2) != 0 && out_arc[u];
					arrive_ok[u] = (use & 2) != 0 && in_arc[u];
				}
			}
		}
		auto pick = [&](const std::vector<uint8_t> &any) {
			double d = 0.0;
			const uint32_t main = nodes.nearest(net.endpoint_pos[e], &main_ok, d);
			return main != kRouteNone && d <= net.params.attach_radius_m ? main : nodes.nearest(net.endpoint_pos[e], &any, d);
		};
		if (depart != kRouteNone && side[depart] != at) {
			net.endpoint_depart[e] = pick(depart_ok);
		}
		if (arrive != kRouteNone && side[arrive] != at) {
			net.endpoint_arrive[e] = pick(arrive_ok);
		}
	}
	fit_posts(*made);
	Status st = made->planner.build(net);
	if (st.ok()) {
		st = made->planner.set_crowding(base_->crowding());
	}
	if (!st.ok()) {
		return st;
	}
	made->planner.set_tag(tag);
	made->back = reverse_arcs(net);
	networks_.push_back(made);
	std::sort(networks_.begin(), networks_.end(), [](const auto &a, const auto &b) { return a->planner.tag() < b->planner.tag(); });
	++stats_.networks;
	stats_.network_s += seconds_since(start);
	out = std::move(made);
	return Status::success();
}

Status Cordons::prepare(const std::vector<CordonZone> &zones) {
	std::shared_ptr<Network> made;
	return zones.empty() ? Status::success() : network(zones, made);
}

// Сети, по которым никто не едет.
void Cordons::drop_networks() {
	size_t keep = 0;
	for (std::shared_ptr<Network> &n : networks_) {
		if (n.use_count() == 1) {
			cache_->drop_tag(n->planner.tag());
			n.reset();
		} else {
			if (&networks_[keep] != &n) {
				networks_[keep] = std::move(n);
			}
			++keep;
		}
	}
	networks_.resize(keep);
}

Status Cordons::change(const std::vector<CordonZone> &zones, const uint8_t *where, const std::vector<uint8_t> &used, const Workers &workers) {
	zones_ = zones;
	// Прежний режим остаётся до следующей смены: по нему движение сравнивает планы и доезжают начатые поездки.
	for (size_t r = 1; r < regimes_.size(); ++r) {
		if (r != current_ && (r >= used.size() || !used[r])) {
			regimes_[r].reset();
		}
	}
	if (zones.empty()) {
		current_ = 0;
		drop_networks();
		return Status::success();
	}
	std::unique_ptr<Regime> made(new Regime());
	Status st = network(zones, made->network);
	if (!st.ok()) {
		return st;
	}
	drop_networks();
	for (uint32_t g = 0; g < posts_.size(); ++g) {
		if (posts_[g].accepting) {
			made->open.push_back(g);
		}
	}
	st = plan_regular(*made, where, workers);
	if (!st.ok()) {
		return st;
	}
	size_t slot = 1;
	while (slot < regimes_.size() && regimes_[slot] != nullptr) {
		++slot;
	}
	if (slot > kMaxRegimes) {
		return Status::error(StatusCode::limit_exceeded, "Кордон: слишком много смен постов за время одной поездки");
	}
	if (slot == regimes_.size()) {
		regimes_.emplace_back();
	}
	regimes_[slot] = std::move(made);
	current_ = uint8_t(slot);
	ever_ = true;
	return Status::success();
}

// ---------- Поездки ----------

namespace {

enum class Fate : uint8_t { keep, replan, cross };

// Задевает ли прежний план поездки на своей стороне зоны. Путь транспорта — из кеша или заново.
bool transit_touched(const RouteNetwork &net, const RoutePoint &from, const RoutePoint &to, const TransitRide *rides, size_t n) {
	RoutePoint at = from;
	for (size_t i = 0; i < n; ++i) {
		const uint32_t first = net.route_first[rides[i].route];
		const uint32_t board = net.pos_stop[first + rides[i].board], alight = net.pos_stop[first + rides[i].alight];
		if (net.side(net.stop_pos[board]) != kRouteNone || route_crosses(net, at, net.stop_pos[board]) ||
				net.side(net.stop_pos[alight]) != kRouteNone) {
			return true;
		}
		at = net.stop_pos[alight];
	}
	return route_crosses(net, at, to);
}

struct Classifier {
	const TripPlanner *base = nullptr;
	const TripPlanner *planner = nullptr;  // сети зон
	PathCache *cache = nullptr;
	// Время (дс) до закрытой дуги вместе с ней и от неё до узла в обычной сети; пустые — всегда запрос CH.
	const std::vector<uint32_t> *to_closed = nullptr, *from_closed = nullptr;

	Fate operator()(const TripRequest &r, const TripPlan &old, RouteWorkspace &ws, PathCacheDelta &delta) const {
		const RouteNetwork &net = planner->network();
		const RoutePoint &from = net.endpoint_pos[r.from], &to = net.endpoint_pos[r.to];
		const uint32_t side = net.side(from);
		if (side != net.side(to)) {
			return Fate::cross;
		}
		switch (old.mode) {
			case TripMode::car: {
				const RouteNetwork &plain = base->network();
				const uint32_t a = net.endpoint_depart[r.from], b = net.endpoint_arrive[r.to];
				if (a == kRouteNone || b == kRouteNone) {
					return Fate::replan;
				}
				const uint32_t parking = (net.endpoint_parking[r.from] ? net.params.parking_s : 0) +
						(net.endpoint_parking[r.to] ? net.params.parking_s : 0);
				if (to_closed != nullptr && a == plain.endpoint_depart[r.from] && b == plain.endpoint_arrive[r.to]) {
					const uint64_t x = (*to_closed)[a], y = (*from_closed)[b];
					if (x == kCarUnreachable || y == kCarUnreachable || (x + y + 5) / 10 + parking > old.time_s) {
						return Fate::keep;  // кратчайший путь закрытых дуг не касается
					}
				}
				if (ws.car.df.size() != net.node_count()) {
					planner->car().prepare(ws.car);
				}
				const uint32_t ds = planner->car().query(ws.car, a, b);
				return ds != kCarUnreachable && car_seconds(ds) + parking == old.time_s ? Fate::keep : Fate::replan;
			}
			case TripMode::walk:
				return side == kRouteNone && route_crosses(net, from, to) ? Fate::replan : Fate::keep;
			case TripMode::transit: {
				const uint32_t slot = cache->pin_shared(trip_path_key(base->network(), r, old), delta);
				if (slot != kRouteNone) {
					const bool touched = transit_touched(net, from, to, cache->rides(slot), cache->ride_count(slot));
					cache->unpin_shared(slot, delta);
					return touched ? Fate::replan : Fate::keep;
				}
				TransitPath path;
				const bool ok = base->rebuild_path(ws, r, old, path);
				return ok && !transit_touched(net, from, to, path.rides.data(), path.rides.size()) ? Fate::keep : Fate::replan;
			}
			default:
				return Fate::replan;
		}
	}
};

PlanOptions plan_options(const Cordons::Workers &workers) {
	PlanOptions options;
	options.pool = workers.pool;
	options.workspaces = workers.workspaces;
	return options;
}

} // namespace

Status Cordons::route(const std::vector<TripRequest> &requests, TripPlan *out, const Workers &workers) {
	PlanStats stats;
	const PlanOptions options = plan_options(workers);
	Status st = base_->plan(requests.data(), requests.size(), out, cache_, options, stats);
	if (!st.ok() || current_ == 0) {
		return st;
	}
	Regime &regime = *regimes_[current_];
	Classifier classify;
	classify.base = base_;
	classify.planner = &regime.network->planner;
	classify.cache = cache_;
	std::vector<uint8_t> fate(requests.size());
	std::vector<PathCacheDelta> delta(workers.pool->size());
	workers.pool->run(requests.size(), 16, [&](size_t a, size_t b, unsigned w) {
		for (size_t i = a; i < b; ++i) {
			fate[i] = uint8_t(classify(requests[i], out[i], *(*workers.workspaces)[w], delta[w]));
		}
	});
	for (PathCacheDelta &d : delta) {
		cache_->merge(d);
	}
	for (Fate kind : { Fate::replan, Fate::cross }) {
		std::vector<TripRequest> list;
		std::vector<size_t> index;
		for (size_t i = 0; i < requests.size(); ++i) {
			if (fate[i] == uint8_t(kind)) {
				list.push_back(requests[i]);
				index.push_back(i);
			}
		}
		std::vector<TripPlan> plans(list.size());
		st = kind == Fate::cross ? through_posts(regime, list, plans.data(), workers)
								 : regime.network->planner.plan(list.data(), list.size(), plans.data(), cache_, options, stats);
		if (!st.ok()) {
			return st;
		}
		for (size_t i = 0; i < index.size(); ++i) {
			out[index[i]] = plans[i];
		}
	}
	return Status::success();
}

// Новые планы регулярных поездок, которые задевают зону или пересекают границу.
Status Cordons::plan_regular(Regime &regime, const uint8_t *where, const Workers &workers) {
	const auto start = std::chrono::steady_clock::now();
	const MobilityPopulation &pop = *pop_;
	const RouteNetwork &plain = base_->network();
	Network &n = *regime.network;
	const RouteNetwork &net = n.net;
	std::vector<uint32_t> to_closed, from_closed;
	{
		const ReverseArcs back = reverse_arcs(plain);
		std::vector<std::pair<uint32_t, uint32_t>> tails, heads;
		std::vector<uint32_t> tail(plain.car_to.size());
		for (uint32_t u = 0; u < plain.node_count(); ++u) {
			std::fill(tail.begin() + plain.car_first[u], tail.begin() + plain.car_first[u + 1], u);
		}
		for (uint32_t k : n.closed) {
			tails.push_back({ tail[k], plain.car_ds[k] });
			heads.push_back({ plain.car_to[k], 0 });
		}
		workers.pool->run(2, 1, [&](size_t a, size_t b, unsigned) {
			for (size_t i = a; i < b; ++i) {
				if (i == 0) {
					distances(back.first, back.from, back.ds, tails, to_closed);
				} else {
					distances(plain.car_first, plain.car_to, plain.car_ds, heads, from_closed);
				}
			}
		});
	}
	Classifier classify;
	classify.base = base_;
	classify.planner = &n.planner;
	classify.cache = cache_;
	classify.to_closed = &to_closed;
	classify.from_closed = &from_closed;

	struct Item {
		uint32_t k;
		TripRequest request;
	};
	struct Found {
		std::vector<Item> replan, cross;
		std::vector<uint32_t> denied;
		PathCacheDelta delta;
	};
	std::vector<Found> found(workers.pool->size());
	workers.pool->run(pop.persons, kPersonChunk, [&](size_t begin, size_t end, unsigned w) {
		Found &f = found[w];
		for (size_t i = begin; i < end; ++i) {
			const uint32_t id = uint32_t(i);
			if (!has_regular_trips(pop, id)) {
				continue;
			}
			const uint32_t k = pop.plan_index[id];
			const uint32_t home = pop.home[id], place = pop.place[id];
			const bool cross = net.side(net.endpoint_pos[home]) != net.side(net.endpoint_pos[place]);
			const bool pass = (id >> 6) < pass_->size() && (((*pass_)[id >> 6] >> (id & 63)) & 1) != 0;
			for (uint32_t back = 0; back < 2; ++back) {
				const TripPlan &old = pop.plans[k + back];
				const TripRequest r{ back ? place : home, back ? home : place, pop.car[id], old.period };
				if (cross) {
					// Обратный путь без пропуска нужен лишь тому, кого кордон застал не дома.
					if (pass || (back && where != nullptr && where[id] != uint8_t(Whereabouts::home))) {
						f.cross.push_back({ k + back, r });
					} else {
						f.denied.push_back(k + back);
					}
				} else if (classify(r, old, *(*workers.workspaces)[w], f.delta) != Fate::keep) {
					f.replan.push_back({ k + back, r });
				}
			}
		}
	});
	std::vector<std::pair<uint32_t, TripPlan>> changed;
	for (Found &f : found) {
		cache_->merge(f.delta);
		TripPlan none;
		none.reasons = kNoPass;
		for (uint32_t k : f.denied) {
			none.period = pop.plans[k].period;
			changed.push_back({ k, none });
		}
		stats_.denied += f.denied.size();
	}
	for (bool cross : { false, true }) {
		std::vector<Item> items;
		for (Found &f : found) {
			std::vector<Item> &part = cross ? f.cross : f.replan;
			items.insert(items.end(), part.begin(), part.end());
			std::vector<Item>().swap(part);
		}
		std::sort(items.begin(), items.end(), [](const Item &a, const Item &b) { return a.k < b.k; });
		std::vector<TripRequest> requests;
		for (const Item &x : items) {
			requests.push_back(x.request);
		}
		std::vector<TripPlan> plans(items.size());
		PlanStats stats;
		const Status st = cross ? through_posts(regime, requests, plans.data(), workers)
								: n.planner.plan(requests.data(), requests.size(), plans.data(), cache_, plan_options(workers), stats);
		if (!st.ok()) {
			return st;
		}
		for (size_t i = 0; i < items.size(); ++i) {
			changed.push_back({ items[i].k, plans[i] });
		}
		(cross ? stats_.crossing : stats_.replanned) += items.size();
	}
	std::sort(changed.begin(), changed.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
	regime.bits.assign(pop.plan_count / 64 + 1, 0);
	regime.before.assign(regime.bits.size(), 0);
	regime.plans.reserve(changed.size());
	for (const auto &[k, plan] : changed) {
		regime.bits[k >> 6] |= uint64_t(1) << (k & 63);
		if ((k >> 6) + 1 < regime.before.size()) {
			++regime.before[(k >> 6) + 1];
		}
		regime.plans.push_back(plan);
	}
	for (size_t w = 1; w < regime.before.size(); ++w) {
		regime.before[w] += regime.before[w - 1];
	}
	stats_.plan_s += seconds_since(start);
	return Status::success();
}

// Через пост зоны начала и пост зоны цели: машина, если доедет, иначе пешком в зоне и любым видом снаружи.
// Наименьшая сумма времён, при равенстве — меньшие номера постов.
Status Cordons::through_posts(Regime &regime, const std::vector<TripRequest> &requests, TripPlan *out, const Workers &workers) {
	if (requests.empty()) {
		return Status::success();
	}
	const Network &n = *regime.network;
	const RouteNetwork &net = n.net;
	const size_t open = regime.open.size();
	std::vector<uint32_t> post_zone(open);
	for (size_t i = 0; i < open; ++i) {
		post_zone[i] = kRouteNone;
		for (uint32_t z = 0; z < n.zones.size(); ++z) {
			if (n.zones[z].decree == posts_[regime.open[i]].decree) {
				post_zone[i] = z;
			}
		}
	}
	auto posts_of = [&](uint32_t zone, std::vector<uint32_t> &list) {
		list.clear();
		if (zone == kRouteNone) {
			list.push_back(kRouteNone);
			return;
		}
		for (uint32_t i = 0; i < open; ++i) {
			if (post_zone[i] == zone) {
				list.push_back(i);
			}
		}
	};
	auto site = [&](uint32_t i) -> const PostSite & { return posts_[regime.open[i]].site; };
	size_t cars = 0;
	for (const TripRequest &r : requests) {
		cars += r.car;
	}
	std::vector<Distances> d(open);
	const bool batch = cars >= rules_.batch_cars;
	if (batch) {
		workers.pool->run(open * 4, 1, [&](size_t a, size_t b, unsigned) {
			for (size_t j = a; j < b; ++j) {
				Distances &x = d[j / 4];
				const PostSite &s = site(uint32_t(j / 4));
				const uint32_t node = j % 2 == 0 ? s.inner : s.outer;
				if (j % 4 < 2) {
					distances(n.back.first, n.back.from, n.back.ds, { { node, 0 } }, j % 2 == 0 ? x.to_inner : x.to_outer);
				} else {
					distances(net.car_first, net.car_to, net.car_ds, { { node, 0 } }, j % 2 == 0 ? x.from_inner : x.from_outer);
				}
			}
		});
	}
	// Участки машины: ребро поста проезжается половинами — до поста и после него.
	std::vector<CordonTrip> best(requests.size());
	std::vector<uint32_t> best_time(requests.size(), kRouteNone);
	workers.pool->run(requests.size(), 64, [&](size_t first, size_t last, unsigned w) {
		CarQuery &q = (*workers.workspaces)[w]->car;
		if (q.df.size() != net.node_count()) {
			n.planner.car().prepare(q);
		}
		std::vector<uint32_t> exits, entries;
		std::vector<uint32_t> known[4];  // запрос CH до каждого поста: начало → внутренний, внешний; внешний, внутренний → цель
		for (size_t i = first; i < last; ++i) {
			const TripRequest &r = requests[i];
			const uint32_t from = net.endpoint_depart[r.from], to = net.endpoint_arrive[r.to];
			if (!r.car || from == kRouteNone || to == kRouteNone) {
				continue;
			}
			const uint32_t a = net.side(net.endpoint_pos[r.from]), b = net.side(net.endpoint_pos[r.to]);
			posts_of(a, exits);
			posts_of(b, entries);
			if (!batch) {
				for (auto &list : known) {
					list.assign(open, kRouteNone);
				}
				auto drive = [&](uint32_t u, uint32_t v) { return n.planner.car().query(q, u, v); };
				for (uint32_t x : exits) {
					if (x != kRouteNone) {
						known[0][x] = drive(from, site(x).inner);
						known[2][x] = b == kRouteNone ? drive(site(x).outer, to) : kRouteNone;
					}
				}
				for (uint32_t y : entries) {
					if (y != kRouteNone) {
						known[1][y] = a == kRouteNone ? drive(from, site(y).outer) : kRouteNone;
						known[3][y] = drive(site(y).inner, to);
					}
				}
			}
			for (uint32_t x : exits) {
				for (uint32_t y : entries) {
					uint32_t ds[3];
					uint32_t legs = 0;
					if (x != kRouteNone) {
						ds[legs++] = batch ? d[x].to_inner[from] : known[0][x];
					}
					if (x != kRouteNone && y != kRouteNone) {
						ds[legs++] = batch ? d[x].from_outer[site(y).outer] : n.planner.car().query(q, site(x).outer, site(y).outer);
						ds[legs++] = batch ? d[y].from_inner[to] : known[3][y];
					} else if (x != kRouteNone) {
						ds[legs++] = batch ? d[x].from_outer[to] : known[2][x];
					} else {
						ds[legs++] = batch ? d[y].to_outer[from] : known[1][y];
						ds[legs++] = batch ? d[y].from_inner[to] : known[3][y];
					}
					if (std::any_of(ds, ds + legs, [](uint32_t v) { return v == kCarUnreachable; })) {
						continue;
					}
					CordonTrip t;
					t.legs = uint8_t(legs);
					const uint32_t via[2] = { x != kRouteNone ? x : y, x != kRouteNone && y != kRouteNone ? y : kRouteNone };
					uint32_t extra = net.endpoint_parking[r.from] ? net.params.parking_s : 0;
					uint32_t time = 0, at = r.from;
					for (uint32_t leg = 0; leg < legs; ++leg) {
						uint32_t half = 0, next_extra = 0, code = r.to;
						if (leg + 1 < legs) {
							const uint32_t edge = site(via[leg]).edge_s;
							half = edge / 2;
							next_extra = edge - half;
							t.post[leg] = regime.open[via[leg]];
							code = post_code(t.post[leg], false);
							time += rules_.service_s;
						} else {
							half = net.endpoint_parking[r.to] ? net.params.parking_s : 0;
						}
						t.request[leg] = TripRequest{ at, code, 1, r.period };
						t.leg[leg].mode = TripMode::car;
						t.leg[leg].period = r.period;
						t.leg[leg].time_s = extra + car_seconds(ds[leg]) + half;
						time += t.leg[leg].time_s;
						extra = next_extra;
						at = code;
					}
					if (time < best_time[i]) {
						best_time[i] = time;
						best[i] = t;
					}
				}
			}
		}
	});
	// Остальные — пешком до поста и от него; наружный участок планируется для каждого поста.
	struct Try {
		uint32_t i, x, y;
		uint32_t middle;
	};
	std::vector<Try> tries;
	std::vector<TripRequest> middle;
	std::map<std::tuple<uint32_t, uint32_t, uint8_t>, uint32_t> between;  // два поста: путь общий для всех
	std::vector<uint32_t> exits, entries;
	auto inner_walk = [&](const RoutePoint &a, const RoutePoint &b) { return route_walk_s(net.params, route_distance(a, b)); };
	for (uint32_t i = 0; i < requests.size(); ++i) {
		if (best_time[i] != kRouteNone) {
			continue;
		}
		const TripRequest &r = requests[i];
		posts_of(net.side(net.endpoint_pos[r.from]), exits);
		posts_of(net.side(net.endpoint_pos[r.to]), entries);
		for (uint32_t x : exits) {
			if (x != kRouteNone && inner_walk(net.endpoint_pos[r.from], site(x).pos) > net.params.walk_fallback_max_s) {
				continue;
			}
			for (uint32_t y : entries) {
				if (y != kRouteNone && inner_walk(site(y).pos, net.endpoint_pos[r.to]) > net.params.walk_fallback_max_s) {
					continue;
				}
				const TripRequest m{ x == kRouteNone ? r.from : post_code(regime.open[x], true),
					y == kRouteNone ? r.to : post_code(regime.open[y], true), 0, r.period };
				uint32_t at = uint32_t(middle.size());
				if (x != kRouteNone && y != kRouteNone) {
					at = between.emplace(std::make_tuple(x, y, r.period), at).first->second;
				}
				if (at == middle.size()) {
					middle.push_back(m);
				}
				tries.push_back({ i, x, y, at });
			}
		}
	}
	std::vector<TripPlan> plans(middle.size());
	PlanStats stats;
	const Status st = n.planner.plan(middle.data(), middle.size(), plans.data(), cache_, plan_options(workers), stats);
	if (!st.ok()) {
		return st;
	}
	for (const Try &t : tries) {
		const TripPlan &m = plans[t.middle];
		if (m.mode == TripMode::none) {
			continue;
		}
		const TripRequest &r = requests[t.i];
		CordonTrip c;
		uint32_t time = 0, passed = 0;
		auto walk = [&](uint32_t from, uint32_t to) {
			TripPlan p;
			p.mode = TripMode::walk;
			p.period = r.period;
			p.time_s = inner_walk(net.endpoint_pos[from], net.endpoint_pos[to]);
			c.request[c.legs] = TripRequest{ from, to, 0, r.period };
			c.leg[c.legs++] = p;
			time += p.time_s;
		};
		if (t.x != kRouteNone) {
			c.post[passed++] = regime.open[t.x];
			walk(r.from, post_code(regime.open[t.x], false));
		}
		c.request[c.legs] = middle[t.middle];
		c.leg[c.legs++] = m;
		time += m.time_s;
		if (t.y != kRouteNone) {
			c.post[passed++] = regime.open[t.y];
			walk(post_code(regime.open[t.y], false), r.to);
		}
		time += passed * rules_.service_s;
		if (time < best_time[t.i]) {
			best_time[t.i] = time;
			best[t.i] = c;
		}
	}
	for (size_t i = 0; i < requests.size(); ++i) {
		TripPlan p;
		p.period = requests[i].period;
		if (best_time[i] != kRouteNone) {
			p.mode = TripMode::cordon;
			p.time_s = best_time[i];
			p.end_stop = uint32_t(regime.trips.size());
			regime.trips.push_back(best[i]);
		}
		out[i] = p;
	}
	return Status::success();
}

uint64_t Cordons::memory_bytes() const {
	uint64_t b = posts_.capacity() * sizeof(CordonPost);
	for (const std::shared_ptr<Network> &n : networks_) {
		b += n->net.memory_bytes() + n->planner.car().memory_bytes() + n->planner.crowding().capacity() * sizeof(float) +
				(n->back.first.capacity() + n->back.from.capacity() + n->back.ds.capacity() + n->closed.capacity()) * sizeof(uint32_t);
	}
	for (const std::unique_ptr<Regime> &r : regimes_) {
		if (r != nullptr) {
			b += r->trips.capacity() * sizeof(CordonTrip) + r->bits.capacity() * sizeof(uint64_t) + r->before.capacity() * sizeof(uint32_t) +
					r->plans.capacity() * sizeof(TripPlan);
		}
	}
	return b;
}

} // namespace mesim
