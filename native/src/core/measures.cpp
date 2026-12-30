#include "mesim/measures.h"

#include <algorithm>
#include <atomic>
#include <cmath>

#include "mesim/event_queue.h"
#include "mesim/rng.h"
#include "worker_pool.h"

namespace mesim {

namespace {

// Номера розыгрышей жителя в потоке measures; 3 занят пропуском через кордон (docs/cordon.md).
constexpr uint32_t kDrawComply = 0;  // + Measure
constexpr uint32_t kDrawEligible = 2;
constexpr size_t kWordChunk = 1024;  // слов по 64 жителя на порцию потока

bool share(double x) {
	return x >= 0.0 && x <= 1.0;
}

int64_t milli(double x) {
	return int64_t(std::floor(x * 1000.0 + 0.5));
}

uint32_t draw(uint64_t key, uint32_t id, uint32_t n) {
	return RngDraws(key, id, 0, 0, n).next_u32();
}

uint32_t bits_set(uint64_t x) {
	uint32_t n = 0;
	for (; x != 0; x &= x - 1) {
		++n;
	}
	return n;
}

int parts(const Decree &decree) {
	return std::max(1, int(bits_set(decree.places)));
}

} // namespace

const char *decree_event_name(DecreeEvent event) {
	switch (event) {
		case DecreeEvent::issued: return "issued";
		case DecreeEvent::rejected: return "rejected";
		case DecreeEvent::withdrawn: return "withdrawn";
		case DecreeEvent::in_force: return "in_force";
		case DecreeEvent::repealed: return "repealed";
		case DecreeEvent::no_money: return "no_money";
	}
	return "?";
}

Status check_measure_settings(const MeasureSettings &s) {
	bool shares = share(s.fatigue_per_day) && share(s.fatigue_floor) && share(s.mask_source) && share(s.mask_receiver);
	for (double p : s.compliance) {
		shares = shares && share(p);
	}
	for (int r = 0; r < kSocioLevels; ++r) {
		shares = shares && share(s.mask_capability[size_t(r)]) && share(s.remote_eligible[size_t(r)]);
	}
	if (!shares) {
		return Status::error(StatusCode::invalid_argument, "Меры: доля вне [0, 1]");
	}
	auto sum = [](double x) { return x >= 0.0 && x <= kMaxMoneyDays; };
	bool money = sum(s.budget_start) && sum(s.budget_income);
	for (const MeasureSettings::Price &p : s.price) {
		money = money && sum(p.intro) && sum(p.daily);
	}
	if (!money) {
		return Status::error(StatusCode::invalid_argument, "Меры: сумма бюджета вне [0, 10⁶] суточных единиц");
	}
	if (s.grace_days > 36600 || s.estimate_sample > kMaxEstimateSample ||
			std::any_of(s.prepare_h.begin(), s.prepare_h.end(), [](uint32_t h) { return h > 720; })) {
		return Status::error(StatusCode::invalid_argument, "Меры: срок подготовки, начало усталости или выборка слишком велики");
	}
	return Status::success();
}

Status MeasuresSim::init(const MeasureSettings &s, uint64_t seed, const uint16_t *profile, const uint8_t *worker, size_t persons,
		uint32_t interval_s, WorkerPool &pool) {
	*this = MeasuresSim();
	const Status st = check_measure_settings(s);
	if (!st.ok()) {
		return st;
	}
	if (persons == 0 || persons > (size_t(1) << 31) || interval_s == 0 || kSecondsPerDay % interval_s != 0) {
		return Status::error(StatusCode::invalid_argument, "Меры: нет жителей или интервал не делит сутки");
	}
	for (size_t id = 0; id < persons; ++id) {
		if (profile[id] >= kProfileCount) {
			return Status::error(StatusCode::invalid_argument, "Меры: неизвестный профиль жителя");
		}
	}
	profile_ = profile;
	persons_ = persons;
	interval_s_ = interval_s;
	key_ = rng_stream_key(seed, RngStream::measures);
	estimate_key_ = rng_stream_key(seed, RngStream::estimate);
	grace_ = s.grace_days;
	sample_ = s.estimate_sample;
	per_day_ = int32_t(std::floor(s.fatigue_per_day * kFatigueFull + 0.5));
	floor_ = int32_t(std::floor(s.fatigue_floor * kFatigueFull + 0.5));
	tired_cap_ = grace_ + (per_day_ > 0 ? uint32_t((kFatigueFull - floor_ + per_day_ - 1) / per_day_) : 0u);
	for (int m = 0; m < kMeasures; ++m) {
		prepare_s_[m] = s.prepare_h[size_t(m)] * 3600u;
		intro_[m] = milli(s.price[size_t(m)].intro);
		daily_[m] = milli(s.price[size_t(m)].daily);
	}
	money_ = milli(s.budget_start);
	income_ = milli(s.budget_income);
	uint64_t eligible[kSocioLevels];
	for (int r = 0; r < kSocioLevels; ++r) {
		eligible[r] = probability_threshold(s.remote_eligible[size_t(r)]);
		for (int b = 0; b < kBehaviorLevels; ++b) {
			const size_t level = size_t(b * kSocioLevels + r);
			threshold_[size_t(Measure::masks)][level] = probability_threshold(s.compliance[size_t(b)] * s.mask_capability[size_t(r)]);
			threshold_[size_t(Measure::remote)][level] = probability_threshold(s.compliance[size_t(b)]);
		}
	}
	const size_t words = (persons + 63) / 64;
	eligible_.assign(words, 0);
	for (State &state : state_) {
		state.who.assign(words, 0);
	}
	pool.run(words, kWordChunk, [&](size_t a, size_t b, unsigned) {
		for (size_t w = a; w < b; ++w) {
			for (size_t id = w * 64; id < std::min(persons_, w * 64 + 64); ++id) {
				if (worker[id] != 0 && draw(key_, uint32_t(id), kDrawEligible) < eligible[decode_profile(profile_[id]).socio]) {
					eligible_[w] |= uint64_t(1) << (id & 63);
				}
			}
		}
	});
	pool_ = &pool;
	return Status::success();
}

Status MeasuresSim::check_command(const Command &c) {
	const bool places = c.kind == kCommandDecree && c.target == uint32_t(Measure::masks);
	if (!is_command(c.kind) || c.target >= uint32_t(kMeasures) || (places ? c.value < 1 || (c.value & ~int64_t(kMaskPlaces)) != 0 : c.value != 0)) {
		return Status::error(StatusCode::invalid_argument, "Указ: неизвестная мера или места");
	}
	return Status::success();
}

int32_t MeasuresSim::fatigue(Measure m) const {
	const uint32_t days = state_[int(m)].days;
	return days <= grace_ ? kFatigueFull : int32_t(std::max<int64_t>(floor_, kFatigueFull - int64_t(per_day_) * (days - grace_)));
}

int64_t MeasuresSim::cost(int m, const Decree &decree) const {
	return daily_[m] * parts(decree);
}

int64_t MeasuresSim::daily_cost() const {
	int64_t sum = 0;
	for (int m = 0; m < kMeasures; ++m) {
		sum += state_[m].active ? cost(m, state_[m].now) : 0;
	}
	return sum;
}

void MeasuresSim::note(uint32_t t, DecreeEvent event, uint32_t index, int m) {
	log_.push_back({ t, event, index, Measure(m), money_ });
}

void MeasuresSim::apply_command(const Command &c) {
	if (pool_ == nullptr || !check_command(c).ok()) {
		return;
	}
	const uint32_t t = uint32_t(c.time);
	const int m = int(c.target);
	State &s = state_[m];
	if (c.kind == kCommandRepeal) {
		if (s.pending) {
			note(t, DecreeEvent::withdrawn, s.next.index, m);
			s.pending = false;
		}
		s.ending = s.ending || s.active;
		return;
	}
	Decree decree;
	decree.index = issued_++;
	decree.places = uint8_t(c.value);
	// Вступает на границе интервала, удалённая работа — в полночь.
	const uint64_t step = Measure(m) == Measure::remote ? kSecondsPerDay : interval_s_;
	decree.from = uint32_t(std::min<uint64_t>((uint64_t(t) + prepare_s_[m] + step - 1) / step * step, UINT32_MAX));
	const int64_t price = intro_[m] * parts(decree);
	if (price > money_) {
		note(t, DecreeEvent::rejected, decree.index, m);
		return;
	}
	if (s.pending) {
		note(t, DecreeEvent::withdrawn, s.next.index, m);
	}
	money_ -= price;
	s.next = decree;
	s.pending = true;
	note(t, DecreeEvent::issued, decree.index, m);
}

// Отмены, доход, списание за действующие и вступающие указы, усталость.
void MeasuresSim::midnight(uint32_t t) {
	bool was_active[kMeasures];
	for (int m = 0; m < kMeasures; ++m) {
		State &s = state_[m];
		was_active[m] = s.active;
		if (s.active && s.ending) {
			note(t, DecreeEvent::repealed, s.now.index, m);
			s.active = false;
		}
		s.ending = false;
	}
	money_ += income_;
	int64_t spent = 0;
	for (;;) {
		spent = 0;
		int newest = -1;  // изданный последним среди действующих и вступающих
		uint32_t index = 0;
		for (int m = 0; m < kMeasures; ++m) {
			const State &s = state_[m];
			const bool entering = s.pending && s.next.from == t;
			if (!entering && !s.active) {
				continue;
			}
			const Decree &decree = entering ? s.next : s.now;
			spent += cost(m, decree);
			if (newest < 0 || decree.index > index) {
				newest = m;
				index = decree.index;
			}
		}
		if (spent <= money_) {
			break;
		}
		note(t, DecreeEvent::no_money, index, newest);
		State &s = state_[newest];
		// Не вступивший на смену указ пропадает, прежний остаётся.
		(s.pending && s.next.from == t ? s.pending : s.active) = false;
	}
	money_ -= spent;
	budget_.push_back({ t, income_, spent, money_ });
	for (int m = 0; m < kMeasures; ++m) {
		uint32_t &days = state_[m].days;
		days = was_active[m] ? std::min(days + 1, tired_cap_) : days - (days > 0 ? 1 : 0);
	}
}

void MeasuresSim::begin(uint32_t t) {
	if (pool_ == nullptr) {
		return;
	}
	masks_changed_ = false;
	const bool is_midnight = t > 0 && t % kSecondsPerDay == 0;
	if (is_midnight) {
		midnight(t);
	}
	for (int m = 0; m < kMeasures; ++m) {
		State &s = state_[m];
		const bool enters = s.pending && s.next.from == t;
		if (!enters && !is_midnight) {  // состав меняется только в полночь и при вступлении
			continue;
		}
		if (enters) {
			s.now = s.next;
			s.active = true;
			s.pending = s.ending = false;
			note(t, DecreeEvent::in_force, s.now.index, m);
		}
		recompute(t, m);
		if (is_midnight && s.active) {
			estimate(t, m);
		}
	}
}

void MeasuresSim::recompute(uint32_t t, int m) {
	State &s = state_[m];
	const int32_t tired = s.active ? fatigue(Measure(m)) : 0;  // 0 — не соблюдает никто
	const uint8_t places = s.active ? s.now.places : 0;
	std::atomic<bool> changed{ false };
	if (tired != s.used_fatigue) {
		std::array<uint64_t, kBehaviorLevels * kSocioLevels> limit;
		for (size_t i = 0; i < limit.size(); ++i) {
			limit[i] = threshold_[size_t(m)][i] * uint64_t(tired) / uint64_t(kFatigueFull);
		}
		std::atomic<uint32_t> count{ 0 };
		pool_->run(s.who.size(), kWordChunk, [&](size_t a, size_t b, unsigned) {
			uint32_t n = 0;
			bool differs = false;
			for (size_t w = a; w < b; ++w) {
				uint64_t bits = 0;
				const size_t end = tired > 0 ? std::min(persons_, w * 64 + 64) : 0;
				for (size_t id = w * 64; id < end; ++id) {
					if (Measure(m) == Measure::remote && ((eligible_[w] >> (id & 63)) & 1) == 0) {
						continue;
					}
					const ProfileCodes codes = decode_profile(profile_[id]);
					if (draw(key_, uint32_t(id), kDrawComply + uint32_t(m)) < limit[size_t(codes.behavior) * kSocioLevels + codes.socio]) {
						bits |= uint64_t(1) << (id & 63);
					}
				}
				differs = differs || bits != s.who[w];
				s.who[w] = bits;
				n += bits_set(bits);
			}
			count.fetch_add(n, std::memory_order_relaxed);
			if (differs) {
				changed.store(true, std::memory_order_relaxed);
			}
		});
		s.count = count.load();
		s.used_fatigue = tired;
	}
	if (changed.load() || places != s.places) {
		s.places = places;
		masks_changed_ = masks_changed_ || Measure(m) == Measure::masks;
		changes_.push_back({ t, Measure(m), places, s.count });
	}
}

void MeasuresSim::estimate(uint32_t t, int m) {
	ComplianceEstimate e;
	e.time = t;
	e.measure = Measure(m);
	for (uint32_t k = 0; k < sample_; ++k) {
		const uint32_t id = RngDraws(estimate_key_, t / kSecondsPerDay, uint32_t(m), 0, k).below(persons_);
		if (Measure(m) != Measure::remote || can_work_remotely(id)) {
			++e.asked;
			e.yes += complies(Measure(m), id);
		}
	}
	estimates_.push_back(e);
}

uint64_t MeasuresSim::state_hash() const {
	if (log_.empty()) {
		return 0;
	}
	uint64_t h = 0xCBF29CE484222325ull;
	auto mix = [&h](uint64_t x) {
		h = (h ^ x) * 0x9E3779B97F4A7C15ull;
		h ^= h >> 32;
	};
	mix(uint64_t(money_));
	mix(issued_);
	mix(log_.size());
	for (const State &s : state_) {
		mix(uint64_t(s.active) | uint64_t(s.pending) << 1 | uint64_t(s.ending) << 2 | uint64_t(s.days) << 32);
		if (s.active) {
			mix(uint64_t(s.now.index) << 32 | s.now.from);
			mix(s.now.places);
		}
		if (s.pending) {
			mix(uint64_t(s.next.index) << 32 | s.next.from);
			mix(s.next.places);
		}
		for (uint64_t word : s.who) {
			mix(word);
		}
	}
	return h;
}

uint64_t MeasuresSim::memory_bytes() const {
	uint64_t b = eligible_.capacity() * sizeof(uint64_t) + log_.capacity() * sizeof(DecreeRecord) +
			budget_.capacity() * sizeof(BudgetDay) + estimates_.capacity() * sizeof(ComplianceEstimate) +
			changes_.capacity() * sizeof(ComplianceChange);
	for (const State &s : state_) {
		b += s.who.capacity() * sizeof(uint64_t);
	}
	return b;
}

} // namespace mesim
