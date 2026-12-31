#include "mesim/measures.h"

#include <algorithm>
#include <atomic>
#include <cmath>

#include "mesim/event_queue.h"
#include "mesim/rng.h"
#include "worker_pool.h"

namespace mesim {

namespace {

// Номера розыгрышей жителя в потоке measures.
constexpr uint32_t kDrawComply = 0;  // + Measure
constexpr uint32_t kDrawEligible = 2;
constexpr uint32_t kDrawPass = 3;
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

const char *measure_name(Measure measure) {
	switch (measure) {
		case Measure::masks: return "masks";
		case Measure::remote: return "remote";
		case Measure::cordon: return "cordon";
	}
	return "unknown";
}

const char *decree_event_name(DecreeEvent event) {
	switch (event) {
		case DecreeEvent::issued: return "issued";
		case DecreeEvent::rejected: return "rejected";
		case DecreeEvent::withdrawn: return "withdrawn";
		case DecreeEvent::in_force: return "in_force";
		case DecreeEvent::repealed: return "repealed";
		case DecreeEvent::refused: return "refused";
		case DecreeEvent::post_added: return "post_added";
		case DecreeEvent::post_removed: return "post_removed";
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
	bool money = sum(s.budget_start) && sum(s.budget_income) && s.loss_factor >= 0.0 && s.loss_factor <= kMaxLossFactor;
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
	full_income_ = income_ = milli(s.budget_income);
	loss_milli_ = uint64_t(milli(s.loss_factor));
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

Status check_cordon_settings(const CordonSettings &s) {
	auto sum = [](double x) { return x >= 0.0 && x <= kMaxMoneyDays; };
	if (!share(s.pass) || s.service_s == 0 || s.service_s > 3600 || !(s.patience_h >= 1.0 / 60.0 && s.patience_h <= 24.0) ||
			s.prepare_h > 720 || !(s.post_prepare_h >= 0.0 && s.post_prepare_h <= 720.0)) {
		return Status::error(StatusCode::invalid_argument, "Кордон: доля пропусков, время проверки, терпение или подготовка вне пределов");
	}
	if (!(s.area_min_km2 > 0.0 && s.area_min_km2 <= s.area_max_km2 && s.area_max_km2 <= 1000.0) || s.max_zones < 1 ||
			s.max_zones > kMaxCordonZones || s.max_posts < 1 || s.max_posts > kMaxCordonPosts) {
		return Status::error(StatusCode::invalid_argument, "Кордон: площадь, число зон или постов вне пределов");
	}
	if (!sum(s.zone.intro) || !sum(s.zone.daily) || !sum(s.post.intro) || !sum(s.post.daily) || !sum(s.new_post)) {
		return Status::error(StatusCode::invalid_argument, "Кордон: цена вне [0, 10⁶] суточных единиц");
	}
	return Status::success();
}

Status MeasuresSim::init_cordons(const CordonSettings &settings, const RouteNetwork &net, const uint8_t *worker) {
	const Status st = check_cordon_settings(settings);
	if (!st.ok()) {
		return st;
	}
	if (pool_ == nullptr) {
		return Status::error(StatusCode::invalid_state, "Кордон: меры не заданы");
	}
	cordon_ = settings;
	net_ = &net;
	const uint64_t limit = probability_threshold(settings.pass);
	pass_.assign((persons_ + 63) / 64, 0);
	pool_->run(pass_.size(), kWordChunk, [&](size_t a, size_t b, unsigned) {
		for (size_t w = a; w < b; ++w) {
			for (size_t id = w * 64; id < std::min(persons_, w * 64 + 64); ++id) {
				if (worker[id] != 0 && draw(key_, uint32_t(id), kDrawPass) < limit) {
					pass_[w] |= uint64_t(1) << (id & 63);
				}
			}
		}
	});
	return Status::success();
}

Status MeasuresSim::propose_cordon(const Polygon &points, const std::vector<std::pair<uint32_t, uint32_t>> &streets, uint32_t &index) {
	if (net_ == nullptr) {
		return Status::error(StatusCode::invalid_state, "Кордон: в сценарии нет кордонов");
	}
	CordonDecree plan;
	plan.polygon = convex_hull(points);
	const double km2 = plan.polygon.size() < 3 ? 0.0 : polygon_area(plan.polygon) / 1.0e6;
	if (plan.polygon.size() > kMaxCordonVertices || km2 < cordon_.area_min_km2 || km2 > cordon_.area_max_km2) {
		return Status::error(StatusCode::invalid_argument, "Кордон: слишком много вершин или площадь вне пределов");
	}
	if (streets.empty() || streets.size() > cordon_.max_posts) {
		return Status::error(StatusCode::invalid_argument, "Кордон: нужен хотя бы один пост, но не больше предела");
	}
	for (const auto &[a, b] : streets) {
		CordonPostDecree post;
		if (!cordon_site(*net_, plan.polygon, a, b, post.site)) {
			return Status::error(StatusCode::invalid_argument, "Кордон: пост стоит на двусторонней улице через границу зоны");
		}
		for (const CordonPostDecree &other : plan.posts) {
			if (other.site.inner == post.site.inner && other.site.outer == post.site.outer) {
				return Status::error(StatusCode::invalid_argument, "Кордон: два поста на одной улице");
			}
		}
		plan.posts.push_back(post);
	}
	index = uint32_t(proposals_.size());
	proposals_.push_back(std::move(plan));
	return Status::success();
}

Status MeasuresSim::check_command(const Command &c) const {
	if (is_command(c.kind) && c.kind >= kCommandCordon) {
		if (net_ == nullptr) {
			return Status::error(StatusCode::invalid_state, "Указ: в сценарии нет кордонов");
		}
		if (c.value < 0 || (c.kind == kCommandCordon && (c.target != 0 || uint64_t(c.value) >= proposals_.size()))) {
			return Status::error(StatusCode::invalid_argument, "Указ: неизвестный кордон");
		}
		return Status::success();
	}
	if (c.kind == kCommandRepeal) {
		return c.target < uint32_t(kMeasures) && c.value >= 0 && c.value <= int64_t(UINT32_MAX)
				? Status::success()
				: Status::error(StatusCode::invalid_argument, "Указ: неизвестная мера или номер указа");
	}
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

int64_t MeasuresSim::cost(const CordonDecree &decree, uint32_t t) const {
	int64_t posts = 0;
	for (size_t p = 0; p < decree.posts.size(); ++p) {
		posts += decree.working(p, t);
	}
	return cordon_daily(uint32_t(posts));
}

// Маски вступают на границе интервала, удалённая работа и кордон — в полночь.
uint32_t MeasuresSim::starts(Measure m, uint32_t t) const {
	const uint64_t step = m == Measure::masks ? interval_s_ : kSecondsPerDay;
	const uint64_t prepare = m == Measure::cordon ? cordon_.prepare_h * 3600u : prepare_s_[int(m)];
	return uint32_t(std::min<uint64_t>((uint64_t(t) + prepare + step - 1) / step * step, UINT32_MAX));
}

uint32_t MeasuresSim::post_starts(uint32_t t) const {
	const uint64_t ready = uint64_t(t) + uint64_t(std::ceil(cordon_.post_prepare_h * 3600.0));
	return uint32_t(std::min<uint64_t>((ready + interval_s_ - 1) / interval_s_ * interval_s_, UINT32_MAX - 1));
}

int64_t MeasuresSim::intro_cost(Measure m, const Decree &decree) const {
	return intro_[int(m)] * parts(decree);
}

int64_t MeasuresSim::cordon_intro(uint32_t posts) const {
	return milli(cordon_.zone.intro) + milli(cordon_.post.intro) * int64_t(posts);
}

int64_t MeasuresSim::cordon_daily(uint32_t posts) const {
	return milli(cordon_.zone.daily) + milli(cordon_.post.daily) * int64_t(posts);
}

int64_t MeasuresSim::new_post_cost() const {
	return milli(cordon_.new_post);
}

int64_t MeasuresSim::daily_cost(uint32_t t) const {
	int64_t sum = 0;
	for (int m = 0; m < kMeasures; ++m) {
		sum += state_[m].active ? cost(m, state_[m].now) : 0;
	}
	for (const CordonDecree &c : cordons_) {
		sum += c.state == CordonDecree::State::active ? cost(c, t) : 0;
	}
	return sum;
}

void MeasuresSim::pay(uint32_t index, int64_t price) {
	if (index >= spent_.size()) {
		spent_.resize(size_t(index) + 1, 0);
	}
	spent_[index] += price;
	money_ -= price;
}

void MeasuresSim::note(uint32_t t, DecreeEvent event, uint32_t index, int m) {
	log_.push_back({ t, event, index, Measure(m), money_ });
}

CordonDecree *MeasuresSim::cordon(uint32_t index) {
	for (CordonDecree &c : cordons_) {
		if (c.index == index && c.state != CordonDecree::State::over) {
			return &c;
		}
	}
	return nullptr;
}

void MeasuresSim::apply_cordon(const Command &c) {
	const uint32_t t = uint32_t(c.time);
	const int m = int(Measure::cordon);
	using State = CordonDecree::State;
	if (c.kind == kCommandCordon) {
		CordonDecree made = proposals_[size_t(c.value)];
		made.index = issued_++;
		uint32_t others = 0;
		bool overlap = false;
		for (const CordonDecree &x : cordons_) {
			if (x.state != State::over && !x.ending) {
				++others;
				overlap = overlap || polygons_overlap(x.polygon, made.polygon);
			}
		}
		if (others >= cordon_.max_zones || overlap) {
			note(t, DecreeEvent::refused, made.index, m);
			return;
		}
		const int64_t price = cordon_intro(uint32_t(made.posts.size()));
		if (price > money_) {
			note(t, DecreeEvent::rejected, made.index, m);
			return;
		}
		made.from = starts(Measure::cordon, t);
		for (CordonPostDecree &p : made.posts) {
			p.from = made.from;
		}
		pay(made.index, price);
		cordons_.push_back(std::move(made));
		note(t, DecreeEvent::issued, cordons_.back().index, m);
		return;
	}
	CordonDecree *decree = cordon(c.target);
	if (decree == nullptr) {
		note(t, DecreeEvent::refused, c.target, m);
		return;
	}
	if (c.kind == kCommandCordonRepeal) {
		if (decree->state == State::active) {
			decree->ending = true;
		} else {
			decree->state = State::over;
			note(t, DecreeEvent::withdrawn, c.target, m);
		}
		return;
	}
	if (c.kind == kCommandCordonPost) {
		CordonPostDecree post;
		uint32_t standing = 0;
		bool wrong = !cordon_site(*net_, decree->polygon, uint32_t(uint64_t(c.value) >> 32), uint32_t(c.value), post.site);
		for (const CordonPostDecree &p : decree->posts) {
			if (p.to == UINT32_MAX) {
				++standing;
				wrong = wrong || (p.site.inner == post.site.inner && p.site.outer == post.site.outer);
			}
		}
		if (wrong || standing >= cordon_.max_posts) {
			note(t, DecreeEvent::refused, c.target, m);
			return;
		}
		const int64_t price = new_post_cost();
		if (price > money_) {
			note(t, DecreeEvent::rejected, c.target, m);
			return;
		}
		post.from = std::max(decree->from, post_starts(t));
		decree->posts.push_back(post);
		pay(decree->index, price);
		note(t, DecreeEvent::post_added, c.target, m);
		return;
	}
	// Последний работающий пост остаётся.
	const size_t p = size_t(c.value);
	uint32_t others = 0;
	for (size_t i = 0; i < decree->posts.size(); ++i) {
		others += i != p && decree->working(i, t);
	}
	if (p >= decree->posts.size() || decree->posts[p].to != UINT32_MAX || (others == 0 && decree->working(p, t))) {
		note(t, DecreeEvent::refused, c.target, m);
		return;
	}
	cordons_changed_ = cordons_changed_ || (decree->state == State::active && decree->posts[p].from <= t);
	decree->posts[p].to = t;
	note(t, DecreeEvent::post_removed, c.target, m);
}

// Пост получает номер, как только издан: пути через него считаются до ввода зоны.
void MeasuresSim::number_posts(Cordons &cordons) {
	for (CordonDecree &c : cordons_) {
		for (CordonPostDecree &p : c.posts) {
			if (p.number == kRouteNone && p.to == UINT32_MAX && c.state != CordonDecree::State::over) {
				CordonPost post;
				post.decree = c.index;
				post.site = p.site;
				p.number = cordons.add_post(post);
			}
		}
	}
}

uint32_t MeasuresSim::next_cordons(uint32_t t, std::vector<CordonZone> &zones, std::vector<uint32_t> &open) const {
	using State = CordonDecree::State;
	const uint32_t midnight = (t / kSecondsPerDay + 1) * kSecondsPerDay;
	uint32_t next = UINT32_MAX;
	for (const CordonDecree &c : cordons_) {
		if (c.state == State::over) {
			continue;
		}
		if (c.state == State::preparing) {
			next = std::min(next, std::max(c.from, t + 1));
			continue;
		}
		if (c.ending) {
			next = std::min(next, midnight);
		}
		for (const CordonPostDecree &p : c.posts) {
			if (p.from > t && p.to == UINT32_MAX) {
				next = std::min(next, p.from);
			}
		}
	}
	zones.clear();
	open.clear();
	if (next == UINT32_MAX) {
		return next;
	}
	for (const CordonDecree &c : cordons_) {
		const bool acts = (c.state == State::active && !(c.ending && midnight <= next)) || (c.state == State::preparing && c.from <= next);
		if (!acts) {
			continue;
		}
		zones.push_back({ c.index, c.polygon });
		for (size_t i = 0; i < c.posts.size(); ++i) {
			if (c.posts[i].number != kRouteNone && c.working(i, next)) {
				open.push_back(c.posts[i].number);
			}
		}
	}
	std::sort(open.begin(), open.end());
	return next;
}

std::vector<CordonZone> MeasuresSim::sync_cordons(Cordons &cordons, uint32_t t) {
	cordons_changed_ = false;
	number_posts(cordons);
	std::vector<CordonZone> zones;
	for (CordonDecree &c : cordons_) {
		const bool active = c.state == CordonDecree::State::active;
		if (active) {
			zones.push_back({ c.index, c.polygon });
		}
		for (size_t i = 0; i < c.posts.size(); ++i) {
			CordonPostDecree &p = c.posts[i];
			if (p.number != kRouteNone) {
				CordonPost &post = cordons.posts()[p.number];
				post.standing = active;
				post.accepting = active && c.working(i, t);
			}
		}
	}
	return zones;
}

void MeasuresSim::apply_command(const Command &c) {
	if (pool_ == nullptr || !check_command(c).ok()) {
		return;
	}
	if (c.kind >= kCommandCordon) {
		apply_cordon(c);
		return;
	}
	const uint32_t t = uint32_t(c.time);
	const int m = int(c.target);
	State &s = state_[m];
	if (c.kind == kCommandRepeal) {
		const auto named = [&](const Decree &decree) { return c.value == 0 || c.value == int64_t(decree.index) + 1; };
		if (s.pending && named(s.next)) {
			note(t, DecreeEvent::withdrawn, s.next.index, m);
			s.pending = false;
		}
		s.ending = s.ending || (s.active && named(s.now));
		return;
	}
	Decree decree;
	decree.index = issued_++;
	decree.places = uint8_t(c.value);
	decree.from = starts(Measure(m), t);
	const int64_t price = intro_cost(Measure(m), decree);
	if (price > money_) {
		note(t, DecreeEvent::rejected, decree.index, m);
		return;
	}
	if (s.pending) {
		note(t, DecreeEvent::withdrawn, s.next.index, m);
	}
	pay(decree.index, price);
	s.next = decree;
	s.pending = true;
	note(t, DecreeEvent::issued, decree.index, m);
}

// Доход × (1 − коэффициент × доля потерянных часов), не меньше нуля; доля — в миллионных.
void MeasuresSim::set_work(uint64_t lost_s, uint64_t planned_s) {
	const uint64_t share = planned_s > 0 ? std::min(lost_s, planned_s) * 1000000u / planned_s : 0;
	const uint64_t cut = std::min<uint64_t>(share * loss_milli_, 1000000000u);  // часть дохода, 10⁻⁹
	income_ = full_income_ - int64_t(uint64_t(full_income_) * cut / 1000000000u);
}

uint32_t MeasuresSim::broke_at() const {
	int64_t left = money_;
	const uint32_t next = budget_.empty() ? 1 : budget_.back().time / kSecondsPerDay + 1;
	for (uint32_t day = next; day < next + kForecastDays; ++day) {
		const uint32_t at = day * kSecondsPerDay;
		left += income_;
		for (int m = 0; m < kMeasures; ++m) {
			const State &s = state_[m];
			if (s.pending && s.next.from <= at) {
				left -= cost(m, s.next);
			} else if (s.active && !s.ending) {
				left -= cost(m, s.now);
			}
		}
		for (const CordonDecree &c : cordons_) {
			if (c.state != CordonDecree::State::over && !c.ending && c.from <= at) {
				left -= cost(c, at);
			}
		}
		if (left < 0) {
			return at;
		}
	}
	return kNeverBroke;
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
	using Phase = CordonDecree::State;
	for (CordonDecree &c : cordons_) {
		if (c.state == Phase::active && c.ending) {
			note(t, DecreeEvent::repealed, c.index, int(Measure::cordon));
			c.state = Phase::over;
			cordons_changed_ = true;
		}
	}
	money_ += income_;
	const int64_t before = money_;
	for (int m = 0; m < kMeasures; ++m) {
		const State &s = state_[m];
		if (s.active || (s.pending && s.next.from == t)) {
			const Decree &decree = s.pending && s.next.from == t ? s.next : s.now;
			pay(decree.index, cost(m, decree));
		}
	}
	for (const CordonDecree &c : cordons_) {
		if (c.state == Phase::active || (c.state == Phase::preparing && c.from == t)) {
			pay(c.index, cost(c, t));
		}
	}
	budget_.push_back({ t, income_, before - money_, money_ });
	if (money_ < 0 && !bankrupt()) {
		bankrupt_at_ = t;
	}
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
	for (CordonDecree &c : cordons_) {
		if (c.state == CordonDecree::State::preparing && c.from == t) {
			c.state = CordonDecree::State::active;
			note(t, DecreeEvent::in_force, c.index, int(Measure::cordon));
			cordons_changed_ = true;
		} else if (c.state == CordonDecree::State::active) {
			for (const CordonPostDecree &p : c.posts) {
				cordons_changed_ = cordons_changed_ || (p.from == t && p.to > t);
			}
		}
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
	for (const CordonDecree &c : cordons_) {
		mix(uint64_t(c.index) << 32 | uint64_t(c.state) << 1 | uint64_t(c.ending));
		for (const CordonPostDecree &p : c.posts) {
			mix(uint64_t(p.site.inner) << 32 | p.site.outer);
			mix(uint64_t(p.from) << 32 | p.to);
		}
	}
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
	uint64_t b = (eligible_.capacity() + pass_.capacity()) * sizeof(uint64_t) + log_.capacity() * sizeof(DecreeRecord) +
			budget_.capacity() * sizeof(BudgetDay) + spent_.capacity() * sizeof(int64_t) + estimates_.capacity() * sizeof(ComplianceEstimate) +
			changes_.capacity() * sizeof(ComplianceChange);
	for (const State &s : state_) {
		b += s.who.capacity() * sizeof(uint64_t);
	}
	return b;
}

} // namespace mesim
