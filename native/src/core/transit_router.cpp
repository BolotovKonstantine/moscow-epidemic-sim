// Дерево по графу остановок и кеш путей транспорта (#42). Правила дерева и разбора пути совпадают с
// эталоном game/sim/mobility/mobility_planner.gd (tests/scenarios/README.md#правила-эталона).

#include "mesim/transit_router.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <functional>

namespace mesim {

// ---------- Затравка и конечные остановки ----------

void transit_seeds(const RouteNetwork &net, const RoutePoint &from, double radius, std::vector<TransitSeed> &out) {
	out.clear();
	std::vector<std::pair<uint32_t, double>> near;
	net.board_grid.within(from, radius, near);
	for (const auto &[stop, straight] : near) {
		const double d = net.zones.empty() ? straight : route_walk_m(net, from, net.stop_pos[stop]);
		if (d <= radius) {
			out.push_back(TransitSeed{ stop, route_walk_s(net.params, d) });
		}
	}
}

void transit_end_stops(const RouteNetwork &net, const RoutePoint &to, std::vector<std::pair<uint32_t, double>> &out) {
	net.alight_grid.within(to, net.params.access_radius_m, out);
	if (!net.zones.empty()) {
		for (auto &e : out) {
			e.second = route_walk_m(net, to, net.stop_pos[e.first]);
		}
		out.erase(std::remove_if(out.begin(), out.end(), [&](const auto &e) { return !(e.second <= net.params.access_radius_m); }), out.end());
	}
	std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) {
		return a.second != b.second ? a.second < b.second : a.first < b.first;
	});
	if (out.size() > net.params.access_stops_max) {
		out.resize(net.params.access_stops_max);
	}
}

// ---------- Дерево ----------

namespace {

uint32_t lowest_bit(uint64_t bits) {
#if defined(__GNUC__) || defined(__clang__)
	return uint32_t(__builtin_ctzll(bits));
#else
	uint32_t n = 0;
	while (((bits >> n) & 1) == 0) {
		++n;
	}
	return n;
#endif
}

} // namespace

TransitSearch::TransitSearch(const RouteNetwork &net) : net_(&net) {
	label_.assign(2 * size_t(net.stop_count()) + net.pos_count(), Label());
	target_.assign(net.stop_count(), 0);
	bucket_.resize(kBuckets);
	filled_.assign(kBuckets / 64, 0);
}

