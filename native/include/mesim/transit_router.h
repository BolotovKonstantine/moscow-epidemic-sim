#pragma once

#include <atomic>
#include <cstdint>
#include <utility>
#include <vector>

#include "mesim/route_network.h"

// Пути на транспорте (#42, docs/mobility.md#графы-и-пути): дерево кратчайших путей по графу
// остановок с модельными интервалами периода и общий кеш путей с пределом памяти.
//
// Узлы дерева, как в эталоне #39: A(s) = s — на остановке, можно сесть; B(s) = S + s — только что
// вышел; R(k) = 2S + k — в рейсе, приехал на позицию k. Посадка на позиции k (кроме последней, если
// в периоде есть движение) ведёт сразу в R(k + 1): стоимость ⌊h/2⌋ + перегон + штраф посадки, время
// без штрафа. Выйти можно только на остановке внутри региона после хотя бы одного перегона. После
// выхода — посадка на той же остановке (0 с) или пешая пересадка. Дейкстра по (стоимость, номер
// узла), метка заменяется только строго меньшей стоимостью.

namespace mesim {

// Поездка в пути: маршрут, позиции посадки и выхода, пешая пересадка после выхода (у последней
// поездки пути в кеше — 0, отход к цели хранится в плане поездки).
struct TransitRide {
	uint32_t route = 0;
	uint8_t board = 0;
	uint8_t alight = 0;
	uint16_t walk_after_s = 0;
};

// Путь от начальной остановки до выхода на конечной.
struct TransitPath {
	uint32_t start_stop = kRouteNone;
	uint32_t core_s = 0;  // от начальной остановки до выхода, с ожиданием ⌊h/2⌋
	std::vector<TransitRide> rides;
};

struct TransitSeed {
	uint32_t stop = 0;
	uint32_t walk_s = 0;  // подход от точки начала дерева
};

// Затравка дерева: остановки с посадкой внутри региона не дальше radius от точки (по номеру).
void transit_seeds(const RouteNetwork &net, const RoutePoint &from, double radius, std::vector<TransitSeed> &out);
// Конечные остановки цели: с выходом внутри региона, не дальше access_radius_m, до access_stops_max
// ближайших (расстояние, номер).
void transit_end_stops(const RouteNetwork &net, const RoutePoint &to, std::vector<std::pair<uint32_t, double>> &out);

// Готовое полное дерево в сжатом виде — чтобы брать из него новые пути ещё раз (#49), без поиска: у
// остановки — стоимость выхода и последний шаг пути, у позиции маршрута — сел ли здесь или едет дальше.
// Ответы те же, что у TransitSearch сразу после поиска без целей.
class StopTree {
public:
	bool reached(uint32_t stop) const { return stops_[stop].cost != kUnreached; }
	uint64_t alight_cost(uint32_t stop) const { return stops_[stop].cost; }
	bool extract(uint32_t end_stop, TransitPath &out) const;
	bool seeded() const { return seeded_; }  // были ли остановки в затравке
	uint64_t memory_bytes() const { return bytes(stops_.size(), boarded_.size() * 64); }
	static uint64_t bytes(size_t stops, size_t positions) { return stops * sizeof(Stop) + (positions + 63) / 64 * 8; }

private:
	friend class TransitSearch;
	static constexpr uint32_t kUnreached = ~uint32_t(0);
	struct Stop {
		uint32_t cost = kUnreached;   // выход на остановке
		uint32_t alight = 0;          // позиция маршрута, на которой вышел
		uint32_t from = kRouteNone;   // остановка выхода, с которой пришёл к посадке; kRouteNone — начало пути
	};
	const RouteNetwork *net_ = nullptr;
	uint32_t period_ = 0;
	bool seeded_ = false;
	std::vector<Stop> stops_;
	std::vector<uint64_t> boarded_;  // бит позиции k: сел на позиции k − 1, а не приехал с неё
};

// Дерево по графу остановок; буферы на поток.
class TransitSearch {
public:
	explicit TransitSearch(const RouteNetwork &net);
	// Перейти на сеть с теми же остановками и маршрутами (сеть кордона).
	void bind(const RouteNetwork &net) { net_ = &net; }

