#include "mesim/medicine.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <string>
#include <tuple>

#include "mesim/city_data.h"
#include "mesim/event_queue.h"
#include "mesim/rng.h"
#include "parallel.h"
#include "worker_pool.h"

namespace mesim {

namespace {

// Номера розыгрышей: у жителя одно обращение за партию.
enum Draw : uint32_t { kSeek, kSeekDelay, kTest };  // за kTest — задержка результата, 4 и 5 — у больницы

constexpr double kMaxDelayH = 8784.0;
constexpr uint8_t kClinicFacility = 1;  // код clinic колонки kind таблицы facilities

Status bad(const char *what) {
	return Status::error(StatusCode::invalid_argument, std::string("Медицина: ") + what);
}

uint32_t boundary_after(uint32_t t) {
	return (t / kSecondsPerMinute + 1) * kSecondsPerMinute;
}

uint32_t seconds(double hours) {
	return uint32_t(std::floor(hours * 3600.0 + 0.5));
}

bool probability(double p) {
	return p >= 0.0 && p <= 1.0;  // NaN — нет
}

std::array<uint64_t, size_t(kBehaviorLevels) * kSocioLevels> thresholds(const StayHomeSettings &s) {
	std::array<uint64_t, size_t(kBehaviorLevels) * kSocioLevels> out{};
	for (size_t b = 0; b < size_t(kBehaviorLevels); ++b) {
		for (size_t r = 0; r < size_t(kSocioLevels); ++r) {
			out[b * kSocioLevels + r] = uint64_t(std::floor(s.behavior[b] * s.resources[r] * 4294967296.0));
		}
	}
	return out;
}

} // namespace

const char *care_state_name(CareState state) {
	static const char *const kNames[kCareStates] = { "waiting", "booked", "travelling", "tested", "done", "closed" };
	return state < CareState::count ? kNames[int(state)] : "?";
}

const char *care_event_name(CareEventKind kind) {
	static const char *const kNames[size_t(CareEventKind::count)] = { "miss", "visit", "negative", "positive", "cancel", "book",
		"no_path" };
	return kind < CareEventKind::count ? kNames[size_t(kind)] : "?";
}

Status check_medicine_settings(const MedicineSettings &s, const StayHomeSettings &stay_home) {
	for (const auto *q : { &s.seek_delay_h, &s.result_delay_h }) {
		for (size_t i = 0; i < q->size(); ++i) {
			if (!((*q)[i] >= 0.0 && (*q)[i] <= kMaxDelayH) || (i > 0 && (*q)[i] < (*q)[i - 1])) {
				return bad("квантили задержек — от 0 до 8784 ч и не убывают");
			}
		}
	}
	for (const StayHomeSettings *p : { &s.seek_care, &s.isolation }) {
		if (!std::all_of(p->behavior.begin(), p->behavior.end(), probability) ||
				!std::all_of(p->resources.begin(), p->resources.end(), probability)) {
			return bad("вероятность вне [0, 1]");
		}
	}
	for (size_t i = 0; i < s.isolation.behavior.size(); ++i) {
		if (s.isolation.behavior[i] < stay_home.behavior[i]) {
			return bad("множители isolation не меньше множителей stay_home");
		}
	}
	for (size_t i = 0; i < s.isolation.resources.size(); ++i) {
		if (s.isolation.resources[i] < stay_home.resources[i]) {
			return bad("множители isolation не меньше множителей stay_home");
		}
	}
	if (!probability(s.test_sensitivity)) {
		return bad("вероятность вне [0, 1]");
	}
	if (!(s.clinic_visits_per_1000 >= 0.0 && s.clinic_visits_per_1000 <= 1000.0)) {
		return bad("приёмов на 1000 прикреплённых — от 0 до 1000");
	}
	if (s.clinic_open_h >= s.clinic_close_h || s.clinic_close_h > 24) {
		return bad("часы приёма — [открытие, закрытие] внутри суток");
	}
	if (s.visit_min < 1 || s.visit_min > 480 || s.arrive_early_min < 1 || s.arrive_early_min > 480 || s.booking_lead_h > 168) {
		return bad("время приёма и запас на дорогу — 1–480 минут, запись вперёд — до 168 ч");
	}
	if (s.isolation_days > 366) {
		return bad("изоляция — до 366 суток");
	}
	if (s.has_reports && !(s.report_delay_h >= 0.0 && s.report_delay_h <= 720.0)) {
		return bad("задержка отчёта — от 0 до 720 ч");
	}
	return s.has_hospitals ? check_hospital_settings(s.hospital) : Status::success();
}

Status clinics_from_city(const CityData &city, const RouteNetwork &net, std::vector<uint32_t> &buildings) {
	buildings.clear();
	const Table &facilities = city.table(TableId::facilities);
	const auto kind = facilities.column<uint8_t>("kind");
	const auto x = facilities.column<int32_t>("x_cm");
	const auto y = facilities.column<int32_t>("y_cm");
	const auto offset = facilities.column<uint32_t>("building_offset");
	const auto pool = facilities.column<uint32_t>("buildings");
	if (kind.size != facilities.rows() || x.size != kind.size || y.size != kind.size || offset.size != kind.size + 1) {
		return Status::error(StatusCode::format_error, "Медицина: нет колонок учреждений");
	}
	PointGrid grid;
	grid.build(std::vector<RoutePoint>(net.endpoint_pos.begin(), net.endpoint_pos.begin() + std::ptrdiff_t(net.buildings)), {}, 500.0);
	for (size_t f = 0; f < kind.size; ++f) {
		if (kind[f] != kClinicFacility) {
			continue;
		}
		double d = 0.0;
		const uint32_t b = offset[f] < offset[f + 1] ? pool[offset[f]]
													 : grid.nearest({ double(x[f]) / 100.0, double(y[f]) / 100.0 }, nullptr, d);
		if (b < net.buildings) {
			buildings.push_back(b);
		}
	}
	return Status::success();
}

bool MedicineSim::Event::operator>(const Event &o) const {
	return std::tie(boundary, step, time, id) > std::tie(o.boundary, o.step, o.time, o.id);
}

// ---------- Подготовка ----------

Status MedicineSim::init(MobilitySim &mobility, DiseaseSim &disease, const IllnessTrips &trips, PresenceObserver &inner,
		const MedicineSettings &settings, const StayHomeSettings &stay_home, uint64_t seed, const uint16_t *profile,
		const uint32_t *home, const uint8_t *car, const std::vector<uint32_t> &clinics, const std::vector<HospitalSite> &hospitals,
		const MedicineOptions &options) {
	mobility_ = nullptr;
	const Status st = check_medicine_settings(settings, stay_home);
	if (!st.ok()) {
		return st;
	}
	const RouteNetwork &net = mobility.planner().network();
	const size_t n = mobility.persons();
	if (clinics.empty()) {
		return bad("в пакете нет поликлиник");
	}
	if (n != disease.persons() || mobility.now() % kSecondsPerMinute != 0 || options.start_weekday > 6) {
		return bad("движение и болезнь не подготовлены");
	}
	disease_ = &disease;
	trips_ = &trips;
	inner_ = &inner;
	home_ = home;
	car_ = car;
	options_ = options;
	key_ = rng_stream_key(seed, RngStream::medicine);
	seek_ = thresholds(settings.seek_care);
	test_.key = key_;
	test_.behavior_key = rng_stream_key(seed, RngStream::behavior);
	test_.sensitivity = uint64_t(std::floor(settings.test_sensitivity * 4294967296.0));
	test_.isolate = thresholds(settings.isolation);
	test_.isolation_s = settings.isolation_days * kSecondsPerDay;
	test_.profile = profile;
	for (size_t i = 0; i < seek_delay_.size(); ++i) {
		seek_delay_[i] = seconds(settings.seek_delay_h[i]);
		test_.delay[i] = seconds(settings.result_delay_h[i]);
	}
	open_s_ = settings.clinic_open_h * 3600;
	close_s_ = settings.clinic_close_h * 3600;
	visit_s_ = settings.visit_min * kSecondsPerMinute;
	early_s_ = settings.arrive_early_min * kSecondsPerMinute;
	lead_s_ = settings.booking_lead_h * 3600;

	std::vector<RoutePoint> points;
	clinic_.clear();
	for (uint32_t b : clinics) {
		if (b >= net.buildings) {
			return bad("поликлиника вне зданий сети");
		}
		Clinic c;
		c.building = b;
		clinic_.push_back(c);
		points.push_back(net.endpoint_pos[b]);
	}
	std::vector<uint32_t> people(net.buildings, 0);
	for (size_t id = 0; id < n; ++id) {
		if (home[id] >= net.buildings || profile[id] >= kProfileCount) {
			return bad("дом вне зданий сети или неизвестный профиль жителя");
		}
		++people[home[id]];
	}
	PointGrid grid;
	grid.build(points, {}, 1000.0);
	clinic_of_.assign(net.buildings, kRouteNone);
	mobility.workers().run(net.buildings, 4096, [&](size_t a, size_t b, unsigned) {
		for (size_t i = a; i < b; ++i) {
			double d = 0.0;
			clinic_of_[i] = people[i] > 0 ? grid.nearest(net.endpoint_pos[i], nullptr, d) : kRouteNone;
		}
	});
	std::vector<uint64_t> attached(clinic_.size(), 0);
	for (size_t b = 0; b < people.size(); ++b) {
		if (people[b] > 0) {
			attached[clinic_of_[b]] += people[b];
		}
	}
	for (size_t c = 0; c < clinic_.size(); ++c) {
		clinic_[c].capacity = std::max(1u, uint32_t(std::floor(double(attached[c]) * settings.clinic_visits_per_1000 / 1000.0)));
	}
	records_.clear();
	index_.assign(1024, 0);
	counts_.fill(0);
	events_.clear();
	changed_.clear();
	plans_.clear();
	cordon_seen_ = kNoEvent;
	log_.clear();
	stats_ = MedicineStats();
	hospital_.clear();
	reports_ = CaseReports();
	found_.clear();
	if (settings.has_reports) {
		reports_.init(uint32_t(std::floor(settings.report_delay_h * 3600.0 + 0.5)));
	}
	if (settings.has_hospitals) {
		const Status ready = hospital_.init(mobility, disease, settings.hospital, hospitals, test_, home, options.log_all, options.watch);
		if (!ready.ok()) {
			return ready;
		}
	}
	mobility_ = &mobility;
	return Status::success();
}

// ---------- Записи ----------

size_t MedicineSim::slot_of(uint32_t id) const {
	const size_t mask = index_.size() - 1;
	size_t i = (id * 0x9E3779B1u) & mask;
	while (index_[i] != 0 && records_[index_[i] - 1].id != id) {
		i = (i + 1) & mask;
	}
	return i;
}

const CareRecord *MedicineSim::record(uint32_t id) const {
	if (index_.empty()) {
		return nullptr;
	}
	const uint32_t k = index_[slot_of(id)];
	return k != 0 ? &records_[k - 1] : nullptr;
}

uint32_t MedicineSim::add_record(uint32_t id) {
	if ((records_.size() + 1) * 2 > index_.size()) {
		index_.assign(index_.size() * 2, 0);
		for (size_t k = 0; k < records_.size(); ++k) {
			index_[slot_of(records_[k].id)] = uint32_t(k) + 1;
		}
	}
	const size_t slot = slot_of(id);
	CareRecord r;
	r.id = id;
	r.clinic = clinic_of_[home_[id]];
	records_.push_back(r);
	index_[slot] = uint32_t(records_.size());
	++counts_[size_t(r.state)];
	++stats_.seekers;
	return uint32_t(records_.size()) - 1;
}

void MedicineSim::push(uint32_t boundary, Step step, uint32_t time, uint32_t index) {
	events_.push_back({ boundary, step, time, index, records_[index].id });
	std::push_heap(events_.begin(), events_.end(), std::greater<Event>());
}

void MedicineSim::set_state(CareRecord &r, CareState state) {
	--counts_[size_t(r.state)];
	r.state = state;
	++counts_[size_t(state)];
}

void MedicineSim::note(uint32_t time, const CareRecord &r, CareEventKind kind, uint32_t slot) {
	++stats_.events[size_t(kind)];
	if (options_.log_all || r.id == options_.watch) {
		log_.push_back({ time, r.id, kind, r.clinic, slot });
	}
}

uint32_t MedicineSim::draw(uint32_t id, uint32_t n) const {
	return philox4x32_10({ { id, n, 0, 0 } }, { { uint32_t(key_), uint32_t(key_ >> 32) } }).c[0];
}

// ---------- Расчёт на границе минуты ----------

// Приёмы рабочего дня идут равномерно по часам работы, с точностью до минуты. Время раньше earliest
// никому не достанется: пропущенное место пропадает.
uint32_t MedicineSim::next_visit(Clinic &c, uint32_t earliest) const {
	if (c.day < earliest / kSecondsPerDay) {
		c.day = earliest / kSecondsPerDay;
		c.next = 0;
	}
	while (true) {
		if (c.next >= c.capacity || (options_.start_weekday + c.day) % 7 >= 5) {
			++c.day;
			c.next = 0;
			continue;
		}
		const uint32_t s = open_s_ + uint32_t(uint64_t(close_s_ - open_s_) * c.next / c.capacity);
		const uint32_t t = c.day * kSecondsPerDay + s / kSecondsPerMinute * kSecondsPerMinute;
		++c.next;
		if (t >= earliest) {
			return t;
		}
	}
}

// Новые больные решают, обращаться ли; выздоровевшие и ставшие тяжёлыми отменяют запись.
void MedicineSim::take_changes(uint32_t now) {
	// Порядок записей — не от разбиения переходов по потокам.
	std::sort(changed_.begin(), changed_.end(), [](const StageRecord &a, const StageRecord &b) {
		return std::tie(a.time, a.id) < std::tie(b.time, b.id);
	});
	for (const StageRecord &s : changed_) {
		if (s.to == Stage::Is) {
			if (draw(s.id, kSeek) < seek_[test_.profile_class(s.id)]) {
				const uint32_t t = s.time + quantile_duration(seek_delay_, draw(s.id, kSeekDelay));
				push(std::max(now, boundary_after(t)), Step::book, t, add_record(s.id));
			}
		}
	}
	for (const StageRecord &s : changed_) {
		if (s.to == Stage::D) {
			mobility_->death(s.id, s.time);
		}
		if (s.from == Stage::Is) {
			if (const CareRecord *r = record(s.id)) {
				push(now, Step::change, s.time, uint32_t(r - records_.data()));
			}
		}
	}
}

void MedicineSim::check_visit(uint32_t now, uint32_t index) {
	CareRecord &r = records_[index];
	if ((r.state != CareState::booked && r.state != CareState::travelling) || r.slot != now) {
		return;
	}
	if (r.state != CareState::travelling || !mobility_->at_errand(r.id)) {
		note(now, r, CareEventKind::miss);
		++r.missed;
		if (disease_->stage(r.id) != Stage::Is) {  // выздоровел или стал тяжёлым в дороге — новой записи не будет
			set_state(r, CareState::closed);
			return;
		}
		set_state(r, CareState::waiting);
		push(boundary_after(now), Step::book, now, index);
		return;
	}
	const Stage stage = disease_->stage(r.id);
	note(now, r, CareEventKind::visit);
	set_state(r, CareState::tested);
	const DiseaseTest::Result result = test_.take(r.id, now, stage == Stage::Is || stage == Stage::V, kTest);
	r.result = result.time;
	r.positive = result.positive;
	r.isolated_until = result.isolated_until;
	stats_.isolated += r.isolated_until != 0;
	push(boundary_after(r.result), Step::result, r.result, index);
}

Status MedicineSim::book(uint32_t now, const std::vector<Event> &batch) {
	const RouteNetwork &net = mobility_->planner().network();
	std::vector<uint32_t> booked;
	std::vector<TripRequest> requests;
	for (const Event &e : batch) {
		CareRecord &r = records_[e.index];
		if (r.state != CareState::waiting) {
			continue;
		}
		uint32_t earliest = now + lead_s_;
		if (mobility_->where(r.id) != Whereabouts::home) {
			earliest = std::max(earliest, (now / kSecondsPerDay + 1) * kSecondsPerDay);  // сегодня может не успеть вернуться
		}
		Clinic &c = clinic_[r.clinic];
		r.booked = e.time;
		r.slot = next_visit(c, earliest);
		booked.push_back(e.index);
		requests.push_back({ home_[r.id], c.building, car_[r.id], uint8_t(route_period_at(net, r.slot - std::min(r.slot, early_s_))) });
		requests.push_back({ c.building, home_[r.id], car_[r.id], uint8_t(route_period_at(net, r.slot + visit_s_)) });
	}
	if (booked.empty()) {
		return Status::success();
	}
	const auto start = std::chrono::steady_clock::now();
	std::vector<TripPlan> plans(requests.size());
	const Status st = mobility_->plan_trips(requests, plans.data());
	stats_.plan_s += seconds_since(start);
	if (!st.ok()) {
		return st;
	}
	for (size_t i = 0; i < booked.size(); ++i) {
		CareRecord &r = records_[booked[i]];
		const TripPlan &there = plans[2 * i], &back = plans[2 * i + 1];
		if (there.mode == TripMode::none || back.mode == TripMode::none) {
			note(r.booked, r, CareEventKind::no_path);
			set_state(r, CareState::closed);
			continue;
		}
		note(r.booked, r, CareEventKind::book, r.slot);
		set_state(r, CareState::booked);
		const uint32_t ready = r.slot - std::min(r.slot, early_s_);  // запас бывает длиннее времени от начала сценария
		r.depart = std::max(now, ready - std::min(ready, there.time_s));
		plans_[booked[i]] = { there, back };
		push(r.depart / kSecondsPerMinute * kSecondsPerMinute, Step::depart, r.depart, booked[i]);
		push(r.slot, Step::check, r.slot, booked[i]);
	}
	return Status::success();
}

// Кордон изменил пути: записанные раньше выезжают по новому времени пути. Пути на приём без нового остаются прежними.
Status MedicineSim::replan(uint32_t now) {
	std::vector<uint32_t> booked;
	std::vector<TripRequest> requests;
	for (uint32_t i = 0; i < records_.size(); ++i) {
		const CareRecord &r = records_[i];
		if (r.state == CareState::booked && r.depart >= now) {
			booked.push_back(i);
			requests.push_back({ home_[r.id], clinic_[r.clinic].building, car_[r.id], plans_[i].there.period });
		}
	}
	std::vector<TripPlan> plans(requests.size());
	const Status st = mobility_->plan_trips(requests, plans.data());
	for (size_t i = 0; st.ok() && i < booked.size(); ++i) {
		CareRecord &r = records_[booked[i]];
		if (plans[i].mode == TripMode::none) {
			continue;
		}
		plans_[booked[i]].there = plans[i];
		const uint32_t ready = r.slot - std::min(r.slot, early_s_);
		const uint32_t depart = std::max(now, ready - std::min(ready, plans[i].time_s));
		if (depart != r.depart) {
			r.depart = depart;
			push(depart / kSecondsPerMinute * kSecondsPerMinute, Step::depart, depart, booked[i]);
		}
	}
	return st;
}

// Выезды следующей минуты. Кого нет дома — останется записан и пропустит приём.
Status MedicineSim::depart(const std::vector<Event> &batch) {
	std::vector<Errand> errands;
	std::vector<uint32_t> index;
	for (const Event &e : batch) {
		const CareRecord &r = records_[e.index];
		// Время выезда могло вернуться к прежнему после двух смен кордона: тогда событий два, одно за другим.
		if (r.state != CareState::booked || r.depart != e.time || (!index.empty() && index.back() == e.index)) {
			continue;
		}
		const TripPair &plans = plans_[e.index];
		errands.push_back({ r.id, r.depart, r.slot, r.slot + visit_s_, clinic_[r.clinic].building, plans.there, plans.back });
		index.push_back(e.index);
	}
	if (errands.empty()) {
		return Status::success();
	}
	std::vector<uint8_t> started;
	const Status st = mobility_->start_errands(errands, started);
	for (size_t i = 0; st.ok() && i < index.size(); ++i) {
		plans_.erase(index[i]);
		if (started[i]) {
			set_state(records_[index[i]], CareState::travelling);
		}
	}
	return st;
}

// Случаи раньше смертей: умерший в эту же минуту уже может быть выявлен.
void MedicineSim::report(uint32_t now) {
	if (reports_.active()) {
		for (const DetectedCase &c : found_) {
			reports_.add_case(c);
		}
		for (const StageRecord &s : changed_) {
			if (s.to != Stage::D) {
				continue;
			}
			uint32_t detected = kNoEvent;
			const CareRecord *care = record(s.id);
			const BedRecord *bed = hospital_.record(s.id);
			if (care != nullptr && care->positive && care->state == CareState::done) {
				detected = care->result;
			} else if (bed != nullptr && bed->positive && bed->result < now) {
				detected = bed->result;
			}
			reports_.add_death(s.id, s.time, detected);
		}
		reports_.advance_to(now);
	}
	found_.clear();
}

Status MedicineSim::step(uint32_t now) {
	take_changes(now);
	if (mobility_->cordon_changed_at() != cordon_seen_ && mobility_->cordon_changed_at() != kNoEvent) {
		cordon_seen_ = mobility_->cordon_changed_at();
		if (!records_.empty()) {
			push(now, Step::replan, cordon_seen_, 0);
		}
	}
	std::vector<Event> batch;
	Status st = Status::success();
	while (st.ok() && !events_.empty() && events_.front().boundary <= now) {
		// Записи и выезды одной границы — вместе: пути считаются одним запросом.
		const Step kind = events_.front().step;
		batch.clear();
		while (!events_.empty() && events_.front().boundary <= now && events_.front().step == kind) {
			std::pop_heap(events_.begin(), events_.end(), std::greater<Event>());
			batch.push_back(events_.back());
			events_.pop_back();
		}
		switch (kind) {
			case Step::change:
				for (const Event &e : batch) {
					CareRecord &r = records_[e.index];
					const bool left = r.state == CareState::travelling && e.time > r.depart;
					if (left || (r.state != CareState::waiting && r.state != CareState::booked && r.state != CareState::travelling)) {
						continue;  // уже выехал на приём или был на нём
					}
					if (r.slot != kNoEvent) {
						note(e.time, r, CareEventKind::cancel);
					}
					plans_.erase(e.index);
					set_state(r, CareState::closed);
				}
				break;
			case Step::result:
				for (const Event &e : batch) {
					CareRecord &r = records_[e.index];
					note(e.time, r, r.positive ? CareEventKind::positive : CareEventKind::negative);
					if (r.positive) {
						found_.push_back({ r.id, r.result });
					}
					set_state(r, CareState::done);
				}
				break;
			case Step::check:
				for (const Event &e : batch) {
					check_visit(now, e.index);
				}
				break;
			case Step::book:
				st = book(now, batch);
				break;
			case Step::replan:
				st = replan(now);
				break;
			case Step::depart:
				st = depart(batch);
				break;
		}
	}
	stats_.max_waiting = std::max(stats_.max_waiting, counts_[size_t(CareState::booked)]);
	if (st.ok()) {
		st = hospital_.step(now, changed_, [this](uint32_t id) {
			const CareRecord *r = record(id);
			return r != nullptr && r->positive;
		}, found_);
	}
	report(now);
	changed_.clear();
	return st;
}

Status MedicineSim::on_window(uint32_t begin, uint32_t end, const std::vector<const std::vector<PresenceEvent> *> &events) {
	if (mobility_ == nullptr) {
		return Status::error(StatusCode::invalid_state, "Медицина: расчёт не подготовлен");
	}
	Status st = inner_->on_window(begin, end, events);
	if (!st.ok()) {
		return st;
	}
	const auto start = std::chrono::steady_clock::now();
	for (const StageRecord &s : disease_->changes()) {
		if (s.to == Stage::Is || s.from == Stage::Is || s.to == Stage::D || (hospital_.active() && (s.from == Stage::V || s.from == Stage::H))) {
			changed_.push_back(s);
		}
	}
	if (end % kSecondsPerMinute == 0) {
		st = step(end);
	}
	stats_.step_s += seconds_since(start);
	return st;
}

TripDecision MedicineSim::decide(uint32_t id, TripKind kind, uint32_t t) const {
	const TripDecision d = trips_->decide(id, kind, t);
	if (d != TripDecision::go || (kind != TripKind::outbound && kind != TripKind::visit)) {
		return d;
	}
	// Записи есть только у тех, у кого симптомы появились раньше этой минуты.
	const Stage stage = disease_->stage_at(id, t);  // внутри окна стадия могла смениться
	if (stage != Stage::Is && stage != Stage::R) {
		return d;
	}
	if (hospital_.active() && hospital_.isolated(id, t)) {
		return TripDecision::skip;
	}
	const CareRecord *r = record(id);
	if (r == nullptr) {
		return d;
	}
	const bool isolated = t >= r->result && t < r->isolated_until;
	const bool visit_day = r->state != CareState::waiting && r->state != CareState::closed &&
			t / kSecondsPerDay == r->slot / kSecondsPerDay;
	return isolated || visit_day ? TripDecision::skip : d;
}

// ---------- Проверка и выход ----------

bool MedicineSim::conserved() const {
	std::array<uint64_t, kCareStates> counts{};
	for (const CareRecord &r : records_) {
		++counts[size_t(r.state)];
	}
	const auto event = [&](CareEventKind k) { return stats_.events[size_t(k)]; };
	const uint64_t open = counts_[size_t(CareState::booked)] + counts_[size_t(CareState::travelling)];
	// Каждая запись закончилась приёмом, пропуском или отменой либо ещё ждёт; отмена бывает и после пропуска.
	const uint64_t closed = event(CareEventKind::visit) + event(CareEventKind::miss) + open;
	return counts == counts_ && records_.size() == stats_.seekers && event(CareEventKind::book) >= closed &&
			event(CareEventKind::book) <= closed + event(CareEventKind::cancel) &&
			event(CareEventKind::visit) == counts_[size_t(CareState::tested)] + counts_[size_t(CareState::done)] &&
			counts_[size_t(CareState::done)] == event(CareEventKind::positive) + event(CareEventKind::negative) && hospital_.conserved();
}

std::vector<CareEvent> MedicineSim::log() const {
	std::vector<CareEvent> out = log_;
	std::stable_sort(out.begin(), out.end(), [](const CareEvent &a, const CareEvent &b) {
		return std::tie(a.time, a.id, a.kind) < std::tie(b.time, b.id, b.kind);
	});
	return out;
}

uint64_t MedicineSim::memory_bytes() const {
	return records_.capacity() * sizeof(CareRecord) + (index_.capacity() + clinic_of_.capacity()) * sizeof(uint32_t) +
			clinic_.capacity() * sizeof(Clinic) + events_.capacity() * sizeof(Event) + log_.capacity() * sizeof(CareEvent) +
			plans_.size() * (sizeof(TripPair) + 4 * sizeof(void *)) + plans_.bucket_count() * sizeof(void *) + hospital_.memory_bytes() +
			reports_.memory_bytes();
}

uint64_t MedicineSim::state_hash() const {
	uint64_t h = 0xcbf29ce484222325ull;
	const auto add = [&h](uint64_t word) {
		h ^= word;
		h *= 0x100000001b3ull;
	};
	for (const CareRecord &r : records_) {
		add(uint64_t(r.id) << 32 | r.booked);
		add(uint64_t(r.slot) << 32 | r.depart);
		add(uint64_t(r.result) << 32 | r.isolated_until);
		add(uint64_t(r.missed) << 16 | uint64_t(r.state) << 8 | uint64_t(r.positive));
	}
	for (const Clinic &c : clinic_) {
		add(uint64_t(c.day) << 32 | c.next);
	}
	if (hospital_.active()) {
		add(hospital_.state_hash());
	}
	return h;
}

} // namespace mesim