void TransitSearch::run(const std::vector<TransitSeed> &seeds, uint32_t period, const std::vector<uint32_t> *targets,
		const float *crowd, uint32_t skip_route) {
	for (uint32_t v : touched_) {
		label_[v] = Label();
	}
	touched_.clear();
	settled_ = 0;
	const RouteNetwork &net = *net_;
	const uint32_t S = net.stop_count();
	uint64_t now = 0;       // текущая секунда стоимости
	size_t waiting = 0;     // узлов в корзинах кольца
	auto relax = [&](uint32_t v, uint64_t c, uint64_t t, uint32_t from) {
		Label &l = label_[v];
		if (c >= l.cost) {
			return;
		}
		if (l.cost == kInf) {
			touched_.push_back(v);
		}
		l.cost = uint32_t(c);
		l.time = uint32_t(t);  // время не больше стоимости
		l.pred = from;
		if (c == now) {
			added_.push_back(v);
			std::push_heap(added_.begin(), added_.end(), std::greater<uint32_t>());
		} else if (c - now < kBuckets) {
			const uint32_t b = uint32_t(c) % kBuckets;
			bucket_[b].push_back(v);
			filled_[b / 64] |= uint64_t(1) << (b % 64);
			++waiting;
		} else {
			far_.push_back(c << 32 | v);
			std::push_heap(far_.begin(), far_.end(), std::greater<uint64_t>());
		}
	};
	// Следующая секунда с узлами; false — очередь пуста.
	auto advance = [&]() {
		current_.clear();
		if (waiting == 0) {
			if (far_.empty()) {
				return false;
			}
			now = far_.front() >> 32;
		} else {
			uint32_t b = uint32_t(now + 1) % kBuckets;
			uint32_t word = b / 64;
			uint64_t bits = filled_[word] & (~uint64_t(0) << (b % 64));
			while (bits == 0) {
				word = (word + 1) % (kBuckets / 64);
				bits = filled_[word];
			}
			b = word * 64 + lowest_bit(bits);
			uint64_t next = now + 1 + (b + kBuckets - uint32_t(now + 1) % kBuckets) % kBuckets;
			if (!far_.empty() && far_.front() >> 32 < next) {
				next = far_.front() >> 32;
			}
			now = next;
		}
		const uint32_t b = uint32_t(now) % kBuckets;
		if (!bucket_[b].empty()) {
			current_.swap(bucket_[b]);
			filled_[b / 64] &= ~(uint64_t(1) << (b % 64));
			waiting -= current_.size();
		}
		while (!far_.empty() && far_.front() >> 32 == now) {
			current_.push_back(uint32_t(far_.front()));
			std::pop_heap(far_.begin(), far_.end(), std::greater<uint64_t>());
			far_.pop_back();
		}
		std::sort(current_.begin(), current_.end());
		return true;
	};
	// Стоимость перегона k: без штрафа — само время (побитово как эталон #39).
	auto segment_cost = [&](uint32_t k) -> uint64_t {
		const uint32_t ride = net.pos_ride_s[k];
		return crowd == nullptr || !(crowd[k] > 0.0f) ? ride : uint64_t(std::llround(double(ride) * (1.0 + double(crowd[k]))));
	};
	size_t remaining = 0;
	if (targets != nullptr) {
		for (uint32_t s : *targets) {
			if (!target_[s]) {
				target_[s] = 1;
				++remaining;
			}
		}
	}
	for (const TransitSeed &s : seeds) {
		relax(s.stop, s.walk_s, s.walk_s, kRouteNone);
	}
	size_t at = 0;
	while (true) {
		if (at == current_.size() && added_.empty()) {
			at = 0;
			if (!advance()) {
				break;
			}
			continue;
		}
		uint32_t u;
		if (!added_.empty() && (at == current_.size() || added_.front() < current_[at])) {
			u = added_.front();
			std::pop_heap(added_.begin(), added_.end(), std::greater<uint32_t>());
			added_.pop_back();
		} else {
			u = current_[at++];
		}
		const uint64_t c = now;
		if (label_[u].cost != c) {
			continue;  // метка с тех пор стала меньше
		}
		++settled_;
		if (u >= S && u < 2 * S && target_[u - S]) {
			target_[u - S] = 0;
			if (--remaining == 0) {
				break;
			}
		}
		const uint64_t t = label_[u].time;
		if (u < S) {  // A(s): посадка на позициях остановки, кроме последних
			for (uint32_t i = net.board_first[u]; i < net.board_first[u + 1]; ++i) {
				const uint32_t k = net.board_pos[i];
				const uint32_t r = net.pos_route[k];
				const uint32_t h = net.route_headway(r, period);
				if (h == 0 || r == skip_route || k + 1 >= net.route_first[r + 1]) {
					continue;
				}
				const uint64_t ride = h / 2 + net.pos_ride_s[k];
				relax(2 * S + k + 1, c + h / 2 + segment_cost(k) + net.params.board_penalty_s, t + ride, u);
			}
		} else if (u < 2 * S) {  // B(s): посадка на той же остановке или пешая пересадка
			const uint32_t s = u - S;
			relax(s, c, t, u);
			for (uint32_t i = net.transfer_first[s]; i < net.transfer_first[s + 1]; ++i) {
				relax(net.transfer_to[i], c + net.transfer_s[i], t + net.transfer_s[i], u);
			}
		} else {  // R(k): дальше по маршруту или выход на остановке внутри региона
			const uint32_t k = u - 2 * S;
			const uint32_t r = net.pos_route[k];
			if (k + 1 < net.route_first[r + 1]) {
				relax(u + 1, c + segment_cost(k), t + net.pos_ride_s[k], u);
			}
			if (k > net.route_first[r] && net.stop_inside[net.pos_stop[k]]) {
				relax(S + net.pos_stop[k], c, t, u);
			}
		}
	}
	// Поиск мог остановиться раньше: очередь очищается для следующего.
	if (waiting > 0) {
		for (uint32_t word = 0; word < kBuckets / 64; ++word) {
			for (uint64_t bits = filled_[word]; bits != 0; bits &= bits - 1) {
				bucket_[word * 64 + lowest_bit(bits)].clear();
			}
			filled_[word] = 0;
		}
	}
	current_.clear();
	added_.clear();
	far_.clear();
	if (remaining > 0) {
		for (uint32_t s : *targets) {
			target_[s] = 0;
		}
	}
}

