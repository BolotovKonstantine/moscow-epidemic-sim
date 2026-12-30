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
#include <thread>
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
// На сколько частей делится каждый шаг подготовки заранее: одна часть полного региона — десятки миллисекунд.
constexpr size_t kClassifyParts = 24, kReplanParts = 96, kCrossParts = 72;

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
	double build_s = 0.0;

	bool same(const std::vector<CordonZone> &other) const {
		return zones.size() == other.size() && std::equal(zones.begin(), zones.end(), other.begin(),
				[](const CordonZone &a, const CordonZone &b) { return a.decree == b.decree; });
	}
};

struct Cordons::Item {
	uint32_t k = 0;  // номер в pop.plans
	TripRequest request;
};

struct Cordons::Regime {
	std::shared_ptr<Network> network;
	std::vector<uint32_t> open;     // принимающие посты
	std::vector<CordonTrip> trips;
	// Планы, отличные от прежних: бит на номер плана и число битов перед каждым словом.
	std::vector<uint64_t> bits;
	std::vector<uint32_t> before;
	std::vector<TripPlan> plans;
	// Чтобы смена одних постов не считала остальное заново: поездки через границу и планы возвращения без пропуска.
	std::vector<Item> cross;
	std::vector<uint32_t> away;  // по возрастанию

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

// Незаконченный режим. Шаги идут по порядку, каждый — частями; результат от деления не зависит.
struct Cordons::Build {
	enum class Step : uint8_t { network, classify, replan, cross, done };
	std::vector<CordonZone> zones;
	std::unique_ptr<Regime> regime{ new Regime() };
	Step step = Step::network;
	// Сеть строится отдельным потоком: обычную сеть он только читает.
	std::shared_ptr<Network> made;
	Status made_status;
	std::atomic<bool> ready{ false };
	std::thread thread;
	std::vector<uint32_t> to_closed, from_closed;
	size_t persons_done = 0, replan_done = 0, cross_done = 0;
	std::vector<Item> replan, cross;
	std::vector<uint32_t> denied;
	std::vector<Distances> distance;  // до открытых постов; пустые — запросами CH
	std::vector<std::pair<uint32_t, TripPlan>> changed;

