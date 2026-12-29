#include "mesim/disease.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <tuple>

#include "mesim/event_queue.h"
#include "mesim/rng.h"
#include "minute_wheel.h"
#include "parallel.h"
#include "worker_pool.h"

namespace mesim {

namespace {

constexpr double kMaxDurationH = 24.0 * 366.0;
constexpr uint32_t kMaxTime = 0x80000000u;  // с запасом на самое долгое течение
constexpr size_t kChunk = 1024;

// Номера розыгрышей потока течения (как в эталоне #111): заражение одно, время в счётчик не входит.
enum CourseDraw : uint32_t {
	draw_latent,
	draw_presymptomatic,
	draw_symptomatic,
	draw_infectious,
	draw_severe,
	draw_to_severe,
	draw_death,
	draw_severe_time,
};

uint32_t draw(uint64_t key, uint32_t id, uint32_t n) {
	return philox4x32_10(PhiloxCounter{ { id, n, 0, 0 } }, PhiloxKey{ { uint32_t(key), uint32_t(key >> 32) } }).c[0];
}

bool in_range(double v, double low, double high) {
	return v >= low && v <= high;  // NaN — нет
}

Status bad(const char *what) {
	return Status::error(StatusCode::invalid_argument, std::string("Параметры болезни: ") + what);
}

} // namespace

// Линейно между квантилями 0, 10, …, 100 %.
uint32_t quantile_duration(const std::array<uint32_t, kDurationQuantiles> &q, uint32_t r) {
	const uint64_t x = uint64_t(r) * (kDurationQuantiles - 1);
	const size_t i = size_t(x >> 32);
	return q[i] + uint32_t(uint64_t(q[i + 1] - q[i]) * uint32_t(x) >> 32);
}

const char *stage_name(Stage stage) {
	static const char *const kNames[kStages] = { "S", "E", "Ip", "Ia", "Is", "V", "H", "R", "D" };
	return stage < Stage::count ? kNames[int(stage)] : "?";
}

bool stage_transition_allowed(Stage from, Stage to) {
	switch (from) {
		case Stage::S:
			return to == Stage::E;
		case Stage::E:
			return to == Stage::Ip;
		case Stage::Ip:
			return to == Stage::Ia || to == Stage::Is;
		case Stage::Ia:
			return to == Stage::R;
		case Stage::Is:
			return to == Stage::R || to == Stage::V;
		case Stage::V:
			return to == Stage::H || to == Stage::R || to == Stage::D;
		case Stage::H:
			return to == Stage::R || to == Stage::D;
		default:
			return false;
	}
}

Status make_disease_params(const DiseaseSettings &settings, uint32_t min_latent_s, DiseaseParams &out) {
	DiseaseParams p;
	for (int d = 0; d < kCourseDurations; ++d) {
		for (int i = 0; i < kDurationQuantiles; ++i) {
			const double hours = settings.durations_h[d][i];
			if (!in_range(hours, 0.0, kMaxDurationH)) {
				return bad("длительность вне диапазона 0–8784 ч");
			}
			p.duration_s[d][i] = uint32_t(std::floor(hours * 3600.0 + 0.5));
			if (p.duration_s[d][i] == 0 || (i > 0 && p.duration_s[d][i] < p.duration_s[d][i - 1])) {
				return bad("квантили длительности должны быть положительны и не убывать");
			}
		}
	}
	if (p.duration_s[int(CourseDuration::latent)][0] < min_latent_s) {
		return bad("латентный период короче периода проверки заражений");
	}
	for (int s = 0; s < kStages; ++s) {
		const double q = settings.infectiousness[s];
		const Stage stage = Stage(s);
		const bool source = stage == Stage::Ip || stage == Stage::Ia || stage == Stage::Is || stage == Stage::V;
		if (!in_range(q, 0.0, 4.0) || (!source && q != 0.0)) {
			return bad("заразность вне диапазона 0–4 или задана незаразной стадии");
		}
		p.infectiousness[s] = uint16_t(std::floor(q * kDiseaseUnit + 0.5));
	}
	if (settings.health.empty() || settings.health.size() > size_t(kHealthProfilesMax)) {
		return bad("нужно от 1 до 16 профилей здоровья");
	}
	for (const DiseaseSettings::Health &h : settings.health) {
		if (!in_range(h.susceptibility, 0.0, 4.0)) {
			return bad("восприимчивость вне диапазона 0–4");
		}
		if (!in_range(h.p_symptomatic, 0.0, 1.0) || !in_range(h.p_severe, 0.0, 1.0) || !in_range(h.p_death, 0.0, 1.0)) {
			return bad("вероятность вне диапазона 0–1");
		}
		DiseaseParams::Health &o = p.health[p.health_count++];
		o.susceptibility = uint32_t(std::floor(h.susceptibility * kDiseaseUnit + 0.5));
		o.symptomatic = probability_threshold(h.p_symptomatic);
		o.severe = probability_threshold(h.p_severe);
		o.death = probability_threshold(h.p_death);
	}
	out = p;
	return Status::success();
}

uint32_t infection_risk_limit(uint32_t r) {
	constexpr uint64_t kLn2 = 46516320;  // ln 2 в единицах 2⁻²⁶
	const uint64_t x = uint64_t(r) + 1;
	uint32_t e = 0;
	while (x >> (e + 1) != 0) {
		++e;
	}
	uint64_t m = e <= 30 ? x << (30 - e) : x >> (e - 30);  // мантисса в [2³⁰, 2³¹)
	uint64_t log2 = e;
	for (int i = 0; i < 30; ++i) {
		m = m * m >> 30;
		log2 <<= 1;
		if (m >= uint64_t(1) << 31) {
			m >>= 1;
			log2 |= 1;
		}
	}
	return std::max(uint32_t(1), uint32_t(((uint64_t(32) << 30) - log2) * kLn2 >> 30));
}

uint32_t infection_risk_limit(uint64_t transmission_key, uint32_t id) {
	return infection_risk_limit(draw(transmission_key, id, 0));
}

Stage next_stage(const DiseaseParams &params, uint64_t key, uint32_t id, uint32_t health, Stage stage) {
	const DiseaseParams::Health &h = params.health[health];
	switch (stage) {
		case Stage::E:
			return Stage::Ip;
		case Stage::Ip:
			return draw(key, id, draw_symptomatic) < h.symptomatic ? Stage::Is : Stage::Ia;
		case Stage::Ia:
			return Stage::R;
		case Stage::Is:
			return draw(key, id, draw_severe) < h.severe ? Stage::V : Stage::R;
		case Stage::V:
			return draw(key, id, draw_death) < h.death ? Stage::D : Stage::R;
		default:
			return stage;
	}
}

StageChange next_stage_change(const DiseaseParams &params, uint64_t key, uint32_t id, uint32_t health, Stage stage,
		uint32_t t) {
	const Stage to = next_stage(params, key, id, health, stage);
	auto after = [&](CourseDuration d, CourseDraw n) {
		return StageChange{ to, t + quantile_duration(params.duration_s[int(d)], draw(key, id, n)) };
	};
	switch (stage) {
		case Stage::E:
			return after(CourseDuration::latent, draw_latent);
		case Stage::Ip:
			return after(CourseDuration::presymptomatic, draw_presymptomatic);
		case Stage::Ia:
			return after(CourseDuration::asymptomatic, draw_infectious);
		case Stage::Is:
			return to == Stage::V ? after(CourseDuration::to_severe, draw_to_severe) :
									after(CourseDuration::symptomatic, draw_infectious);
		case Stage::V:
			return after(CourseDuration::severe, draw_severe_time);
		default:
			return {};
	}
}

uint64_t treated_death(uint64_t death, uint32_t factor, uint32_t waited, uint32_t total) {
	return death * (factor + uint64_t(65536 - factor) * waited / total) >> 16;
}

DiseaseSim::DiseaseSim() = default;
DiseaseSim::~DiseaseSim() = default;

Stage DiseaseSim::after(uint32_t id, Stage stage) const {
	if (stage == Stage::H) {
		return draw(course_key_, id, draw_death) < admitted_.find(id)->second.death ? Stage::D : Stage::R;
	}
	return next_stage(params_, course_key_, id, health(id), stage);
}

Stage DiseaseSim::stage_at(uint32_t id, uint32_t t) const {
	Stage stage = this->stage(id);
	if (stage == Stage::V && admitted_.count(id) != 0) {
		stage = Stage::H;  // поступление назначено на now_, переход исполнит advance_to
	}
	uint32_t next = next_[id];
	while (next <= t) {
		stage = after(id, stage);
		next = next_stage_change(params_, course_key_, id, health(id), stage, next).time;
	}
	return stage;
}

std::vector<StageRecord> DiseaseSim::course(uint32_t id, uint32_t t, bool without_latent) const {
	std::vector<StageRecord> out = { { t, id, Stage::S, Stage::E } };
	Stage stage = Stage::E;
	uint32_t next = without_latent ? t : next_stage_change(params_, course_key_, id, health(id), stage, t).time;
	const auto admission = admitted_.find(id);
	while (true) {
		if (stage == Stage::V && admission != admitted_.end() && admission->second.time < now_) {
			out.push_back({ admission->second.time, id, stage, Stage::H });
			stage = Stage::H;  // время исхода прежнее
		}
		if (next >= now_ && !(without_latent && stage == Stage::E)) {
			break;
		}
		const Stage to = after(id, stage);
		out.push_back({ next, id, stage, to });
		stage = to;
		next = next_stage_change(params_, course_key_, id, health(id), stage, next).time;
	}
	return out;
}

Status DiseaseSim::init(const DiseaseParams &params, uint64_t seed, const uint8_t *health, size_t persons,
		const DiseaseOptions &options) {
	if (persons >= kOtherEntityBase) {
		return Status::error(StatusCode::limit_exceeded, "Болезнь: слишком много жителей");
	}
	if (params.health_count == 0 || params.health_count > uint32_t(kHealthProfilesMax)) {
		return bad("не заданы профили здоровья");
	}
	Buffer<uint8_t> state;
	Buffer<uint32_t> next;
	if (!state.allocate(persons) || !next.allocate(persons)) {
		return Status::error(StatusCode::limit_exceeded, "Болезнь: не хватает памяти");
	}
	for (size_t id = 0; id < persons; ++id) {
		if (health[id] >= params.health_count) {
			return Status::error(StatusCode::invalid_argument, "Болезнь: неизвестный профиль здоровья жителя");
		}
		state[id] = uint8_t(health[id] << 4);
		next[id] = kNoEvent;
	}
	params_ = params;
	options_ = options;
	course_key_ = rng_stream_key(seed, RngStream::course);
	now_ = 0;
	state_ = std::move(state);
	next_ = std::move(next);
	counts_ = {};
	counts_[int(Stage::S)] = persons;
	transitions_ = 0;
	admitted_.clear();
	pending_.clear();
	own_pool_.reset(options.pool != nullptr ? nullptr : new WorkerPool(worker_threads(options.threads)));
	pool_ = options.pool != nullptr ? options.pool : own_pool_.get();
	lanes_ = std::vector<Lane>(pool_->size());
	wheel_ = std::make_unique<MinuteWheel>();
	wheel_->init(pool_->size());
	return Status::success();
}

void DiseaseSim::enter(Lane &lane, uint32_t id, Stage to, uint32_t t) {
	const Stage from = stage(id);
	--lane.delta[int(from)];
	++lane.delta[int(to)];
	++lane.transitions;
	const size_t day = t / kSecondsPerDay;
	if (day >= lane.days.size()) {
		lane.days.resize(day + 1);
	}
	++lane.days[day].entered[int(to)];
	++lane.days[day].left[int(from)];
	if (options_.log_all) {
		lane.log.push_back({ t, id, from, to });
	}
	if (options_.keep_changes) {
		lane.changes.push_back({ t, id, from, to });
	}
	state_[id] = uint8_t((state_[id] & 0xF0) | uint8_t(to));
}

Status DiseaseSim::infect(uint32_t id, uint32_t t, bool without_latent) {
	if (id >= persons() || t > now_ || t >= kMaxTime) {
		return Status::error(StatusCode::invalid_argument, "Заражение: неизвестный житель или время позже текущего");
	}
	if (stage(id) != Stage::S) {
		return Status::error(StatusCode::invalid_state, "Заражение: житель уже не восприимчив");
	}
	const Stage first = without_latent ? Stage::Ip : Stage::E;
	const StageChange change = next_stage_change(params_, course_key_, id, health(id), first, t);
	if (change.time < now_) {
		return Status::error(StatusCode::invalid_state, "Заражение: обнаружено позже следующего перехода");
	}
	enter(lanes_[0], id, Stage::E, t);
	if (without_latent) {
		enter(lanes_[0], id, Stage::Ip, t);
	}
	next_[id] = change.time;
	wheel_->push(0, change.time, id);
	collect();
	return Status::success();
}

Status DiseaseSim::admit(uint32_t id, uint32_t onset, uint32_t factor) {
	if (id >= persons() || onset >= now_ || factor > 65536) {
		return Status::error(StatusCode::invalid_argument, "Больница: неизвестный житель, время или доля риска");
	}
	if (stage(id) != Stage::V || next_[id] <= now_ || admitted_.count(id) != 0) {
		return Status::error(StatusCode::invalid_state, "Больница: житель не болен тяжело или уже поступил");
	}
	const uint64_t death = treated_death(params_.health[health(id)].death, factor, now_ - onset, next_[id] - onset);
	admitted_[id] = { now_, death };
	pending_.push_back(id);
	return Status::success();
}

// Все переходы жителя раньше end; следующий ставится в колесо.
void DiseaseSim::run_until(unsigned lane, uint32_t id, uint32_t end) {
	while (next_[id] < end) {
		const uint32_t t = next_[id];
		const Stage to = after(id, stage(id));
		enter(lanes_[lane], id, to, t);
		next_[id] = next_stage_change(params_, course_key_, id, health(id), to, t).time;
	}
	if (next_[id] != kNoEvent) {
		wheel_->push(lane, next_[id], id);
	}
}

Status DiseaseSim::advance_to(uint32_t t) {
	if (t < now_ || t >= kMaxTime) {
		return Status::error(StatusCode::invalid_argument, "Болезнь: время назад или за пределом");
	}
	for (Lane &lane : lanes_) {
		lane.changes.clear();
	}
	if (now_ < t) {
		for (uint32_t id : pending_) {
			enter(lanes_[0], id, Stage::H, now_);
		}
		pending_.clear();
	}
	while (now_ < t) {
		const uint32_t minute = now_ / kSecondsPerMinute;
		const uint32_t end = std::min(t, (minute + 1) * kSecondsPerMinute);
		if (minute / kMinutesPerDay != wheel_->day()) {
			wheel_->set_day(minute / kMinutesPerDay);
			for (unsigned lane = 0; lane < lanes_.size(); ++lane) {
				wheel_->refill(lane);
			}
		}
		wheel_->take(minute, due_);
		pool_->run(due_.size(), kChunk, [&](size_t a, size_t b, unsigned lane) {
			for (size_t i = a; i < b; ++i) {
				run_until(lane, due_[i], end);
			}
		});
		now_ = end;
	}
	collect();
	return Status::success();
}

void DiseaseSim::collect() {
	for (Lane &lane : lanes_) {
		for (int s = 0; s < kStages; ++s) {
			counts_[s] += uint64_t(lane.delta[s]);
		}
		transitions_ += lane.transitions;
		lane.delta = {};
		lane.transitions = 0;
	}
}

bool DiseaseSim::conserved() const {
	std::array<uint64_t, kStages> actual{};
	for (size_t id = 0; id < persons(); ++id) {
		++actual[state_[id] & 15];
	}
	return actual == counts_;
}

std::vector<StageRecord> DiseaseSim::log() const {
	std::vector<StageRecord> out;
	for (const Lane &lane : lanes_) {
		out.insert(out.end(), lane.log.begin(), lane.log.end());
	}
	std::sort(out.begin(), out.end(), [](const StageRecord &a, const StageRecord &b) {
		return std::tie(a.time, a.id, a.to) < std::tie(b.time, b.id, b.to);
	});
	return out;
}

std::vector<StageRecord> DiseaseSim::changes() const {
	std::vector<StageRecord> out;
	for (const Lane &lane : lanes_) {
		out.insert(out.end(), lane.changes.begin(), lane.changes.end());
	}
	return out;
}

std::vector<DiseaseDay> DiseaseSim::days() const {
	std::vector<DiseaseDay> out(now_ / kSecondsPerDay + 1);
	for (const Lane &lane : lanes_) {
		for (size_t d = 0; d < lane.days.size(); ++d) {
			for (int s = 0; s < kStages; ++s) {
				out[d].entered[s] += lane.days[d].entered[s];
				out[d].left[s] += lane.days[d].left[s];
			}
		}
	}
	return out;
}

uint64_t DiseaseSim::memory_bytes() const {
	return state_.bytes() + next_.bytes() + (wheel_ ? wheel_->memory_bytes() : 0) + due_.capacity() * sizeof(uint32_t) +
			admitted_.size() * (sizeof(Admission) + 4 * sizeof(void *)) + admitted_.bucket_count() * sizeof(void *);
}

uint64_t DiseaseSim::state_hash() const {
	uint64_t h = 0x64697365617365ull;
	auto mix = [&h](uint64_t v) {
		h = (h ^ v) * 0x9E3779B97F4A7C15ull;
		h ^= h >> 32;
	};
	for (size_t id = 0; id < persons(); ++id) {
		mix(uint64_t(state_[id]) << 32 | next_[id]);
	}
	mix(now_);
	return h;
}

} // namespace mesim