bool TransitSearch::extract(uint32_t end_stop, TransitPath &out) const {
	const RouteNetwork &net = *net_;
	const uint32_t S = net.stop_count();
	out.rides.clear();
	std::vector<uint32_t> nodes;
	for (uint32_t v = S + end_stop; v != kRouteNone; v = label_[v].pred) {
		nodes.push_back(v);
	}
	std::reverse(nodes.begin(), nodes.end());
	out.start_stop = nodes[0];
	out.core_s = uint32_t(label_[S + end_stop].time - label_[nodes[0]].time);
	bool fits = label_[S + end_stop].time - label_[nodes[0]].time <= 7 * 86400;
	size_t i = 1;
	while (i < nodes.size()) {
		// nodes[i] — R(k + 1) после посадки на позиции k; дальше R до выхода B, затем A пересадки или конец.
		const uint32_t board_k = nodes[i] - 2 * S - 1;
		size_t j = i;
		while (nodes[j + 1] >= 2 * S) {
			++j;
		}
		const uint32_t alight_k = nodes[j] - 2 * S;
		uint64_t walk_after = 0;
		if (j + 2 < nodes.size()) {
			walk_after = label_[nodes[j + 2]].time - label_[nodes[j + 1]].time;
			i = j + 3;
		} else {
			i = j + 2;
		}
		if (walk_after > 0xFFFF || out.rides.size() >= 255) {
			fits = false;  // пересадка или число поездок не помещаются в запись кеша
		}
		const uint32_t r = net.pos_route[board_k];
		out.rides.push_back(TransitRide{ r, uint8_t(net.pos_index[board_k]), uint8_t(net.pos_index[alight_k]),
				uint16_t(std::min<uint64_t>(walk_after, 0xFFFF)) });
	}
	return fits;
}

void TransitSearch::save(uint32_t period, bool seeded, StopTree &out) const {
	const RouteNetwork &net = *net_;
	const uint32_t S = net.stop_count();
	out.net_ = net_;
	out.period_ = period;
	out.seeded_ = seeded;
	out.stops_.assign(S, StopTree::Stop());
	out.boarded_.assign((size_t(net.pos_count()) + 63) / 64, 0);
	for (uint32_t v : touched_) {
		const Label &l = label_[v];
		if (v < S) {
			out.stops_[v].from = l.pred == kRouteNone ? kRouteNone : l.pred - S;
		} else if (v < 2 * S) {
			out.stops_[v - S].cost = l.cost;
			out.stops_[v - S].alight = l.pred - 2 * S;
		} else if (l.pred < S) {
			const uint32_t k = v - 2 * S;
			out.boarded_[k / 64] |= uint64_t(1) << (k % 64);
		}
	}
}