	~Build() {
		if (thread.joinable()) {
			thread.join();
		}
	}
	size_t parts_left(size_t persons) const {
		const auto left = [](size_t done, size_t all, size_t parts) {
			return all == 0 ? size_t(0) : ((all - done) * parts + all - 1) / all;
		};
		switch (step) {
			case Step::network: return kClassifyParts + kReplanParts + kCrossParts;
			case Step::classify: return left(persons_done, persons, kClassifyParts) + kReplanParts + kCrossParts;
			case Step::replan: return left(replan_done, replan.size(), kReplanParts) + kCrossParts;
			case Step::cross: return left(cross_done, cross.size(), kCrossParts);
			default: return 0;
		}
	}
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
	ahead_.reset();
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

std::shared_ptr<Cordons::Network> Cordons::find_network(const std::vector<CordonZone> &zones) const {
	for (const std::shared_ptr<Network> &n : networks_) {
		if (n->same(zones)) {
			return n;
		}
	}
	return nullptr;
}

// Готовая сеть получает метку и точки постов.
Status Cordons::add_network(const std::shared_ptr<Network> &made) {
	uint8_t tag = 1;
	for (const std::shared_ptr<Network> &n : networks_) {
		tag = uint8_t(tag + (n->planner.tag() == tag ? 1 : 0));
	}
	if (tag > kMaxNetworkTag) {
		return Status::error(StatusCode::limit_exceeded, "Кордон: слишком много сочетаний зон сразу");
	}
	fit_posts(*made);
	made->planner.set_tag(tag);
	networks_.push_back(made);
	std::sort(networks_.begin(), networks_.end(), [](const auto &a, const auto &b) { return a->planner.tag() < b->planner.tag(); });
	++stats_.networks;
	stats_.network_s += made->build_s;
	return Status::success();
}

// Обычная сеть без остановок зон, дуг и пересадок через границу. Номера остановок, маршрутов, позиций и узлов прежние.
// Изменяемого состояния не читает: может идти в своём потоке, пока считается движение.
Status Cordons::make_network(const std::vector<CordonZone> &zones, std::shared_ptr<Network> &out) const {
	const auto start = std::chrono::steady_clock::now();
	const RouteNetwork &base = base_->network();
	std::shared_ptr<Network> made = std::make_shared<Network>();
	made->zones = zones;
	made->net = base;
	RouteNetwork &net = made->net;
	std::vector<WalkZone> walls;
	for (const CordonZone &z : zones) {
		walls.push_back(WalkZone(z.polygon));
	}
	route_set_zones(net, std::move(walls));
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
	Status st = made->planner.build(net);
	if (st.ok()) {
		st = made->planner.set_crowding(base_->crowding());
	}
	if (!st.ok()) {
		return st;
	}
	made->back = reverse_arcs(net);
	made->build_s = seconds_since(start);
	out = std::move(made);
	return Status::success();
}

bool Cordons::same_zones(const std::vector<CordonZone> &a, const std::vector<CordonZone> &b) {
	return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(),
			[](const CordonZone &x, const CordonZone &y) { return x.decree == y.decree; });
}

std::vector<uint32_t> Cordons::open_posts() const {
	std::vector<uint32_t> open;
	for (uint32_t g = 0; g < posts_.size(); ++g) {
		if (posts_[g].accepting) {
			open.push_back(g);
		}
	}
	return open;
}

Status Cordons::prepare(const std::vector<CordonZone> &zones, const std::vector<uint32_t> &open, uint32_t steps, const Workers &workers) {
	const Regime *now = current_ == 0 ? nullptr : regimes_[current_].get();
	if (zones.empty() || (now != nullptr && now->open == open && same_zones(zones_, zones))) {
		if (ahead_ != nullptr) {
			ahead_.reset();
			drop_networks();
		}
		return Status::success();
	}
	if (ahead_ == nullptr || !same_zones(ahead_->zones, zones) || ahead_->regime->open != open) {
		ahead_.reset();
		drop_networks();
		ahead_ = start(zones, open, true);
	}
	Build &b = *ahead_;
	steps = std::max(steps, 1u);
	// Сеть ещё строится — подождать её, только если иначе не успеть спокойно.
	if (b.step == Build::Step::network && b.thread.joinable() && !b.ready.load(std::memory_order_acquire) && steps > kReplanParts) {
		return Status::success();
	}
	Status st;
	for (size_t n = (b.parts_left(pop_->persons) + steps - 1) / steps; n > 0 && st.ok() && b.step != Build::Step::done; --n) {
		st = advance(b, workers);
	}
	if (!st.ok()) {
		ahead_.reset();
		drop_networks();
	}
	return st;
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
	const auto began = std::chrono::steady_clock::now();
	// Прежний режим остаётся до следующей смены: по нему движение сравнивает планы и доезжают начатые поездки.
	for (size_t r = 1; r < regimes_.size(); ++r) {
		if (r != current_ && (r >= used.size() || !used[r])) {
			regimes_[r].reset();
		}
	}
	if (zones.empty()) {
		ahead_.reset();
		current_ = 0;
		drop_networks();
		return Status::success();
	}
	const std::vector<uint32_t> open = open_posts();
	std::unique_ptr<Build> build = std::move(ahead_);
	if (build == nullptr || !same_zones(build->zones, zones) || build->regime->open != open) {
		build.reset();
		drop_networks();
		build = start(zones, open, false);
	}
	stats_.prepared += build->step == Build::Step::done;
	Status st = finish(*build, where, workers);
	if (!st.ok()) {
		return st;
	}
	std::unique_ptr<Regime> made = std::move(build->regime);
	build.reset();
	drop_networks();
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
	stats_.change_s = std::max(stats_.change_s, seconds_since(began));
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
	std::vector<Distances> distance;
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
		st = kind == Fate::cross ? through_posts(regime, list, plans.data(), distance, workers)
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

// Начать режим. Если меняются только посты, планы на своей стороне зоны остаются от действующего режима.
std::unique_ptr<Cordons::Build> Cordons::start(const std::vector<CordonZone> &zones, const std::vector<uint32_t> &open, bool background) {
	std::unique_ptr<Build> b(new Build());
	b->zones = zones;
	b->regime->open = open;
	b->regime->network = find_network(zones);
	const Regime *old = current_ == 0 ? nullptr : regimes_[current_].get();
	if (!rules_.reuse || old == nullptr || old->network != b->regime->network) {
		if (b->regime->network == nullptr && background) {
			Build *raw = b.get();
			b->thread = std::thread([this, raw]() {
				raw->made_status = make_network(raw->zones, raw->made);
				if (raw->made_status.ok()) {
					closed_distances(*raw->made, raw->to_closed, raw->from_closed);
				}
				raw->ready.store(true, std::memory_order_release);
			});
		}
		return b;
	}
	b->step = Build::Step::cross;
	// Когда посты только закрываются, путь через оставшийся пост по-прежнему лучший.
	const bool fewer = std::includes(old->open.begin(), old->open.end(), open.begin(), open.end());
	std::vector<uint32_t> again;
	for (const Item &x : old->cross) {
		const TripPlan &plan = old->plans[old->find(x.k)];
		bool keep = fewer;
		if (keep && plan.mode == TripMode::cordon) {
			for (uint32_t g : old->trips[plan.end_stop].post) {
				keep = keep && (g == kRouteNone || std::binary_search(open.begin(), open.end(), g));
			}
		}
		if (!keep) {
			b->cross.push_back(x);
			again.push_back(x.k);
		}
	}
	b->regime->cross = old->cross;
	std::sort(again.begin(), again.end());
	size_t at = 0;
	for (size_t w = 0; w < old->bits.size(); ++w) {
		for (uint64_t x = old->bits[w]; x != 0; x &= x - 1) {
			uint32_t bit = 0;
			while (((x >> bit) & 1) == 0) {
				++bit;
			}
			const uint32_t k = uint32_t(w * 64 + bit);
			TripPlan plan = old->plans[at++];
			if (std::binary_search(again.begin(), again.end(), k)) {
				continue;
			}
			if (std::binary_search(old->away.begin(), old->away.end(), k)) {
				plan = denied_plan(k);
			}
			if (no_pass(plan)) {
				b->denied.push_back(k);
			}
			if (plan.mode == TripMode::cordon) {
				b->regime->trips.push_back(old->trips[plan.end_stop]);
				plan.end_stop = uint32_t(b->regime->trips.size() - 1);
			}
			b->changed.push_back({ k, plan });
		}
	}
	return b;
}

TripPlan Cordons::denied_plan(uint32_t k) const {
	TripPlan none;
	none.reasons = kNoPass;
	none.period = pop_->plans[k].period;
	return none;
}

// Время (дс) до закрытых дуг вместе с ними и от них в обычной сети.
void Cordons::closed_distances(const Network &n, std::vector<uint32_t> &to_closed, std::vector<uint32_t> &from_closed) const {
	const RouteNetwork &plain = base_->network();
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
	std::thread other([&]() { distances(back.first, back.from, back.ds, tails, to_closed); });
	distances(plain.car_first, plain.car_to, plain.car_ds, heads, from_closed);
	other.join();
}

// Одна часть текущего шага.
Status Cordons::advance(Build &b, const Workers &workers) {
	const auto start = std::chrono::steady_clock::now();
	Status st;
	switch (b.step) {
		case Build::Step::network:
			if (b.thread.joinable()) {
				b.thread.join();
				st = b.made_status;
			} else if (b.regime->network == nullptr) {
				st = make_network(b.zones, b.made);
			}
			if (st.ok() && b.regime->network == nullptr) {
				b.regime->network = b.made;
				st = add_network(b.made);
				b.made.reset();
			}
			if (!st.ok()) {
				return st;
			}
			if (b.to_closed.empty()) {
				closed_distances(*b.regime->network, b.to_closed, b.from_closed);
			}
			b.step = Build::Step::classify;
			break;
		case Build::Step::classify:
			classify(b, workers);
			break;
		case Build::Step::replan:
		case Build::Step::cross:
			st = plan_part(b, workers);
			break;
		default:
			break;
	}
	stats_.plan_s += seconds_since(start);
	return st;
}

// Чьи регулярные поездки задевают зону или пересекают границу.
void Cordons::classify(Build &b, const Workers &workers) {
	const MobilityPopulation &pop = *pop_;
	Network &n = *b.regime->network;
	const RouteNetwork &net = n.net;
	Classifier classify;
	classify.base = base_;
	classify.planner = &n.planner;
	classify.cache = cache_;
	classify.to_closed = &b.to_closed;
	classify.from_closed = &b.from_closed;
	struct Found {
		std::vector<Item> replan, cross;
		std::vector<uint32_t> denied;
		PathCacheDelta delta;
	};
	const size_t first = b.persons_done, last = std::min(pop.persons, first + pop.persons / kClassifyParts + 1);
	std::vector<Found> found(workers.pool->size());
	workers.pool->run(last - first, kPersonChunk, [&](size_t begin, size_t end, unsigned w) {
		Found &f = found[w];
		for (size_t i = first + begin; i < first + end; ++i) {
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
					if (pass) {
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
	for (Found &f : found) {
		cache_->merge(f.delta);
		b.replan.insert(b.replan.end(), f.replan.begin(), f.replan.end());
		b.cross.insert(b.cross.end(), f.cross.begin(), f.cross.end());
		b.denied.insert(b.denied.end(), f.denied.begin(), f.denied.end());
	}
	b.persons_done = last;
	if (last < pop.persons) {
		return;
	}
	std::sort(b.denied.begin(), b.denied.end());
	for (uint32_t k : b.denied) {
		b.changed.push_back({ k, denied_plan(k) });
	}
	// Поездки одного дерева (период и ячейка начала) — рядом, чтобы части не строили его заново.
	for (std::vector<Item> *items : { &b.replan, &b.cross }) {
		std::vector<std::pair<std::tuple<uint8_t, uint64_t, uint32_t>, uint32_t>> order(items->size());
		for (uint32_t i = 0; i < items->size(); ++i) {
			const Item &x = (*items)[i];
			order[i] = { { x.request.period, cell_key(net, net.endpoint_pos[x.request.from]), x.k }, i };
		}
		std::sort(order.begin(), order.end());
		std::vector<Item> sorted;
		sorted.reserve(items->size());
		for (const auto &o : order) {
			sorted.push_back((*items)[o.second]);
		}
		*items = std::move(sorted);
	}
	b.regime->cross = b.cross;
	stats_.denied += b.denied.size();
	stats_.crossing += b.cross.size();
	stats_.replanned += b.replan.size();
	std::vector<uint32_t>().swap(b.to_closed);
	std::vector<uint32_t>().swap(b.from_closed);
	b.step = Build::Step::replan;
}

Status Cordons::plan_part(Build &b, const Workers &workers) {
	const bool cross = b.step == Build::Step::cross;
	const std::vector<Item> &items = cross ? b.cross : b.replan;
	size_t &done = cross ? b.cross_done : b.replan_done;
	const size_t last = std::min(items.size(), done + items.size() / (cross ? kCrossParts : kReplanParts) + 1);
	std::vector<TripRequest> requests;
	for (size_t i = done; i < last; ++i) {
		requests.push_back(items[i].request);
	}
	std::vector<TripPlan> plans(requests.size());
	Status st;
	if (cross) {
		if (done == 0) {
			size_t cars = 0;
			for (const Item &x : items) {
				cars += x.request.car;
			}
			if (cars >= rules_.batch_cars) {
				post_distances(*b.regime, b.distance, workers);
			}
		}
		st = through_posts(*b.regime, requests, plans.data(), b.distance, workers);
	} else {
		PlanStats stats;
		st = b.regime->network->planner.plan(requests.data(), requests.size(), plans.data(), cache_, plan_options(workers), stats);
	}
	if (!st.ok()) {
		return st;
	}
	for (size_t i = 0; i < plans.size(); ++i) {
		b.changed.push_back({ items[done + i].k, plans[i] });
	}
	done = last;
	if (done == items.size()) {
		b.step = cross ? Build::Step::done : Build::Step::cross;
	}
	return Status::success();
}

// Досчитать оставшееся и добавить возвращение тех без пропуска, кого кордон застал не дома.
Status Cordons::finish(Build &b, const uint8_t *where, const Workers &workers) {
	Status st;
	while (st.ok() && b.step != Build::Step::done) {
		st = advance(b, workers);
	}
	if (!st.ok()) {
		return st;
	}
	const auto start = std::chrono::steady_clock::now();
	const MobilityPopulation &pop = *pop_;
	Regime &regime = *b.regime;
	std::vector<Item> away;
	if (where != nullptr) {
		std::sort(b.denied.begin(), b.denied.end());
		std::vector<std::vector<Item>> found(workers.pool->size());
		workers.pool->run(pop.persons, kPersonChunk, [&](size_t first, size_t last, unsigned w) {
			for (size_t id = first; id < last; ++id) {
				const uint32_t k = pop.plan_index[id];
				if (where[id] != uint8_t(Whereabouts::home) && k != kRouteNone && std::binary_search(b.denied.begin(), b.denied.end(), k + 1)) {
					found[w].push_back({ k + 1, { pop.place[id], pop.home[id], pop.car[id], pop.plans[k + 1].period } });
				}
			}
		});
		for (const std::vector<Item> &part : found) {
			away.insert(away.end(), part.begin(), part.end());
		}
		std::sort(away.begin(), away.end(), [](const Item &x, const Item &y) { return x.k < y.k; });
	}
	std::vector<TripRequest> requests;
	for (const Item &x : away) {
		requests.push_back(x.request);
		regime.away.push_back(x.k);
	}
	std::vector<TripPlan> plans(requests.size());
	st = through_posts(regime, requests, plans.data(), b.distance, workers);
	if (!st.ok()) {
		return st;
	}
	std::sort(b.changed.begin(), b.changed.end(), [](const auto &x, const auto &y) { return x.first < y.first; });
	regime.bits.assign(pop.plan_count / 64 + 1, 0);
	regime.before.assign(regime.bits.size(), 0);
	regime.plans.reserve(b.changed.size());
	size_t next = 0;
	for (const auto &[k, plan] : b.changed) {
		regime.bits[k >> 6] |= uint64_t(1) << (k & 63);
		if ((k >> 6) + 1 < regime.before.size()) {
			++regime.before[(k >> 6) + 1];
		}
		const bool replaced = next < away.size() && away[next].k == k;
		regime.plans.push_back(replaced ? plans[next] : plan);
		next += replaced;
	}
	for (size_t w = 1; w < regime.before.size(); ++w) {
		regime.before[w] += regime.before[w - 1];
	}
	stats_.plan_s += seconds_since(start);
	return Status::success();
}

// Расстояния на машине до каждого открытого поста и от него — от всех узлов сразу.
void Cordons::post_distances(const Regime &regime, std::vector<Distances> &d, const Workers &workers) const {
	const Network &n = *regime.network;
	const RouteNetwork &net = n.net;
	d.assign(regime.open.size(), Distances());
	workers.pool->run(d.size() * 4, 1, [&](size_t a, size_t b, unsigned) {
		for (size_t j = a; j < b; ++j) {
			Distances &x = d[j / 4];
			const PostSite &s = posts_[regime.open[j / 4]].site;
			const uint32_t node = j % 2 == 0 ? s.inner : s.outer;
			if (j % 4 < 2) {
				distances(n.back.first, n.back.from, n.back.ds, { { node, 0 } }, j % 2 == 0 ? x.to_inner : x.to_outer);
			} else {
				distances(net.car_first, net.car_to, net.car_ds, { { node, 0 } }, j % 2 == 0 ? x.from_inner : x.from_outer);
			}
		}
	});
}

// Через пост зоны начала и пост зоны цели: машина, если доедет, иначе пешком в зоне и любым видом снаружи.
// Наименьшая сумма времён, при равенстве — меньшие номера постов.
Status Cordons::through_posts(Regime &regime, const std::vector<TripRequest> &requests, TripPlan *out,
		std::vector<Distances> &d, const Workers &workers) {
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
	if (d.empty() && cars >= rules_.batch_cars) {
		post_distances(regime, d, workers);
	}
	const bool batch = !d.empty();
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
					r->plans.capacity() * sizeof(TripPlan) + r->cross.capacity() * sizeof(Item) + r->away.capacity() * sizeof(uint32_t);
		}
	}
	if (ahead_ != nullptr) {
		const Build &a = *ahead_;
		b += a.changed.capacity() * sizeof(a.changed[0]) + (a.replan.capacity() + a.cross.capacity()) * sizeof(Item) +
				a.denied.capacity() * sizeof(uint32_t) + a.regime->trips.capacity() * sizeof(CordonTrip);
		for (const Distances &x : a.distance) {
			b += 4 * x.to_inner.capacity() * sizeof(uint32_t);
		}
	}
	return b;
}

} // namespace mesim