	// Дерево от затравки для периода. Если заданы targets (остановки выхода), поиск останавливается,
	// когда выходы на всех них просмотрены: их метки и цепочки предков уже окончательны, поэтому
	// результат для этих остановок тот же, что у полного дерева. crowd — штраф загрузки перегонов
	// периода (по позиции маршрута, перегон к следующей): стоимость перегона — round(время × (1 + штраф)),
	// время пути не меняется (учёт загрузки при выборе, docs/mobility.md); nullptr — без штрафа.
	// skip_route — кусок маршрута, на который садиться нельзя (новый путь после предела ожидания, #44).
	void run(const std::vector<TransitSeed> &seeds, uint32_t period, const std::vector<uint32_t> *targets = nullptr,
			const float *crowd = nullptr, uint32_t skip_route = kRouteNone);
	// Достигнут ли выход на остановке, его стоимость (с штрафами) и время.
	bool reached(uint32_t stop) const { return label_[net_->stop_count() + stop].cost != kInf; }
	uint64_t alight_cost(uint32_t stop) const { return label_[net_->stop_count() + stop].cost; }
	// Время до выхода на остановке (без штрафов выбора, с подходом затравки).
	uint64_t alight_time(uint32_t stop) const { return label_[net_->stop_count() + stop].time; }
	// Путь до выхода на остановке (должен быть достигнут). false — путь не помещается в запись
	// (пересадка длиннее 65 535 с); тогда он отклоняется, а не обрезается.
	bool extract(uint32_t end_stop, TransitPath &out) const;
	uint64_t settled() const { return settled_; }
	// Сохранить дерево последнего поиска; он должен быть без целей.
	void save(uint32_t period, bool seeded, StopTree &out) const;

private:
	// Стоимость и время — u32: пути длиннее 136 лет не бывает, метка с такой стоимостью не ставится.
	static constexpr uint32_t kInf = ~uint32_t(0);
	struct Label {
		uint32_t cost = kInf;
		uint32_t time = kInf;
		uint32_t pred = kRouteNone;
	};
	// Очередь по целой стоимости: кольцо корзин по одной секунде на ближайшие kBuckets секунд, дальше —
	// куча. Узлы текущей секунды берутся по номеру, поэтому порядок — тот же (стоимость, номер узла).
	static constexpr uint32_t kBuckets = 4096;
	const RouteNetwork *net_;
	std::vector<Label> label_;
	std::vector<uint32_t> touched_;
	std::vector<std::vector<uint32_t>> bucket_;
	std::vector<uint64_t> filled_;    // бит — непустая корзина
	std::vector<uint32_t> current_;   // узлы текущей секунды по номеру
	std::vector<uint32_t> added_;     // добавленные в неё по ходу (куча)
	std::vector<uint64_t> far_;       // (стоимость << 32 | узел), куча
	std::vector<uint8_t> target_;  // остановка — цель текущего поиска
	uint64_t settled_ = 0;
};

// Ключ пути в кеше: дерево ячейки (origin — упакованные индексы ячейки), дерево самой точки
// начала (origin — код конца поездки) или новый путь после предела ожидания (origin — остановка
// ожидания << 32 | исключённый маршрут, #44), конечная остановка и период.
enum class TransitTree : uint8_t { cell, origin, reroute };

// У путей сети кордона (#144) в старших битах — её метка 1..63: у них свои деревья, хотя остановки и
// маршруты общие. 0 — обычная сеть.
constexpr uint8_t kMaxNetworkTag = 63;
constexpr TransitTree tag_tree(TransitTree tree, uint8_t tag) {
	return TransitTree(uint8_t(tree) | uint8_t(tag << 2));
}
constexpr TransitTree tree_kind(TransitTree tree) {
	return TransitTree(uint8_t(tree) & 3);
}
constexpr uint8_t tree_tag(TransitTree tree) {
	return uint8_t(uint8_t(tree) >> 2);
}

uint64_t reroute_origin(uint32_t stop, uint32_t skip_route);

struct PathKey {
	uint64_t origin = 0;
	uint32_t end_stop = 0;
	uint8_t period = 0;
	TransitTree tree = TransitTree::cell;

	bool operator==(const PathKey &o) const {
		return origin == o.origin && end_stop == o.end_stop && period == o.period && tree == o.tree;
	}
	bool operator<(const PathKey &o) const;
};

struct PathKeyHash {
	size_t operator()(const PathKey &k) const;
};

uint64_t cell_key(const RouteNetwork &net, const RoutePoint &p);
RoutePoint cell_center(const RouteNetwork &net, uint64_t key);

struct PathCacheStats {
	uint64_t entries = 0;
	uint64_t bytes = 0;           // учёт предела: записи, их поездки, индекс и свободные участки пула
	uint64_t compactions = 0;     // уплотнений пула поездок
	uint64_t peak_bytes = 0;
	uint64_t inserts = 0;
	uint64_t hits = 0;
	uint64_t evictions = 0;
	uint64_t pinned = 0;          // записей с активными поездками
	uint64_t over_limit = 0;      // вставок, после которых предел превышен из-за закреплённых записей
};

// Счётчики кеша одного потока (pin_shared, unpin_shared).
struct PathCacheDelta {
	uint64_t hits = 0;
	int64_t pinned = 0;
};

// Общий кеш путей транспорта (docs/mobility.md#общий-кеш-путей). Запись — путь по ключу; ссылка на
// запись (номер слота) действительна, пока запись закреплена. Предел памяти соблюдается вытеснением
// давно не нужных незакреплённых записей; закреплённые (по ним кто-то едет) не вытесняются.
// Вытесненная запись восстанавливается заново тем же деревом, поэтому результат от предела не зависит.
// Хранение компактное: слот 40 байт, поездки — в общем пуле (освобождённые участки повторно
// используются записями той же длины), индекс — открытая адресация по номерам слотов. Свободные
// участки пула входят в предел; когда их становится много, пул уплотняется.
// Давность — отметка последнего использования в слоте; порядок вытеснения строится, когда предел достигнут.
//
// Потоки: пока ни один поток не вставляет записи, поиск с закреплением pin_shared и снятие
// unpin_shared можно звать из нескольких потоков сразу (расчёт движения), как и чтение закреплённых
// записей. Остальные методы — только из одного потока без одновременных обращений.
class PathCache {
public:
	// Предел по умолчанию — 1 ГиБ (решение автора по #44: регулярным поездкам всего региона нужно ~0,9 ГБ).
	explicit PathCache(uint64_t limit_bytes = uint64_t(1) << 30);