bool StopTree::extract(uint32_t end_stop, TransitPath &out) const {
	const RouteNetwork &net = *net_;
	out.rides.clear();
	bool fits = true;
	uint64_t total = 0;
	uint32_t walk_after = 0;
	uint32_t stop = end_stop;
	while (true) {
		// От выхода назад до посадки, затем к выходу прежней поездки или к началу пути.
		const uint32_t alight = stops_[stop].alight;
		const uint32_t r = net.pos_route[alight];
		uint32_t k = alight;
		while (((boarded_[k / 64] >> (k % 64)) & 1) == 0) {
			--k;
			total += net.pos_ride_s[k];
		}
		--k;
		total += net.pos_ride_s[k] + net.route_headway(r, period_) / 2;
		fits = fits && walk_after <= 0xFFFF && out.rides.size() < 255;
		out.rides.push_back(TransitRide{ r, uint8_t(net.pos_index[k]), uint8_t(net.pos_index[alight]),
				uint16_t(std::min<uint32_t>(walk_after, 0xFFFF)) });
		const uint32_t board = net.pos_stop[k];
		const uint32_t from = stops_[board].from;
		if (from == kRouteNone) {
			out.start_stop = board;
			break;
		}
		walk_after = 0;
		if (from != board) {
			const auto first = net.transfer_to.begin() + std::ptrdiff_t(net.transfer_first[from]);
			const auto last = net.transfer_to.begin() + std::ptrdiff_t(net.transfer_first[from + 1]);
			walk_after = net.transfer_s[size_t(std::lower_bound(first, last, board) - net.transfer_to.begin())];
		}
		total += walk_after;
		stop = from;
	}
	std::reverse(out.rides.begin(), out.rides.end());
	out.core_s = uint32_t(total);
	return fits && total <= 7 * 86400;
}

// ---------- Ключи ----------

bool PathKey::operator<(const PathKey &o) const {
	if (tree != o.tree) {
		return tree < o.tree;
	}
	if (origin != o.origin) {
		return origin < o.origin;
	}
	if (period != o.period) {
		return period < o.period;
	}
	return end_stop < o.end_stop;
}

size_t PathKeyHash::operator()(const PathKey &k) const {
	// Все поля ключа перемешиваются в младшие биты (финализатор SplitMix64): по ним выбирается ячейка таблицы.
	auto mix = [](uint64_t z) {
		z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ull;
		z = (z ^ (z >> 27)) * 0x94D049BB133111EBull;
		return z ^ (z >> 31);
	};
	return size_t(mix(mix(k.origin) ^ (uint64_t(k.end_stop) << 16 | uint64_t(k.period) << 8 | uint64_t(k.tree))));
}

uint64_t reroute_origin(uint32_t stop, uint32_t skip_route) {
	return uint64_t(stop) << 32 | skip_route;
}

uint64_t cell_key(const RouteNetwork &net, const RoutePoint &p) {
	const double cell = net.params.cell_size_m;
	const int32_t cx = int32_t(std::floor(p.x / cell));
	const int32_t cy = int32_t(std::floor(p.y / cell));
	return uint64_t(uint32_t(cx)) << 32 | uint32_t(cy);
}

RoutePoint cell_center(const RouteNetwork &net, uint64_t key) {
	const double cell = net.params.cell_size_m;
	const int32_t cx = int32_t(uint32_t(key >> 32));
	const int32_t cy = int32_t(uint32_t(key));
	return RoutePoint{ (double(cx) + 0.5) * cell, (double(cy) + 0.5) * cell };
}

// ---------- Кеш ----------

namespace {

constexpr uint64_t kSlotBytes = 40;
constexpr uint64_t kIndexBytes = 8;  // ячейки таблицы при заполнении не больше половины

// Рост массивов на четверть, а не вдвое: ёмкость ненамного больше учтённой памяти.
template <typename T>
void grow_gently(std::vector<T> &v, size_t need) {
	if (need > v.capacity()) {
		v.reserve(std::max(need, v.capacity() + v.capacity() / 4 + 64));
	}
}

} // namespace

uint64_t PathCache::entry_bytes(size_t rides) {
	return kSlotBytes + rides * sizeof(TransitRide) + kIndexBytes;
}

