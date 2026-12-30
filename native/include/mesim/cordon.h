#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "mesim/status.h"
#include "mesim/trip_planner.h"

// Пути при кордонах (#144, docs/cordon.md): сеть без закрытых остановок, дуг и пересадок, поездки через
// посты и новые планы только тех жителей, чей прежний путь задевает зону. Очереди постов ведёт движение
// (mobility.h). Эталон — game/sim/measures/cordon_planner.gd и cordon_reference.gd.

namespace mesim {

struct MobilityPopulation;
struct RouteWorkspace;
class WorkerPool;

constexpr uint32_t kMaxCordonZones = 4;
constexpr uint32_t kMaxCordonPosts = 8;      // у зоны
constexpr size_t kMaxCordonVertices = 16;

// Место поста: пересечение границы с двусторонней улицей.
struct PostSite {
	RoutePoint pos;  // на границе
	RoutePoint out;  // на метр наружу: отсюда идут пешком
	uint32_t inner = kRouteNone, outer = kRouteNone;  // узлы улицы
	uint32_t edge_s = 0;
};

// Пост на улице между узлами a и b; false — поставить нельзя.
bool cordon_site(const RouteNetwork &net, const Polygon &polygon, uint32_t a, uint32_t b, PostSite &out);
// Все улицы, где можно поставить пост, по (внутренний узел, внешний узел).
std::vector<PostSite> cordon_sites(const RouteNetwork &net, const Polygon &polygon);

struct CordonZone {
	uint32_t decree = 0;
	Polygon polygon;
};

struct CordonPost {
	uint32_t decree = 0;     // зона, которой принадлежит
	PostSite site;
	bool accepting = false;  // берёт новые поездки
	bool standing = false;   // зона действует: у поста проверяют
};

// Поездка через один или два поста: участки по порядку, между ними — посты.
struct CordonTrip {
	uint8_t legs = 0;
	uint32_t post[2] = { kRouteNone, kRouteNone };  // номера постов
	TripRequest request[3];  // концы участков; точки постов — Cordons::post_code
	TripPlan leg[3];
};

class Cordons {
public:
	struct Rules {
		uint32_t service_s = 9;
		uint32_t patience_s = 7200;
		// С этого числа поездок на машине расстояния до постов считаются сразу от всех узлов, а не запросами CH.
		uint32_t batch_cars = 1000;
		// При смене одних постов брать прежние планы, которых она не касается; false — считать всё (сверка в тестах).
		bool reuse = true;
	};
	struct Stats {
		uint32_t networks = 0;       // построено сетей
		double network_s = 0.0;      // время их построения
		double plan_s = 0.0;         // время пересчёта регулярных поездок, вместе с подготовкой заранее
		uint32_t prepared = 0;       // смен, к которым всё было посчитано заранее
		double change_s = 0.0;       // самая долгая смена зон или постов
		uint64_t crossing = 0;       // регулярных поездок через границу с путём или без него
		uint64_t denied = 0;         // поездок на работу и учёбу без права пройти
		uint64_t replanned = 0;      // поездок на своей стороне, чей путь задел зону
	};
	// Потоки и их буферы — движения.
	struct Workers {
		WorkerPool *pool = nullptr;
		const std::vector<RouteWorkspace *> *workspaces = nullptr;
	};

	Cordons();
	~Cordons();
	Cordons(const Cordons &) = delete;
	Cordons &operator=(const Cordons &) = delete;

	// До MobilitySim::init. planner, cache, pop и pass (бит на жителя: пропуск на работу) живут дольше объекта;
	// pass нужен к первой зоне.
	Status init(const TripPlanner &planner, PathCache &cache, const MobilityPopulation &pop, const Rules &rules,
			const std::vector<uint64_t> &pass);
	bool ready() const { return base_ != nullptr; }
	const Rules &rules() const { return rules_; }