	uint32_t find(const PathKey &key);  // kRouteNone, если записи нет; отмечает использование
	uint32_t insert(const PathKey &key, const TransitPath &path);  // существующая запись не меняется
	void pin(uint32_t slot);
	void unpin(uint32_t slot);
	uint32_t pins(uint32_t slot) const { return slots_[slot].pins.get(); }
	// Поиск с закреплением и снятие закрепления для нескольких потоков. Счётчики поток копит у себя
	// (PathCacheDelta) и передаёт в merge после расчёта.
	uint32_t pin_shared(const PathKey &key, PathCacheDelta &delta);
	void unpin_shared(uint32_t slot, PathCacheDelta &delta);
	void merge(PathCacheDelta &delta);
	PathKey key(uint32_t slot) const;
	TransitPath path(uint32_t slot) const;
	uint32_t start_stop(uint32_t slot) const { return slots_[slot].start_stop; }
	uint32_t core_s(uint32_t slot) const { return slots_[slot].core_s; }
	uint32_t ride_count(uint32_t slot) const { return slots_[slot].rides; }
	// Поездки записи; указатель действителен до следующей вставки.
	const TransitRide *rides(uint32_t slot) const { return pool_.data() + slots_[slot].ride_at; }

	// Убрать незакреплённые записи сети с меткой tag (кордон снят, метку займёт другая сеть).
	void drop_tag(uint8_t tag);

	// Слоты всех записей по возрастанию ключа (для сохранения кеша на диск).
	std::vector<uint32_t> live_slots() const;

	uint64_t limit_bytes() const { return limit_; }
	// Ёмкость массивов кеша (слоты, пул поездок, индекс, списки свободных участков).
	uint64_t allocated_bytes() const;
	const PathCacheStats &stats() const { return stats_; }
	void clear();

	// Учитываемая память записи с n поездками.
	static uint64_t entry_bytes(size_t rides);

private:
	// Атомарное число в копируемом слоте: массив слотов растёт только в одном потоке.
	struct Shared {
		std::atomic<uint32_t> value{ 0 };
		Shared() = default;
		Shared(const Shared &o) : value(o.get()) {}
		Shared &operator=(const Shared &o) {
			set(o.get());
			return *this;
		}
		uint32_t get() const { return value.load(std::memory_order_relaxed); }
		void set(uint32_t v) { value.store(v, std::memory_order_relaxed); }
	};
	struct Slot {
		uint64_t origin = 0;
		uint32_t end_stop = 0;
		uint8_t period = 0;
		uint8_t tree = 0;
		uint8_t rides = 0;
		uint8_t used = 0;
		uint32_t start_stop = 0;
		uint32_t core_s = 0;
		Shared pins;
		Shared stamp;                // отметка последнего использования
		uint32_t ride_at = 0;        // начало поездок в пуле
	};

	uint64_t limit_;
	std::vector<Slot> slots_;
	std::vector<uint32_t> free_slots_;
	std::vector<TransitRide> pool_;
	std::vector<std::vector<uint32_t>> free_rides_;  // по числу поездок: свободные участки пула
	std::vector<uint32_t> table_;                     // слот или kRouteNone; размер — степень двойки
	uint32_t clock_ = 0;                              // отметка использования, растёт с каждым обращением
	std::vector<std::pair<uint32_t, uint32_t>> victims_;  // (отметка, слот) по убыванию: вытесняются с конца
	PathCacheStats stats_;

	bool same(uint32_t slot, const PathKey &key) const;
	size_t lookup(const PathKey &key) const;  // позиция в таблице: слот с ключом или пустая
	void grow_table();
	void erase_index(uint32_t slot);
	void touch(uint32_t slot);
	void collect_victims();
	void evict_to(uint64_t target);
	void erase(uint32_t slot);
	void compact();

	uint64_t live_bytes_ = 0;  // записи без свободных участков пула
	uint64_t free_rides_count_ = 0;
};

} // namespace mesim