PathCache::PathCache(uint64_t limit_bytes) : limit_(limit_bytes) {
	static_assert(sizeof(Slot) == kSlotBytes, "слот кеша — 40 байт");
}

void PathCache::clear() {
	slots_.clear();
	free_slots_.clear();
	pool_.clear();
	free_rides_.clear();
	table_.clear();
	clock_ = 0;
	std::vector<std::pair<uint32_t, uint32_t>>().swap(victims_);
	live_bytes_ = 0;
	free_rides_count_ = 0;
	const uint64_t peak = stats_.peak_bytes;
	stats_ = PathCacheStats();
	stats_.peak_bytes = peak;
}

std::vector<uint32_t> PathCache::live_slots() const {
	std::vector<uint32_t> out;
	for (uint32_t slot : table_) {
		if (slot != kRouteNone) {
			out.push_back(slot);
		}
	}
	std::sort(out.begin(), out.end(), [&](uint32_t a, uint32_t b) { return key(a) < key(b); });
	return out;
}

PathKey PathCache::key(uint32_t slot) const {
	const Slot &s = slots_[slot];
	PathKey k;
	k.origin = s.origin;
	k.end_stop = s.end_stop;
	k.period = s.period;
	k.tree = TransitTree(s.tree);
	return k;
}

TransitPath PathCache::path(uint32_t slot) const {
	const Slot &s = slots_[slot];
	TransitPath p;
	p.start_stop = s.start_stop;
	p.core_s = s.core_s;
	p.rides.assign(pool_.begin() + s.ride_at, pool_.begin() + s.ride_at + s.rides);
	return p;
}

bool PathCache::same(uint32_t slot, const PathKey &key) const {
	const Slot &s = slots_[slot];
	return s.origin == key.origin && s.end_stop == key.end_stop && s.period == key.period && s.tree == uint8_t(key.tree);
}

size_t PathCache::lookup(const PathKey &key) const {
	const size_t mask = table_.size() - 1;
	size_t i = PathKeyHash()(key) & mask;
	while (table_[i] != kRouteNone && !same(table_[i], key)) {
		i = (i + 1) & mask;
	}
	return i;
}

void PathCache::grow_table() {
	std::vector<uint32_t> old;
	old.swap(table_);
	table_.assign(old.empty() ? 1024 : old.size() * 2, kRouteNone);
	for (uint32_t slot : old) {
		if (slot != kRouteNone) {
			table_[lookup(key(slot))] = slot;
		}
	}
}

// Удаление из линейного пробирования со сдвигом назад: цепочки остальных ключей не рвутся.
void PathCache::erase_index(uint32_t slot) {
	const size_t mask = table_.size() - 1;
	size_t i = lookup(key(slot));
	table_[i] = kRouteNone;
	size_t j = i;
	while (true) {
		j = (j + 1) & mask;
		if (table_[j] == kRouteNone) {
			break;
		}
		const size_t home = PathKeyHash()(key(table_[j])) & mask;
		// Элемент j можно перенести в дыру i, если его место home не лежит циклически в (i, j].
		const bool between = i <= j ? (home > i && home <= j) : (home > i || home <= j);
		if (!between) {
			table_[i] = table_[j];
			table_[j] = kRouteNone;
			i = j;
		}
	}
}

void PathCache::touch(uint32_t slot) {
	if (clock_ == 0xFFFFFFFFu) {  // отметки кончились: давность начинается заново
		for (Slot &s : slots_) {
			s.stamp.set(0);
		}
		victims_.clear();
		clock_ = 0;
	}
	slots_[slot].stamp.set(++clock_);
}

uint32_t PathCache::find(const PathKey &key) {
	if (table_.empty()) {
		return kRouteNone;
	}
	const uint32_t slot = table_[lookup(key)];
	if (slot == kRouteNone) {
		return kRouteNone;
	}
	++stats_.hits;
	touch(slot);
	return slot;
}