	// Новый пост; номера не переиспользуются.
	uint32_t add_post(const CordonPost &post);
	std::vector<CordonPost> &posts() { return posts_; }
	const std::vector<CordonPost> &posts() const { return posts_; }
	// Действуют эти зоны и посты с accepting. where — место жителя (Whereabouts): путь назад без пропуска нужен
	// лишь тому, кто не дома. used[r] = 0 — по режиму r никто не едет, его можно убрать.
	Status change(const std::vector<CordonZone> &zones, const uint8_t *where, const std::vector<uint8_t> &used, const Workers &workers);
	// Посчитать часть будущей смены заранее: через steps вызовов, считая этот, будут действовать zones и открытые посты
	// open. Действующие пути не меняются, а change с теми же зонами и постами берёт готовое; другие начинают
	// подготовку заново. Результат change от подготовки не зависит.
	Status prepare(const std::vector<CordonZone> &zones, const std::vector<uint32_t> &open, uint32_t steps, const Workers &workers);

	// Режим — сочетание зон и открытых постов; 0 — кордонов нет.
	uint8_t current() const { return current_; }
	bool ever() const { return ever_; }
	const std::vector<CordonZone> &zones() const { return zones_; }
	// Планировщик режима и сети с меткой tag (план поездки, ключ пути); 0 — обычный.
	const TripPlanner &planner(uint8_t regime) const;
	const TripPlanner &tagged(uint8_t tag) const;
	// План регулярной поездки k (номер в pop.plans). none с no_pass() — нельзя, без него — пути нет.
	const TripPlan &plan(uint8_t regime, uint32_t k) const;
	static bool no_pass(const TripPlan &plan) { return plan.mode == TripMode::none && (plan.reasons & kNoPass) != 0; }
	bool changed(uint8_t regime, uint32_t k) const;  // план отличается от прежнего
	const CordonTrip &trip(uint8_t regime, const TripPlan &plan) const;
	// Ожидаемое время для расписания: у поездки, которой нет, — прежнее.
	uint32_t time(uint32_t k) const;
	// Разовые поездки по действующему режиму (без кордонов — обычные планы).
	Status route(const std::vector<TripRequest> &requests, TripPlan *out, const Workers &workers);

	// Коды концов участков у поста: на границе и снаружи.
	uint32_t post_code(uint32_t post, bool out) const { return base_endpoints_ + 2 * post + (out ? 1 : 0); }
	const RoutePoint &point(uint32_t code) const;
	uint32_t side(const RoutePoint &p) const;  // номер действующей зоны или kRouteNone

	const Stats &stats() const { return stats_; }
	uint64_t memory_bytes() const;

private:
	static constexpr uint8_t kNoPass = 128;
	struct Network;
	struct Regime;
	struct Distances;
	struct Item;
	struct Build;

	const TripPlanner *base_ = nullptr;
	PathCache *cache_ = nullptr;
	const MobilityPopulation *pop_ = nullptr;
	const std::vector<uint64_t> *pass_ = nullptr;
	Rules rules_;
	uint32_t base_endpoints_ = 0;
	std::vector<CordonPost> posts_;
	std::vector<CordonZone> zones_;
	std::vector<std::shared_ptr<Network>> networks_;   // живые, по возрастанию метки
	std::vector<std::unique_ptr<Regime>> regimes_;     // [0] пуст
	uint8_t current_ = 0;
	bool ever_ = false;
	Stats stats_;

	std::unique_ptr<Build> ahead_;  // подготовка следующей смены

	static bool same_zones(const std::vector<CordonZone> &a, const std::vector<CordonZone> &b);
	std::vector<uint32_t> open_posts() const;
	std::shared_ptr<Network> find_network(const std::vector<CordonZone> &zones) const;
	Status make_network(const std::vector<CordonZone> &zones, std::shared_ptr<Network> &out) const;
	Status add_network(const std::shared_ptr<Network> &made);
	void fit_posts(Network &n) const;
	void drop_networks();
	std::unique_ptr<Build> start(const std::vector<CordonZone> &zones, const std::vector<uint32_t> &open, bool background);
	Status advance(Build &b, const Workers &workers);
	void classify(Build &b, const Workers &workers);
	Status plan_part(Build &b, const Workers &workers);
	Status finish(Build &b, const uint8_t *where, const Workers &workers);
	TripPlan denied_plan(uint32_t k) const;
	void closed_distances(const Network &n, std::vector<uint32_t> &to_closed, std::vector<uint32_t> &from_closed) const;
	void post_distances(const Regime &regime, std::vector<Distances> &d, const Workers &workers) const;
	Status through_posts(Regime &regime, const std::vector<TripRequest> &requests, TripPlan *out, std::vector<Distances> &d, const Workers &workers);
};

} // namespace mesim
