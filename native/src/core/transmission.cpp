#include "mesim/transmission.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <new>
#include <string>
#include <tuple>

#include "mesim/event_queue.h"
#include "mesim/rng.h"
#include "parallel.h"
#include "worker_pool.h"

namespace mesim {

namespace {

constexpr uint32_t kShards = 64;
constexpr uint32_t kHot = 0x80000000u;  // бит времени группы: в этом окне меняется заразность
constexpr uint32_t kNoPlace = (1u << 30) - 1;  // запись о заражении без группы
constexpr size_t kVisitorNode = 48;       // узел дерева заразных посетителей, оценка
constexpr double kRiskSpan = 31.0;      // риск между проверками; int32 остатка вмещает 32

Status bad(const char *what) {
	return Status::error(StatusCode::invalid_argument, std::string("Заражение: ") + what);
}

void prefetch_line(const void *p) {
#if defined(__GNUC__) || defined(__clang__)
	__builtin_prefetch(p);
#else
	(void)p;
#endif
}

} // namespace

const char *presence_kind_name(PresenceKind kind) {
	static const char *const kNames[kPresenceKinds] = { "household", "collective", "visit", "ride" };
	return kind < PresenceKind::count ? kNames[int(kind)] : "?";
}

TransmissionSim::TransmissionSim() = default;
TransmissionSim::~TransmissionSim() = default;

// ---------- Группы ----------

// Соседние семьи — в одной доле: они рядом и в памяти.
uint32_t TransmissionSim::shard_of(uint32_t group) {
	return (group >> 6) * 0x9E3779B1u >> 26;
}

// Средняя заразность остальных присутствующих × ставка вида.
uint32_t TransmissionSim::slope(const Group &g, uint32_t group) const {
	if (g.sources == 0 || g.present < 2) {
		return 0;
	}
	return uint32_t(uint64_t(g.sources) * rate_[int(layout_.kind(group))] / (uint64_t(g.present - 1) * kDiseaseUnit));
}

uint64_t TransmissionSim::risk_at(const Group &g, uint32_t group, uint32_t t) const {
	return g.risk + uint64_t(slope(g, group)) * (t - g.t);
}

void TransmissionSim::touch(Group &g, uint32_t group, uint32_t t) const {
	g.risk = risk_at(g, group, t);
	g.t = t;
}

// Доля риска группы жителю, 2⁻²⁶; концы присутствия округляются отдельно.
uint64_t TransmissionSim::gain(uint32_t id, uint32_t group, uint64_t risk) const {
	return risk * susceptibility(id, group) >> 16;
}

uint32_t TransmissionSim::susceptibility(uint32_t id, uint32_t group) const {
	const uint32_t s = params_.health[disease_->health(id)].susceptibility;
	return masked(id, group) ? s * mask_receiver_ >> 10 : s;
}

// Вклад жителя с такой заразностью в сумму группы.
uint32_t TransmissionSim::source_of(uint32_t id, uint32_t group, uint32_t infectiousness) const {
	return infectiousness != 0 && masked(id, group) ? infectiousness * mask_source_ >> 10 : infectiousness;
}

void TransmissionSim::remember(Shard &s, Group &g, const Change &c) const {
	s.history.push_back({ g.last, c.id, c.t, c.sources, c.present });
	g.last = s.base + uint32_t(s.history.size()) - 1;
}

void TransmissionSim::apply(Shard &s, Group &g, const Change &c) const {
	g.sources += uint32_t(int32_t(c.sources));
	g.present += uint32_t(int32_t(c.present));
	if (c.sources == 0 || layout_.kind(c.group) != PresenceKind::visit) {
		return;
	}
	// Смена стадии (present == 0) оставляет в списке того, кто и теперь заразен.
	if (c.present > 0 || (c.present == 0 && source_of(c.id, c.group, disease_->infectiousness(c.id)) > 0)) {
		s.visitors.insert({ c.group, c.id });
	} else {
		s.visitors.erase({ c.group, c.id });
	}
}

void TransmissionSim::mark(uint32_t id, bool on) {
	const uint64_t bit = uint64_t(1) << (id & 63);
	marks_[id >> 6] = on ? marks_[id >> 6] | bit : marks_[id >> 6] & ~bit;
}

// ---------- Подготовка ----------

Status TransmissionSim::init(const PresenceView &view, DiseaseSim &disease, const DiseaseParams &params, uint64_t seed,
		WorkerPool &pool, const TransmissionOptions &options) {
	view_ = nullptr;
	const PresenceLayout layout = view.presence_layout();
	if (layout.total() >= kHot) {
		return Status::error(StatusCode::limit_exceeded, "Заражение: слишком много групп присутствия");
	}
	if (options.sweep_s == 0 || options.sweep_s % kSecondsPerMinute != 0 || options.sweep_s > kSecondsPerDay) {
		return bad("период проверки кратен минуте и не длиннее суток");
	}
	if (params.health_count == 0 || params.duration_s[int(CourseDuration::latent)][0] < options.sweep_s) {
		return bad("латентный период короче периода проверки");
	}
	if (!(options.mask_source >= 0.0 && options.mask_source <= 1.0 && options.mask_receiver >= 0.0 && options.mask_receiver <= 1.0)) {
		return bad("множитель маски вне [0, 1]");
	}
	mask_source_ = uint32_t(std::floor(options.mask_source * kDiseaseUnit + 0.5));
	mask_receiver_ = uint32_t(std::floor(options.mask_receiver * kDiseaseUnit + 0.5));
	mask_kinds_ = 0;
	masks_.clear();
	double fastest = 0.0;
	for (int k = 0; k < kPresenceKinds; ++k) {
		const double rate = options.rate_per_h[k];
		if (!(rate >= 0.0 && rate <= kMaxContactRate)) {
			return bad("ставка группы вне диапазона 0–10 в час");
		}
		rate_[k] = uint32_t(std::floor(rate / 3600.0 * 4294967296.0 + 0.5));
		fastest = std::max(fastest, rate / 3600.0);
	}
	double factor = 0.0;
	for (uint16_t q : params.infectiousness) {
		factor = std::max(factor, double(q) / kDiseaseUnit);
	}
	double susceptible = 0.0;
	for (uint32_t h = 0; h < params.health_count; ++h) {
		susceptible = std::max(susceptible, double(params.health[h].susceptibility) / kDiseaseUnit);
	}
	fastest *= factor * susceptible;
	sweep_every_ = options.sweep_s;
	if (fastest * sweep_every_ > kRiskSpan) {
		sweep_every_ = uint32_t(kRiskSpan / fastest) / kSecondsPerMinute * kSecondsPerMinute;
	}
	persons_ = disease.persons();
	disease_ = &disease;
	pool_ = &pool;
	params_ = params;
	options_ = options;
	layout_ = layout;
	key_ = rng_stream_key(seed, RngStream::transmission);
	now_ = disease.now();
	next_sweep_ = (now_ / sweep_every_ + 1) * sweep_every_;
	groups_.assign(size_t(layout.total()), Group());
	left_.reset(new (std::nothrow) std::atomic<uint32_t>[std::max<size_t>(1, persons_)]);
	if (!left_) {
		return Status::error(StatusCode::limit_exceeded, "Заражение: не хватает памяти");
	}
	marks_.assign(persons_ / 64 + 1, 0);
	shards_.assign(kShards, Shard());
	lanes_ = std::vector<Lane>(pool.size());
	for (Lane &lane : lanes_) {
		lane.bins.resize(kShards);
	}
	log_.clear();
	origins_.clear();
	origin_of_.reset();
	if (options.keep_origins && (layout.total() >= kNoPlace || !origin_of_.allocate(persons_))) {
		return Status::error(StatusCode::limit_exceeded, "Заражение: не хватает памяти");
	}
	stats_ = TransmissionStats();
	view_ = &view;
	pool.run(persons_, 65536, [&](size_t a, size_t b, unsigned) {
		for (size_t id = a; id < b; ++id) {
			left_[id].store(infection_risk_limit(key_, uint32_t(id)), std::memory_order_relaxed);
		}
	});
	auto add = [this](uint32_t id, uint32_t group) {
		if (group != kNoGroup && disease_->stage(id) != Stage::D) {
			const uint32_t q = disease_->infectiousness(id);
			groups_[group].t = now_;
			apply(shards_[shard_of(group)], groups_[group], { id, group, now_, int16_t(q), 1, 0 });
		}
	};
	std::vector<uint32_t> standing(65536);
	for (size_t first = 0; first < persons_; first += standing.size()) {
		const uint32_t n = uint32_t(std::min(standing.size(), persons_ - first));
		view.standing_groups(uint32_t(first), n, standing.data());
		for (uint32_t i = 0; i < n; ++i) {
			add(uint32_t(first) + i, standing[i]);
		}
	}
	std::vector<PresentRider> riders;
	for (size_t c = 0; c < view.carriers(); ++c) {
		view.riders(c, riders);
		for (const PresentRider &r : riders) {
			add(r.id, r.group);
		}
	}
	return Status::success();
}

Status TransmissionSim::infect(uint32_t id, bool without_latent) {
	if (view_ == nullptr || disease_->now() != now_) {
		return Status::error(StatusCode::invalid_state, "Заражение: расчёт не подготовлен");
	}
	const Status status = disease_->infect(id, now_, without_latent);
	if (!status.ok()) {
		return status;
	}
	const uint32_t group = view_->present_group(id);
	const uint32_t q = group != kNoGroup ? source_of(id, group, disease_->infectiousness(id)) : 0;
	if (q > 0) {
		Shard &s = shards_[shard_of(group)];
		Group &g = groups_[group];
		const Change c{ id, group, now_, int16_t(q), 0, 0 };
		touch(g, group, now_);
		remember(s, g, c);
		apply(s, g, c);
	}
	++stats_.seeds;
	record({ now_, id, kNoSource, PresencePlace() });
	return Status::success();
}

Status TransmissionSim::set_masks(uint8_t kinds, const std::vector<uint64_t> &who) {
	if (view_ == nullptr || disease_->now() != now_ || (kinds & 1) != 0 || kinds >> kPresenceKinds != 0 ||
			who.size() < (persons_ + 63) / 64) {
		return Status::error(StatusCode::invalid_argument, "Заражение: маски не подходят этому расчёту");
	}
	if (kinds == mask_kinds_ && who == masks_) {
		return Status::success();
	}
	// После проверки порог никто не перешёл и история пуста: дальше нужен только риск с этой секунды.
	const Status status = sweep();
	if (!status.ok()) {
		return status;
	}
	const uint8_t old_kinds = mask_kinds_;
	masks_.resize(who.size(), 0);
	auto each = [&](uint32_t id, uint32_t group, Lane &lane) {
		const uint32_t bit = 1u << int(layout_.kind(group));
		const bool before = (old_kinds & bit) != 0 && (masks_[id >> 6] >> (id & 63) & 1) != 0;
		const bool after = (kinds & bit) != 0 && (who[id >> 6] >> (id & 63) & 1) != 0;
		if (before == after) {
			return;
		}
		const Stage stage = disease_->stage(id);
		if (stage == Stage::S) {
			// Набранное по прежнему множителю остаётся, доля входа переводится на новый.
			const uint64_t risk = risk_at(groups_[group], group, now_);
			if (risk != 0) {
				const uint32_t s = params_.health[disease_->health(id)].susceptibility, m = s * mask_receiver_ >> 10;
				const uint64_t was = risk * (before ? m : s) >> 16, is = risk * (after ? m : s) >> 16;
				left_[id].fetch_add(uint32_t(is) - uint32_t(was), std::memory_order_relaxed);
			}
			return;
		}
		const uint32_t q = params_.infectiousness[int(stage)];
		if (q != 0 && stage != Stage::D) {
			const int delta = int(q) - int(q * mask_source_ >> 10);
			if (delta != 0) {
				lane.bins[shard_of(group)].push_back({ id, group, now_, int16_t(after ? -delta : delta), 0, 0 });
			}
		}
	};
	pool_->run(persons_, 65536, [&](size_t a, size_t b, unsigned w) {
		Lane &lane = lanes_[w];
		lane.buffer.resize(b - a);
		view_->standing_groups(uint32_t(a), uint32_t(b - a), lane.buffer.data());
		for (size_t i = 0; i < b - a; ++i) {
			if (lane.buffer[i] != kNoGroup) {
				each(uint32_t(a + i), lane.buffer[i], lane);
			}
		}
	});
	pool_->run(view_->carriers(), 64, [&](size_t a, size_t b, unsigned w) {
		Lane &lane = lanes_[w];
		for (size_t c = a; c < b; ++c) {
			view_->riders(c, lane.riders);
			for (const PresentRider &r : lane.riders) {
				each(r.id, r.group, lane);
			}
		}
	});
	mask_kinds_ = kinds;
	masks_ = who;
	// Суммы заразности меняются после всех чтений риска; порядок внутри группы не важен: секунда одна.
	pool_->run(kShards, 1, [&](size_t a, size_t b, unsigned) {
		for (size_t s = a; s < b; ++s) {
			for (Lane &from : lanes_) {
				for (const Change &c : from.bins[s]) {
					Group &g = groups_[c.group];
					touch(g, c.group, now_);
					apply(shards_[s], g, c);
				}
				from.bins[s].clear();
			}
		}
	});
	return Status::success();
}

// Новые сутки: коды вагонов позавчерашних рейсов переходят к сегодняшним, их риск — с нуля.
void TransmissionSim::clear_rides(uint32_t day) {
	const size_t first = layout_.first_ride(day);
	pool_->run(layout_.rides, 65536, [&](size_t a, size_t b, unsigned w) {
		for (size_t g = first + a; g < first + b; ++g) {
			lanes_[w].violations += groups_[g].present != 0;
			groups_[g] = Group();
		}
	});
}

// ---------- Окно ----------

Status TransmissionSim::on_window(uint32_t begin, uint32_t end, const std::vector<const std::vector<PresenceEvent> *> &events) {
	if (view_ == nullptr || begin != now_ || end <= begin || end - begin > kSecondsPerMinute) {
		return Status::error(StatusCode::invalid_state, "Заражение: окно начинается не с текущего времени");
	}
	const auto start = std::chrono::steady_clock::now();
	if (begin % kSecondsPerDay == 0) {
		clear_rides(begin / kSecondsPerDay);
	}
	Status status = disease_->advance_to(end);
	if (!status.ok()) {
		return status;
	}
	// Кто в этом окне сменил заразность или умер: их события разбираются отдельно, по времени.
	std::vector<StageRecord> changes = disease_->changes();
	changes.erase(std::remove_if(changes.begin(), changes.end(), [this](const StageRecord &r) {
		return r.to != Stage::D && params_.infectiousness[int(r.from)] == params_.infectiousness[int(r.to)];
	}), changes.end());
	for (const StageRecord &r : changes) {
		mark(r.id, true);
	}
	for (const std::vector<PresenceEvent> *list : events) {
		stats_.events += list->size();
		pool_->run(list->size(), 4096, [&](size_t a, size_t b, unsigned w) {
			Lane &lane = lanes_[w];
			for (size_t i = a; i < b; ++i) {
				if (i + 16 < list->size()) {
					disease_->prefetch((*list)[i + 16].id);
				}
				const PresenceEvent &e = (*list)[i];
				if (marked(e.id)) {
					lane.marked.push_back(e);
				} else {
					const Stage stage = disease_->stage(e.id);
					bin(lane, e, params_.infectiousness[int(stage)], stage == Stage::S, stage == Stage::D);
				}
			}
		});
	}
	if (!changes.empty()) {
		split_marked(changes);
	}
	pool_->run(kShards, 1, [&](size_t a, size_t b, unsigned w) {
		for (size_t s = a; s < b; ++s) {
			run_shard(lanes_[w], uint32_t(s), begin);
		}
	});
	now_ = end;
	pool_->run(kShards, 1, [&](size_t a, size_t b, unsigned w) {
		for (size_t s = a; s < b; ++s) {
			check_passed(lanes_[w], shards_[s]);
		}
	});
	stats_.events_s += seconds_since(start);
	status = infect_found(true);
	size_t history = 0;
	for (Shard &s : shards_) {
		s.passages.clear();
		history += s.history.size();
	}
	if (status.ok() && (end >= next_sweep_ || history > options_.history_limit)) {
		status = sweep();
	}
	for (Lane &lane : lanes_) {
		stats_.violations += lane.violations;
		lane.violations = 0;
	}
	return status;
}

void TransmissionSim::bin(Lane &lane, const PresenceEvent &e, uint32_t q, bool susceptible, bool dead) {
	if (dead) {
		return;  // умерший выбыл из группы при переходе (docs/infection.md)
	}
	const int sign = e.enter() ? 1 : -1;
	q = source_of(e.id, e.group(), q);
	lane.bins[shard_of(e.group())].push_back({ e.id, e.group(), e.time, int16_t(sign * int(q)), int8_t(sign), susceptible });
}

// Жители, сменившие заразность в этом окне: стадия действует с секунды перехода, поэтому вход и выход
// в эту секунду — уже с новой, а в группе, где житель был раньше неё, меняется сумма заразности.
void TransmissionSim::split_marked(std::vector<StageRecord> &changes) {
	std::sort(changes.begin(), changes.end(), [](const StageRecord &a, const StageRecord &b) {
		return std::tie(a.id, a.time, a.to) < std::tie(b.id, b.time, b.to);
	});
	std::vector<PresenceEvent> moves;
	for (Lane &lane : lanes_) {
		moves.insert(moves.end(), lane.marked.begin(), lane.marked.end());
		lane.marked.clear();
	}
	std::sort(moves.begin(), moves.end(), [](const PresenceEvent &a, const PresenceEvent &b) {
		return std::tie(a.id, a.time, a.code) < std::tie(b.id, b.time, b.code);
	});
	Lane &lane = lanes_[0];
	size_t m = 0;
	for (size_t i = 0; i < changes.size();) {
		const uint32_t id = changes[i].id;
		mark(id, false);
		size_t end = i;
		while (end < changes.size() && changes[end].id == id) {
			++end;
		}
		size_t m_end = m;
		while (m_end < moves.size() && moves[m_end].id == id) {
			++m_end;
		}
		for (size_t k = m; k < m_end; ++k) {
			Stage stage = changes[i].from;
			for (size_t c = i; c < end && changes[c].time <= moves[k].time; ++c) {
				stage = changes[c].to;
			}
			bin(lane, moves[k], params_.infectiousness[int(stage)], stage == Stage::S, stage == Stage::D);
		}
		const uint32_t last = view_->present_group(id);
		for (size_t c = i; c < end; ++c) {
			// Группа сразу перед переходом: нынешняя, из которой убраны входы и возвращены выходы с тех пор.
			uint32_t group = kNoGroup;
			for (size_t k = m; k <= m_end; ++k) {
				const uint32_t candidate = k < m_end ? moves[k].group() : last;
				if (candidate == kNoGroup) {
					continue;
				}
				int balance = candidate == last;
				for (size_t j = m; j < m_end; ++j) {
					if (moves[j].time >= changes[c].time && moves[j].group() == candidate) {
						balance += moves[j].enter() ? -1 : 1;
					}
				}
				if (balance > 0) {
					group = candidate;
					break;
				}
			}
			if (group != kNoGroup) {
				const int from = int(source_of(id, group, params_.infectiousness[int(changes[c].from)]));
				const int to = int(source_of(id, group, params_.infectiousness[int(changes[c].to)]));
				lane.bins[shard_of(group)].push_back({ id, group, changes[c].time, int16_t(to - from),
						int8_t(changes[c].to == Stage::D ? -1 : 0), 0 });
			}
		}
		i = end;
		m = m_end;
	}
}

// Группы с заразными считаются по времени; у остальных порядок не важен. Вход прибавляет жителю долю
// риска группы, выход вычитает: слагаемые переставимы, поэтому доли считаются в разных потоках.
void TransmissionSim::run_shard(Lane &lane, uint32_t index, uint32_t begin) {
	Shard &s = shards_[index];
	std::vector<Change> &ordered = lane.ordered;
	ordered.clear();
	for (Lane &from : lanes_) {
		for (const Change &c : from.bins[index]) {
			Group &g = groups_[c.group];
			if (c.sources != 0 && (g.t & kHot) == 0) {
				if (g.sources == 0) {
					g.t = begin;
				}
				g.t |= kHot;
			}
		}
	}
	auto settle = [&](const Change &c, const Group &g) {
		if (!c.susceptible) {
			return;
		}
		const uint64_t d = gain(c.id, c.group, g.risk);
		if (d != 0) {
			left_[c.id].fetch_add(c.present > 0 ? uint32_t(d) : 0u - uint32_t(d), std::memory_order_relaxed);
		}
		if (d != 0 || c.present > 0) {
			s.passages.push_back({ c.id, c.group, c.t, c.present > 0, d });
		}
	};
	for (Lane &from : lanes_) {
		const std::vector<Change> &bin = from.bins[index];
		for (size_t i = 0; i < bin.size(); ++i) {
			if (i + 12 < bin.size()) {
				prefetch_line(&groups_[bin[i + 12].group]);
			}
			const Change &c = bin[i];
			Group &g = groups_[c.group];
			if (g.sources > 0 || (g.t & kHot) != 0) {
				ordered.push_back(c);
				continue;
			}
			if (g.risk > 0) {
				settle(c, g);
			}
			if (has_history(g, s)) {
				remember(s, g, c);
			}
			apply(s, g, c);
		}
		from.bins[index].clear();
	}
	std::sort(ordered.begin(), ordered.end(), [](const Change &a, const Change &b) {
		return std::tie(a.group, a.t, a.id, a.present) < std::tie(b.group, b.t, b.id, b.present);
	});
	for (size_t i = 0; i < ordered.size(); ++i) {
		if (i + 12 < ordered.size()) {
			prefetch_line(&groups_[ordered[i + 12].group]);
			prefetch_line(&left_[ordered[i + 12].id]);
			disease_->prefetch(ordered[i + 12].id);
		}
		const Change &c = ordered[i];
		Group &g = groups_[c.group];
		g.t &= ~kHot;
		touch(g, c.group, c.t);
		settle(c, g);
		remember(s, g, c);
		apply(s, g, c);
	}
}

// ---------- Порог ----------

// Остаток порога жителя сейчас, с риском текущей группы.
int32_t TransmissionSim::left_now(uint32_t id, uint32_t group, uint64_t &gained) const {
	gained = group != kNoGroup ? gain(id, group, risk_at(groups_[group], group, now_)) : 0;
	return int32_t(left_[id].load(std::memory_order_relaxed) - uint32_t(gained));
}

// Вышедшие в этом окне. Проверяется весь набранный риск: он только растёт, поэтому порядок событий
// внутри окна здесь не нужен.
void TransmissionSim::check_passed(Lane &lane, const Shard &shard) const {
	for (const Passage &p : shard.passages) {
		if (p.enter) {
			continue;
		}
		uint64_t gained = 0;
		if (left_now(p.id, view_->present_group(p.id), gained) <= 0) {
			Found f;
			f.id = p.id;
			lane.found.push_back(f);
		}
	}
}

// В какой группе риск дошёл до порога: от нынешней назад по входам и выходам окна.
void TransmissionSim::locate(std::vector<Found> &found) {
	for (const Found &f : found) {
		mark(f.id, true);
	}
	std::vector<Passage> passages;
	for (const Shard &s : shards_) {
		for (const Passage &p : s.passages) {
			if (marked(p.id)) {
				passages.push_back(p);
			}
		}
	}
	for (const Found &f : found) {
		mark(f.id, false);
	}
	std::sort(passages.begin(), passages.end(), [](const Passage &a, const Passage &b) {
		return std::tie(a.id, a.t, a.group, a.enter) < std::tie(b.id, b.t, b.group, b.enter);
	});
	pool_->run(found.size(), 16, [&](size_t a, size_t b, unsigned) {
		for (size_t i = a; i < b; ++i) {
			Found &f = found[i];
			const auto first = std::lower_bound(passages.begin(), passages.end(), f.id,
					[](const Passage &p, uint32_t id) { return p.id < id; });
			auto last = first;
			std::vector<const Passage *> enters, leaves;  // по времени
			for (; last != passages.end() && last->id == f.id; ++last) {
				(last->enter ? enters : leaves).push_back(&*last);
			}
			const uint32_t group = view_->present_group(f.id);
			uint64_t gained = 0;
			int64_t left = left_now(f.id, group, gained);
			// Присутствие в группе, закончившееся с долей out: порог перейдён в нём, если до него остаток был.
			auto within = [&](uint32_t g, uint64_t out, uint32_t until) {
				for (size_t k = enters.size(); k-- > 0;) {
					if (enters[k]->group == g && enters[k]->t <= until) {
						const int64_t before = left + int64_t(out - enters[k]->gain);
						if (before <= 0) {
							left = before;
							enters.erase(enters.begin() + std::ptrdiff_t(k));
							return false;
						}
						break;
					}
				}
				f.group = g;
				f.need = uint64_t(int64_t(out) + left);
				return true;
			};
			if (group != kNoGroup && gained > 0 && within(group, gained, now_)) {
				continue;
			}
			for (size_t k = leaves.size(); k-- > 0;) {
				if (within(leaves[k]->group, leaves[k]->gain, leaves[k]->t)) {
					break;
				}
			}
		}
	});
}

// Первая секунда, когда доля риска группы дошла до need, и источник среди заразных этого отрезка:
// история группы разматывается назад от текущего состояния.
void TransmissionSim::resolve(Found &f, std::vector<uint32_t> &members) const {
	if (f.group == kNoGroup) {
		return;
	}
	const Shard &s = shards_[shard_of(f.group)];
	Group g = groups_[f.group];
	const uint32_t factor = susceptibility(f.id, f.group);
	const uint64_t need = ((f.need << 16) + factor - 1) / factor;  // наименьший риск группы с такой долей
	uint64_t risk = risk_at(g, f.group, now_);
	uint32_t end = now_;
	std::vector<std::pair<uint32_t, int32_t>> undone;  // житель, поправка заразности
	for (;;) {
		const uint32_t per_s = slope(g, f.group);
		const bool more = has_history(g, s);
		const Past *past = more ? &s.history[g.last - s.base] : nullptr;
		if (per_s > 0) {
			if (risk < need) {
				return;
			}
			const uint64_t back = (risk - need) / per_s;
			const uint32_t begin = more ? past->t : 0;
			if (back < end - begin) {
				f.t = end - uint32_t(back);
				break;
			}
			risk -= uint64_t(per_s) * (end - begin);
		}
		if (!more) {
			return;
		}
		end = past->t;
		g.sources -= uint32_t(int32_t(past->sources));
		g.present -= uint32_t(int32_t(past->present));
		g.last = past->previous;
		if (past->sources != 0) {
			undone.push_back({ past->id, -past->sources });
		}
	}
	// Заразные на этом отрезке: нынешние с поправками отменённых изменений.
	std::vector<std::pair<uint32_t, int32_t>> parts = std::move(undone);
	members.clear();
	if (!view_->members(f.group, members)) {
		for (auto it = s.visitors.lower_bound({ f.group, 0 }); it != s.visitors.end() && it->first == f.group; ++it) {
			if (view_->present_group(it->second) == f.group) {
				members.push_back(it->second);
			}
		}
	}
	for (uint32_t id : members) {
		const uint32_t q = source_of(id, f.group, disease_->infectiousness(id));
		if (q > 0) {
			parts.push_back({ id, int32_t(q) });
		}
	}
	std::sort(parts.begin(), parts.end());
	std::vector<std::pair<uint32_t, int32_t>> sources;
	int64_t total = 0;
	for (const auto &x : parts) {
		if (sources.empty() || sources.back().first != x.first) {
			sources.push_back({ x.first, 0 });
		}
		sources.back().second += x.second;
		total += x.second;
	}
	if (total <= 0 || uint64_t(total) != g.sources) {
		return;
	}
	// Розыгрыш 0 — порог, поэтому номер источника начинается с 1.
	RngDraws draws(key_, f.id, 0, 0);
	draws.next_u32();
	int64_t r = draws.below(uint64_t(total));
	for (const auto &x : sources) {
		r -= x.second;
		if (r < 0) {
			f.source = x.first;
			break;
		}
	}
	f.ok = true;
}

Status TransmissionSim::infect_found(bool passed) {
	std::vector<Found> found;
	for (Lane &lane : lanes_) {
		found.insert(found.end(), lane.found.begin(), lane.found.end());
		lane.found.clear();
	}
	if (found.empty()) {
		return Status::success();
	}
	const auto start = std::chrono::steady_clock::now();
	std::sort(found.begin(), found.end(), [](const Found &a, const Found &b) { return a.id < b.id; });
	found.erase(std::unique(found.begin(), found.end(), [](const Found &a, const Found &b) { return a.id == b.id; }), found.end());
	if (passed) {
		locate(found);
	}
	pool_->run(found.size(), 4, [&](size_t a, size_t b, unsigned w) {
		for (size_t i = a; i < b; ++i) {
			resolve(found[i], lanes_[w].buffer);
		}
	});
	for (const Found &f : found) {
		if (!f.ok) {
			++stats_.violations;
			return Status::error(StatusCode::invalid_state, "Заражение: секунда или источник не найдены");
		}
		const Status status = disease_->infect(f.id, f.t);
		if (!status.ok()) {
			return status;
		}
		const PresencePlace place = view_->describe(f.group);
		++stats_.infections[int(place.kind)];
		record({ f.t, f.id, f.source, place });
	}
	stats_.resolve_s += seconds_since(start);
	return Status::success();
}

void TransmissionSim::record(const InfectionRecord &r) {
	if (options_.log_all || r.id == options_.watch || (r.source != kNoSource && r.source == options_.watch)) {
		log_.push_back(r);
	}
	if (origin_of_.size() > 0) {
		const bool ride = r.place.kind == PresenceKind::ride;
		const uint32_t index = r.place.a == kNoGroup ? kNoPlace : ride ? r.place.b : r.place.a;
		origins_.push_back({ r.time, r.source, uint32_t(r.place.kind) << 30 | index, r.place.route,
				ride ? r.place.a << 8 | r.place.c : 0 });
		origin_of_[r.id] = uint32_t(origins_.size());
	}
}

// Все присутствующие. После проверки история групп не нужна: раньше неё порог никто не перешёл.
Status TransmissionSim::sweep() {
	const auto start = std::chrono::steady_clock::now();
	auto check = [this](Lane &lane, uint32_t id, uint32_t group) {
		const Group &g = groups_[group];
		if (g.risk == 0 && g.sources == 0) {
			return;
		}
		if (disease_->stage(id) != Stage::S || (g.sources == 0 && !has_history(g, shards_[shard_of(group)]))) {
			return;
		}
		uint64_t gained = 0;
		const int32_t left = left_now(id, group, gained);
		if (left <= 0) {
			Found f;
			f.id = id;
			f.group = group;
			f.need = uint64_t(int64_t(gained) + left);
			lane.found.push_back(f);
		}
	};
	pool_->run(persons_, 65536, [&](size_t a, size_t b, unsigned w) {
		Lane &lane = lanes_[w];
		lane.buffer.resize(b - a);
		view_->standing_groups(uint32_t(a), uint32_t(b - a), lane.buffer.data());
		for (size_t i = 0; i < b - a; ++i) {
			if (i + 16 < b - a && lane.buffer[i + 16] != kNoGroup) {
				prefetch_line(&groups_[lane.buffer[i + 16]]);
			}
			if (lane.buffer[i] != kNoGroup) {
				check(lane, uint32_t(a + i), lane.buffer[i]);
			}
		}
	});
	pool_->run(view_->carriers(), 64, [&](size_t a, size_t b, unsigned w) {
		Lane &lane = lanes_[w];
		for (size_t c = a; c < b; ++c) {
			view_->riders(c, lane.riders);
			for (const PresentRider &r : lane.riders) {
				check(lane, r.id, r.group);
			}
		}
	});
	stats_.sweep_s += seconds_since(start);
	const Status status = infect_found(false);
	for (Shard &s : shards_) {
		s.base += uint32_t(s.history.size());
		s.history.clear();
	}
	++stats_.sweeps;
	next_sweep_ = (now_ / sweep_every_ + 1) * sweep_every_;
	return status;
}

// ---------- Выход ----------

std::vector<InfectionRecord> TransmissionSim::log() const {
	std::vector<InfectionRecord> out = log_;
	std::sort(out.begin(), out.end(), [](const InfectionRecord &a, const InfectionRecord &b) {
		return std::tie(a.time, a.id) < std::tie(b.time, b.id);
	});
	return out;
}

bool TransmissionSim::origin(uint32_t id, InfectionRecord &out) const {
	if (id >= origin_of_.size() || origin_of_[id] == 0) {
		return false;
	}
	const Origin &o = origins_[origin_of_[id] - 1];
	const uint32_t index = o.place & kNoPlace;
	out = InfectionRecord{ o.time, id, o.source, PresencePlace() };
	out.place.kind = PresenceKind(o.place >> 30);
	out.place.a = index == kNoPlace ? kNoGroup : index;
	if (out.place.kind == PresenceKind::ride) {
		out.place.a = o.day_wagon >> 8;
		out.place.b = index;
		out.place.c = o.day_wagon & 255;
		out.place.route = o.route;
	}
	return true;
}

uint64_t TransmissionSim::memory_bytes() const {
	uint64_t bytes = groups_.capacity() * sizeof(Group) + persons_ * sizeof(uint32_t) +
			(marks_.capacity() + masks_.capacity()) * sizeof(uint64_t) +
			origin_of_.bytes() + origins_.size() * sizeof(Origin);
	for (const Shard &s : shards_) {
		bytes += s.history.capacity() * sizeof(Past) + s.visitors.size() * kVisitorNode + s.passages.capacity() * sizeof(Passage);
	}
	for (const Lane &lane : lanes_) {
		for (const auto &b : lane.bins) {
			bytes += b.capacity() * sizeof(Change);
		}
		bytes += lane.ordered.capacity() * sizeof(Change) + lane.buffer.capacity() * sizeof(uint32_t);
	}
	return bytes;
}

bool TransmissionSim::groups_consistent() const {
	std::vector<uint32_t> present(groups_.size()), sources(groups_.size());
	for (uint32_t id = 0; id < persons_; ++id) {
		const uint32_t group = view_->present_group(id);
		if (group != kNoGroup && disease_->stage(id) != Stage::D) {
			++present[group];
			sources[group] += source_of(id, group, disease_->infectiousness(id));
		}
	}
	for (size_t g = 0; g < groups_.size(); ++g) {
		if (groups_[g].present != present[g] || groups_[g].sources != sources[g]) {
			return false;
		}
	}
	return true;
}

} // namespace mesim