uint32_t PathCache::pin_shared(const PathKey &key, PathCacheDelta &delta) {
	if (table_.empty()) {
		return kRouteNone;
	}
	const uint32_t slot = table_[lookup(key)];
	if (slot == kRouteNone) {
		return kRouteNone;
	}
	Slot &s = slots_[slot];
	++delta.hits;
	s.stamp.set(clock_);
	delta.pinned += s.pins.value.fetch_add(1, std::memory_order_relaxed) == 0;
	return slot;
}

void PathCache::unpin_shared(uint32_t slot, PathCacheDelta &delta) {
	delta.pinned -= slots_[slot].pins.value.fetch_sub(1, std::memory_order_relaxed) == 1;
}

void PathCache::merge(PathCacheDelta &delta) {
	stats_.hits += delta.hits;
	stats_.pinned = uint64_t(int64_t(stats_.pinned) + delta.pinned);
	delta = PathCacheDelta();
}

// Самая давняя четверть незакреплённых записей, от недавних к давним. Список действует, пока не
// кончится: запись, которую с тех пор использовали или закрепили, пропускается по отметке, а
// остальные всегда свежее списка.
void PathCache::collect_victims() {
	std::vector<std::pair<uint32_t, uint32_t>> all;
	all.reserve(size_t(stats_.entries));
	for (uint32_t i = 0; i < slots_.size(); ++i) {
		if (slots_[i].used && slots_[i].pins.get() == 0) {
			all.push_back({ slots_[i].stamp.get(), i });
		}
	}
	const size_t keep = std::min(all.size(), all.size() / 4 + 64);
	std::nth_element(all.begin(), all.begin() + std::ptrdiff_t(keep), all.end());
	std::sort(all.begin(), all.begin() + std::ptrdiff_t(keep), std::greater<std::pair<uint32_t, uint32_t>>());
	victims_.assign(all.begin(), all.begin() + std::ptrdiff_t(keep));
	victims_.shrink_to_fit();
}

void PathCache::evict_to(uint64_t target) {
	while (live_bytes_ > target) {
		if (victims_.empty()) {
			collect_victims();
			if (victims_.empty()) {
				return;  // остались только закреплённые
			}
		}
		const auto [stamp, i] = victims_.back();
		victims_.pop_back();
		Slot &s = slots_[i];
		if (!s.used || s.pins.get() != 0 || s.stamp.get() != stamp) {
			continue;
		}
		erase(i);
		++stats_.evictions;
	}
}

void PathCache::erase(uint32_t i) {
	Slot &s = slots_[i];
	erase_index(i);
	live_bytes_ -= entry_bytes(s.rides);
	free_rides_count_ += s.rides;
	--stats_.entries;
	if (s.rides > 0) {
		if (free_rides_.size() <= s.rides) {
			free_rides_.resize(size_t(s.rides) + 1);
		}
		free_rides_[s.rides].push_back(s.ride_at);
	}
	s = Slot();
	free_slots_.push_back(i);
}

void PathCache::drop_tag(uint8_t tag) {
	for (uint32_t i = 0; i < slots_.size(); ++i) {
		if (slots_[i].used && slots_[i].pins.get() == 0 && tree_tag(TransitTree(slots_[i].tree)) == tag) {
			erase(i);
		}
	}
}

uint64_t PathCache::allocated_bytes() const {
	uint64_t free_lists = free_rides_.capacity() * sizeof(free_rides_[0]);
	for (const auto &f : free_rides_) {
		free_lists += f.capacity() * sizeof(uint32_t);
	}
	return slots_.capacity() * sizeof(Slot) + free_slots_.capacity() * sizeof(uint32_t) +
			pool_.capacity() * sizeof(TransitRide) + table_.capacity() * sizeof(uint32_t) +
			victims_.capacity() * sizeof(victims_[0]) + free_lists;
}

uint32_t PathCache::insert(const PathKey &key, const TransitPath &path) {
	const uint32_t found = find(key);
	if (found != kRouteNone) {
		return found;
	}
	const size_t n = path.rides.size();
	const uint64_t bytes = entry_bytes(n);
	if (live_bytes_ + bytes > limit_) {
		evict_to(limit_ > bytes ? limit_ - bytes : 0);
	}
	// Свободные участки пула переиспользуются только записями той же длины, поэтому они входят в
	// предел; при нехватке места или большой доле свободного пул уплотняется.
	// Перед уплотнением освобождается запас в восьмую часть предела, чтобы уплотнение не повторялось на
	// каждой следующей вставке.
	if (free_rides_count_ > 0 && live_bytes_ + free_rides_count_ * sizeof(TransitRide) + bytes > limit_) {
		const uint64_t reserve = limit_ / 8 + bytes;
		evict_to(limit_ > reserve ? limit_ - reserve : 0);
		compact();
	} else if (free_rides_count_ * 4 > pool_.size() + 1024) {
		compact();
	}
	if ((stats_.entries + 1) * 2 > table_.size()) {
		grow_table();
	}
	uint32_t i;
	if (!free_slots_.empty()) {
		i = free_slots_.back();
		free_slots_.pop_back();
	} else {
		grow_gently(slots_, slots_.size() + 1);
		i = uint32_t(slots_.size());
		slots_.emplace_back();
	}
	uint32_t at = 0;
	if (n > 0) {
		if (free_rides_.size() <= n) {
			free_rides_.resize(n + 1);
		}
		if (!free_rides_[n].empty()) {
			at = free_rides_[n].back();
			free_rides_[n].pop_back();
			free_rides_count_ -= n;
		} else {
			grow_gently(pool_, pool_.size() + n);
			at = uint32_t(pool_.size());
			pool_.resize(pool_.size() + n);
		}
		std::copy(path.rides.begin(), path.rides.end(), pool_.begin() + at);
	}
	Slot &s = slots_[i];
	s.origin = key.origin;
	s.end_stop = key.end_stop;
	s.period = key.period;
	s.tree = uint8_t(key.tree);
	s.rides = uint8_t(n);
	s.used = 1;
	s.start_stop = path.start_stop;
	s.core_s = path.core_s;
	s.pins.set(0);
	s.ride_at = at;
	touch(i);
	table_[lookup(key)] = i;
	++stats_.entries;
	++stats_.inserts;
	live_bytes_ += bytes;
	stats_.bytes = live_bytes_ + free_rides_count_ * sizeof(TransitRide);
	if (stats_.bytes > limit_) {
		++stats_.over_limit;
	}
	stats_.peak_bytes = std::max(stats_.peak_bytes, stats_.bytes);
	return i;
}

// Поездки живых записей переносятся в новый плотный пул; свободных участков не остаётся.
void PathCache::compact() {
	std::vector<TransitRide> pool;
	pool.reserve(pool_.size() - free_rides_count_);
	for (Slot &s : slots_) {
		if (s.used && s.rides > 0) {
			const uint32_t at = uint32_t(pool.size());
			pool.insert(pool.end(), pool_.begin() + s.ride_at, pool_.begin() + s.ride_at + s.rides);
			s.ride_at = at;
		}
	}
	pool_.swap(pool);
	std::vector<std::vector<uint32_t>>().swap(free_rides_);
	free_rides_count_ = 0;
	stats_.bytes = live_bytes_;
	++stats_.compactions;
}

void PathCache::pin(uint32_t slot) {
	Shared &pins = slots_[slot].pins;
	pins.set(pins.get() + 1);
	stats_.pinned += pins.get() == 1;
}

void PathCache::unpin(uint32_t slot) {
	Shared &pins = slots_[slot].pins;
	if (pins.get() > 0) {
		pins.set(pins.get() - 1);
		stats_.pinned -= pins.get() == 0;
	}
}

} // namespace mesim
