// Тесты заражения по группам присутствия (#113). Случайные присутствия сверяются с посекундным перебором
// в этом файле: кто, когда, где и от кого заразился. На сцене tests/scenarios/epidemic_mini поездки
// считает ядро, а заражения и переходы обязаны совпасть с эталоном на GDScript. В мини-городе с
// расписаниями и посещениями результат не зависит от числа потоков и порций, состав групп сходится с
// движением, без решений о поездках (#114) болезнь их не меняет, при нулевом риске заражений нет; с
// решениями больные остаются дома в заданной доле, умершие не ездят, численность сходится.
// Запуск: mesim_transmission_tests <каталог tests/scenarios> <каталог tests/fixtures/sim_mini>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <tuple>
#include <vector>

#include "disease_scene.h"
#include "mesim/disease.h"
#include "mesim/illness_trips.h"
#include "mesim/measures.h"
#include "mesim/medicine.h"
#include "mesim/mobility.h"
#include "mesim/rng.h"
#include "mesim/session_trips.h"
#include "mesim/transmission.h"
#include "measures_scene.h"
#include "mini_world.h"
#include "scene_loader.h"
#include "worker_pool.h"

using namespace mesim;
using scene_test::dnum;
using scene_test::inum;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                   \
	do {                                                                                   \
		++g_checks;                                                                        \
		if (!(condition)) {                                                                \
			++g_failures;                                                                  \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);      \
		}                                                                                  \
	} while (0)

constexpr uint32_t kDay = kSecondsPerDay;

using Infection = std::tuple<uint32_t, uint32_t, uint32_t, int, uint32_t, uint32_t, uint32_t>;  // время, житель, источник, место
using Transition = std::tuple<uint32_t, uint32_t, int, int>;

std::vector<Infection> infections_of(const TransmissionSim &sim) {
	std::vector<Infection> out;
	for (const InfectionRecord &r : sim.log()) {
		out.emplace_back(r.time, r.id, r.source, int(r.place.kind), r.place.a, r.place.b, r.place.c);
	}
	return out;
}

std::vector<Transition> transitions_of(const DiseaseSim &sim) {
	std::vector<Transition> out;
	for (const StageRecord &r : sim.log()) {
		out.emplace_back(r.time, r.id, int(r.from), int(r.to));
	}
	return out;
}

// ---------- Случайные присутствия и посекундный перебор ----------

struct Stay {
	uint32_t from, to, group;
};

struct Town : PresenceView {
	PresenceLayout layout;
	std::vector<std::vector<Stay>> stays;  // по жителям, по времени
	uint32_t now = 0;

	PresenceLayout presence_layout() const override { return layout; }
	uint32_t present_group(uint32_t id) const override {
		for (const Stay &s : stays[id]) {
			if (s.from < now && s.to >= now) {
				return s.group;
			}
		}
		return kNoGroup;
	}
	void standing_groups(uint32_t first, uint32_t count, uint32_t *out) const override {
		for (uint32_t i = 0; i < count; ++i) {
			const uint32_t g = present_group(first + i);
			out[i] = g != kNoGroup && layout.kind(g) != PresenceKind::ride ? g : kNoGroup;
		}
	}
	size_t carriers() const override { return 1; }
	void riders(size_t, std::vector<PresentRider> &out) const override {
		out.clear();
		for (uint32_t id = 0; id < stays.size(); ++id) {
			const uint32_t g = present_group(id);
			if (g != kNoGroup && layout.kind(g) == PresenceKind::ride) {
				out.push_back({ id, g });
			}
		}
	}
	bool members(uint32_t group, std::vector<uint32_t> &out) const override {
		if (layout.kind(group) == PresenceKind::visit) {
			return false;
		}
		for (uint32_t id = 0; id < stays.size(); ++id) {
			if (present_group(id) == group) {
				out.push_back(id);
			}
		}
		return true;
	}
	PresencePlace describe(uint32_t group) const override { return { layout.kind(group), group, 0, 0 }; }
};

struct MaskChange {  // с секунды time в этих видах групп в масках эти жители
	uint32_t time = 0;
	uint8_t kinds = 0;
	std::vector<uint64_t> who;
	bool on(uint32_t id, PresenceKind kind) const {
		return (kinds >> int(kind) & 1) != 0 && (who[id >> 6] >> (id & 63) & 1) != 0;
	}
};

struct Case {
	Town town;
	std::vector<MaskChange> masks;
	double mask_source = 1.0, mask_receiver = 1.0;
	DiseaseParams params;
	std::vector<uint8_t> health;
	std::array<double, kPresenceKinds> rate{};
	uint64_t seed = 0;
	uint32_t end = 0;
};

// Короткая болезнь и частые перемещения, в том числе несколько за минуту и нулевой длины.
void make_case(uint32_t seed, uint32_t persons, uint32_t days, Case &c) {
	std::mt19937 rng(seed);
	auto below = [&rng](uint32_t n) { return uint32_t(rng() % n); };
	DiseaseSettings s;
	const double base[kCourseDurations] = { 1.0, 0.5, 5, 4, 1, 3 };
	for (int d = 0; d < kCourseDurations; ++d) {
		for (int i = 0; i < kDurationQuantiles; ++i) {
			s.durations_h[d][i] = base[d] * (1.0 + 0.1 * i);
		}
	}
	s.infectiousness[int(Stage::Ip)] = 1.0;
	s.infectiousness[int(Stage::Ia)] = 0.4;
	s.infectiousness[int(Stage::Is)] = 1.0;
	s.infectiousness[int(Stage::V)] = 2.5;
	s.health = { { 1.0, 0.6, 0.5, 0.5 }, { 1.7, 0.9, 0.8, 0.8 }, { 0.0, 0.5, 0.5, 0.5 } };
	CHECK(make_disease_params(s, 3600, c.params).ok());
	c.rate = { { 0.3, 0.2, 0.6, 1.0 } };
	c.seed = seed;
	c.end = days * kDay;
	PresenceLayout &l = c.town.layout;
	l = PresenceLayout{ persons / 4, persons / 10, 3, 5 };
	c.town.stays.resize(persons);
	for (uint32_t id = 0; id < persons; ++id) {
		c.health.push_back(uint8_t(below(10) == 0 ? 2 : below(3) == 0));
		uint32_t t = below(4) == 0 ? below(600) : 0;
		while (t < c.end) {
			const uint32_t style = below(10);
			const uint32_t length = style < 3 ? below(40) : style < 7 ? below(1800) : below(8 * 3600);
			const uint32_t kind = below(8);
			uint32_t group = kNoGroup;
			if (kind < 3) {
				group = id / 4;
			} else if (kind < 5) {
				group = l.households + id % l.collectives;
			} else if (kind == 5) {
				group = l.first_visit() + below(l.visits);
			} else if (kind == 6) {
				group = l.first_ride(t / kDay) + below(l.rides);
			}
			if (group != kNoGroup && group < l.total()) {
				c.town.stays[id].push_back({ t, std::min(t + length, c.end), group });
			}
			t += length + (below(3) == 0 ? 0 : below(90));
		}
	}
}

struct Outcome {
	std::vector<Infection> infections;
	std::vector<Transition> transitions;
	std::vector<uint64_t> hashes;
};

const std::vector<uint32_t> kPatients = { 0, 5, 6 };

// Каждую секунду: риск группы растёт, дошедшие до порога заражаются, затем переходы, выходы и входы.
Outcome brute(const Case &c) {
	Outcome out;
	const PresenceLayout &l = c.town.layout;
	const uint64_t key = rng_stream_key(c.seed, RngStream::transmission), course = rng_stream_key(c.seed, RngStream::course);
	const uint32_t n = uint32_t(c.town.stays.size());
	struct Person {
		Stage stage = Stage::S;
		uint32_t next = kNoEvent;
		uint64_t taken = 0, entered = 0;
		uint32_t limit = 0, group = kNoGroup;
		size_t at = 0;  // номер текущего или следующего присутствия
	};
	std::vector<Person> people(n);
	const uint32_t source_f = uint32_t(c.mask_source * 1024 + 0.5), receiver_f = uint32_t(c.mask_receiver * 1024 + 0.5);
	const MaskChange *masks = nullptr;
	size_t next_mask = 0;
	auto in_mask = [&](uint32_t id) { return masks != nullptr && masks->on(id, l.kind(people[id].group)); };
	auto source = [&](uint32_t id, Stage stage) {
		const uint32_t q = c.params.infectiousness[int(stage)];
		return in_mask(id) ? q * source_f >> 10 : q;
	};
	auto taker = [&](uint32_t id) -> uint64_t {
		const uint32_t s = c.params.health[c.health[id]].susceptibility;
		return people[id].group != kNoGroup && in_mask(id) ? s * receiver_f >> 10 : s;
	};
	std::vector<uint64_t> risk(size_t(l.total()), 0);
	std::vector<std::map<uint32_t, uint32_t>> present(size_t(l.total()));  // группа → житель → заразность
	auto rate = [&](uint32_t g) { return uint64_t(c.rate[int(l.kind(g))] / 3600.0 * 4294967296.0 + 0.5); };
	auto enter_stage = [&](uint32_t id, Stage to, uint32_t t) {
		Person &p = people[id];
		out.transitions.emplace_back(t, id, int(p.stage), int(to));
		p.stage = to;
		p.next = next_stage_change(c.params, course, id, c.health[id], to, t).time;
		if (p.group != kNoGroup) {
			if (to == Stage::D) {
				present[p.group].erase(id);
			} else {
				present[p.group][id] = source(id, to);
			}
		}
	};
	for (uint32_t id = 0; id < n; ++id) {
		people[id].limit = infection_risk_limit(key, id);
	}
	for (uint32_t id : kPatients) {
		enter_stage(id, Stage::E, 0);
		enter_stage(id, Stage::Ip, 0);
		out.infections.emplace_back(0, id, kNoSource, 0, kNoGroup, 0, 0);
	}
	for (uint32_t t = 0; t < c.end; ++t) {
		if (t > 0) {
			for (uint32_t g = 0; g < risk.size(); ++g) {
				uint64_t total = 0;
				for (const auto &x : present[g]) {
					total += x.second;
				}
				if (total > 0 && present[g].size() > 1) {
					risk[g] += total * rate(g) / (uint64_t(present[g].size() - 1) * kDiseaseUnit);
				}
			}
		}
		std::vector<uint32_t> ill;
		for (uint32_t id = 0; id < n; ++id) {
			Person &p = people[id];
			const uint64_t s = taker(id);
			if (p.stage == Stage::S && p.group != kNoGroup && p.taken + (risk[p.group] * s >> 16) - p.entered >= p.limit) {
				uint64_t total = 0;
				for (const auto &x : present[p.group]) {
					total += x.second;
				}
				RngDraws draws(key, id, 0, 0);
				draws.next_u32();
				int64_t r = draws.below(total);
				uint32_t from = kNoSource;
				for (const auto &x : present[p.group]) {
					r -= x.second;
					if (r < 0) {
						from = x.first;
						break;
					}
				}
				out.infections.emplace_back(t, id, from, int(l.kind(p.group)), p.group, 0, 0);
				ill.push_back(id);
			}
		}
		for (uint32_t id : ill) {
			enter_stage(id, Stage::E, t);
		}
		if (next_mask < c.masks.size() && c.masks[next_mask].time == t) {
			for (Person &p : people) {
				p.taken += p.group != kNoGroup ? (risk[p.group] * taker(uint32_t(&p - people.data())) >> 16) - p.entered : 0;
			}
			masks = &c.masks[next_mask++];
			for (uint32_t id = 0; id < n; ++id) {
				Person &p = people[id];
				if (p.group != kNoGroup) {
					p.entered = risk[p.group] * taker(id) >> 16;
					if (p.stage != Stage::D) {
						present[p.group][id] = source(id, p.stage);
					}
				}
			}
		}
		if (t % kDay == 0) {
			std::fill_n(risk.begin() + l.first_ride(t / kDay), l.rides, 0);
		}
		for (uint32_t id = 0; id < n; ++id) {
			Person &p = people[id];
			while (p.next == t) {
				enter_stage(id, next_stage(c.params, course, id, c.health[id], p.stage), t);
			}
			const std::vector<Stay> &stays = c.town.stays[id];
			while (p.at < stays.size()) {
				const Stay &stay = stays[p.at];
				if (p.group == kNoGroup && stay.from == t) {
					p.group = stay.group;
					p.entered = risk[p.group] * taker(id) >> 16;
					if (p.stage != Stage::D) {
						present[p.group][id] = source(id, p.stage);
					}
				}
				if (p.group == kNoGroup || stay.to != t) {
					break;
				}
				p.taken += (risk[p.group] * taker(id) >> 16) - p.entered;
				present[p.group].erase(id);
				p.group = kNoGroup;
				++p.at;
			}
		}
	}
	std::sort(out.infections.begin(), out.infections.end());
	std::sort(out.transitions.begin(), out.transitions.end());
	return out;
}

struct Mode {
	unsigned threads = 1;
	uint32_t step = 60;
	uint32_t sweep_s = 3600;
	size_t history_limit = size_t(4) << 20;
};

Outcome run_case(Case &c, const Mode &mode) {
	Outcome out;
	WorkerPool pool(mode.threads);
	DiseaseOptions disease_options;
	disease_options.log_all = disease_options.keep_changes = true;
	disease_options.pool = &pool;
	DiseaseSim disease;
	CHECK(disease.init(c.params, c.seed, c.health.data(), c.health.size(), disease_options).ok());
	TransmissionOptions options;
	options.rate_per_h = c.rate;
	options.sweep_s = mode.sweep_s;
	options.history_limit = mode.history_limit;
	options.log_all = true;
	options.mask_source = c.mask_source;
	options.mask_receiver = c.mask_receiver;
	size_t next_mask = 0;
	TransmissionSim sim;
	c.town.now = 0;
	CHECK(sim.init(c.town, disease, c.params, c.seed, pool, options).ok());
	for (uint32_t id : kPatients) {
		CHECK(sim.infect(id, true).ok());
	}
	std::vector<std::vector<PresenceEvent>> by_minute(c.end / 60);
	for (uint32_t id = 0; id < c.town.stays.size(); ++id) {
		for (const Stay &s : c.town.stays[id]) {
			by_minute[s.from / 60].push_back(PresenceEvent::make(s.from, id, s.group, true));
			if (s.to < c.end) {
				by_minute[s.to / 60].push_back(PresenceEvent::make(s.to, id, s.group, false));
			}
		}
	}
	bool consistent = true;
	for (uint32_t t = 0; t < c.end;) {
		if (next_mask < c.masks.size() && c.masks[next_mask].time == t) {
			CHECK(sim.set_masks(c.masks[next_mask].kinds, c.masks[next_mask].who).ok());
			CHECK(sim.groups_consistent());
			++next_mask;
		}
		const uint32_t to = std::min((t / 60 + 1) * 60, t + mode.step);
		// Два списка, как от двух потоков движения, порядок событий перемешан.
		std::vector<PresenceEvent> lists[2];
		for (const PresenceEvent &e : by_minute[t / 60]) {
			if (e.time >= t && e.time < to) {
				lists[e.id % 3 == 0].push_back(e);
			}
		}
		std::reverse(lists[0].begin(), lists[0].end());
		c.town.now = to;
		const Status st = sim.on_window(t, to, { &lists[0], &lists[1] });
		CHECK(st.ok());
		if (!st.ok()) {
			std::fprintf(stderr, "%s\n", st.message.c_str());
			return out;
		}
		t = to;
		if (t % 3600 == 0) {
			out.hashes.push_back(disease.state_hash());
			consistent = consistent && sim.groups_consistent() && disease.conserved();
		}
	}
	CHECK(consistent);
	CHECK(sim.stats().violations == 0);
	out.infections = infections_of(sim);
	out.transitions = transitions_of(disease);
	std::sort(out.infections.begin(), out.infections.end());
	std::sort(out.transitions.begin(), out.transitions.end());
	return out;
}

// Частая смена состава и мест: половина жителей в масках, иногда маска передаёт или пропускает ноль.
void add_masks(uint32_t seed, Case &c) {
	std::mt19937 rng(seed + 100);
	c.mask_source = seed % 3 == 0 ? 0.0 : 0.5;
	c.mask_receiver = seed % 3 == 1 ? 0.0 : 0.7;
	for (uint32_t t = 3600; t < c.end; t += 300 * uint32_t(1 + rng() % 60)) {
		MaskChange m;
		m.time = t;
		m.kinds = uint8_t(rng() % 8 << 1);
		for (size_t w = 0; w < c.town.stays.size() / 64 + 1; ++w) {
			m.who.push_back(uint64_t(rng()) << 32 | rng());
		}
		c.masks.push_back(m);
	}
}

void test_random(uint32_t seed, bool masks) {
	Case c;
	make_case(seed, 120, 3, c);
	if (masks) {
		add_masks(seed, c);
	}
	const Outcome want = brute(c);
	const Outcome got = run_case(c, Mode());
	uint32_t kinds[kPresenceKinds] = {};
	for (const Infection &x : want.infections) {
		kinds[std::get<3>(x)] += std::get<2>(x) != kNoSource;
	}
	std::printf("случайный город %u: заражений дома %u, в коллективе %u, на посещении %u, в рейсе %u\n", seed, kinds[0],
			kinds[1], kinds[2], kinds[3]);
	CHECK(kinds[0] > 3 && (masks || (kinds[1] > 3 && kinds[2] > 3 && kinds[3] > 3)));
	CHECK(got.infections == want.infections);
	CHECK(got.transitions == want.transitions);
	for (const Mode &mode : { Mode{ 4, 60, 3600 }, Mode{ 3, 7, 300 }, Mode{ 2, 60, 60 }, Mode{ 1, 60, 3600, 5 } }) {
		const Outcome other = run_case(c, mode);
		CHECK(other.infections == want.infections);
		CHECK(other.transitions == want.transitions);
		CHECK(other.hashes.size() == got.hashes.size());
		if (mode.sweep_s == 3600) {
			CHECK(other.hashes == got.hashes);
		}
	}
}

// ---------- Решения о поездках ----------

// Все решения «не ехать» и выезды, как их видит движение.
struct Recorder : TripGate {
	const TripGate *trips = nullptr;
	mutable std::mutex mutex;
	mutable std::set<std::tuple<uint32_t, uint32_t, int>> skipped, started;
	TripDecision decide(uint32_t id, TripKind kind, uint32_t t) const override {
		const TripDecision d = trips->decide(id, kind, t);
		std::lock_guard<std::mutex> lock(mutex);
		(d == TripDecision::go ? started : skipped).insert({ t, id, int(kind) });
		return d;
	}
};

// Доля решивших остаться дома — в пределах 4,5σ от настройки у каждой пары кодов.
void test_stay_home_share() {
	const size_t per_class = 20000, classes = size_t(kBehaviorLevels) * kSocioLevels, n = per_class * classes;
	std::vector<uint16_t> profile(n);
	for (size_t id = 0; id < n; ++id) {
		ProfileCodes codes;
		codes.behavior = uint8_t(id % classes / kSocioLevels);
		codes.socio = uint8_t(id % kSocioLevels);
		profile[id] = encode_profile(codes);
	}
	const std::vector<uint8_t> health(n, 0);
	Case c;
	make_case(1, 40, 1, c);
	DiseaseSim disease;
	CHECK(disease.init(c.params, 1, health.data(), n, DiseaseOptions()).ok());
	StayHomeSettings settings;
	IllnessTrips trips;
	CHECK(trips.decide(0, TripKind::outbound, 0) == TripDecision::go);
	CHECK(trips.init(disease, settings, 9, profile.data(), n).ok());
	std::vector<uint32_t> stays(classes, 0);
	for (uint32_t id = 0; id < n; ++id) {
		stays[id % classes] += trips.stays_home(id);
	}
	for (size_t k = 0; k < classes; ++k) {
		const double p = settings.behavior[k / kSocioLevels] * settings.resources[k % kSocioLevels];
		CHECK(std::abs(stays[k] - p * per_class) <= 4.5 * std::sqrt(p * (1.0 - p) * per_class) + 1.0);
	}
	settings.behavior.fill(1.0);
	settings.resources.fill(1.0);
	CHECK(trips.init(disease, settings, 9, profile.data(), n).ok() && trips.stays_home(0) && trips.stays_home(uint32_t(n) - 1));
	settings.behavior.fill(0.0);
	CHECK(trips.init(disease, settings, 9, profile.data(), n).ok() && !trips.stays_home(0) && !trips.stays_home(uint32_t(n) - 1));
	settings.behavior[2] = 1.1;
	CHECK(trips.init(disease, settings, 9, profile.data(), n).code == StatusCode::invalid_argument);
	CHECK(trips.init(disease, StayHomeSettings(), 9, profile.data(), n - 1).code == StatusCode::invalid_argument);
	profile[5] = uint16_t(kProfileCount);
	CHECK(trips.init(disease, StayHomeSettings(), 9, profile.data(), n).code == StatusCode::invalid_argument);
}

// ---------- Сцены epidemic_*, clinic_* и hospital_* ----------

StayHomeSettings scene_levels(const json::Value *v) {
	StayHomeSettings s;
	for (size_t i = 0; i < 4; ++i) {
		s.behavior[i] = dnum(&v->get("behavior")->items[i]);
		s.resources[i] = dnum(&v->get("resources")->items[i]);
	}
	return s;
}

MedicineSettings scene_medicine(const json::Value &m) {
	MedicineSettings s;
	s.seek_care = scene_levels(m.get("seek_care"));
	s.isolation = scene_levels(m.get("isolation"));
	for (size_t i = 0; i < size_t(kDurationQuantiles); ++i) {
		s.seek_delay_h[i] = dnum(&m.get("seek_delay_h")->items[i]);
		s.result_delay_h[i] = dnum(&m.get("result_delay_h")->items[i]);
	}
	s.clinic_visits_per_1000 = dnum(m.get("clinic_visits_per_1000"));
	s.clinic_open_h = uint32_t(inum(&m.get("clinic_hours")->items[0]));
	s.clinic_close_h = uint32_t(inum(&m.get("clinic_hours")->items[1]));
	s.visit_min = uint32_t(inum(m.get("visit_min")));
	s.arrive_early_min = uint32_t(inum(m.get("arrive_early_min")));
	s.booking_lead_h = uint32_t(inum(m.get("booking_lead_h")));
	s.test_sensitivity = dnum(m.get("test_sensitivity"));
	s.isolation_days = uint32_t(inum(m.get("isolation_days")));
	s.has_hospitals = m.get("hospitals") != nullptr;
	if (s.has_hospitals) {
		s.hospital = { dnum(m.get("beds_per_1000")), dnum(m.get("transfer_h")), dnum(m.get("hospital_death_factor")) };
	}
	s.has_reports = m.get("report_delay_h") != nullptr;
	if (s.has_reports) {
		s.report_delay_h = dnum(m.get("report_delay_h"));
	}
	return s;
}

// Отказы, посты и очереди по жителям. Номер поста в эталоне — по зонам в порядке вступления, в ядре — по появлению.
void check_cordon_log(const MobilitySim &mobility, const MeasuresSim &measures, const json::Value &expected) {
	std::vector<const CordonDecree *> zones;
	for (const CordonDecree &c : measures.cordons()) {
		for (const DecreeRecord &r : measures.log()) {
			if (r.event == DecreeEvent::in_force && r.measure == Measure::cordon && r.index == c.index) {
				zones.push_back(&c);
			}
		}
	}
	std::stable_sort(zones.begin(), zones.end(), [](const CordonDecree *a, const CordonDecree *b) { return a->from < b->from; });
	std::map<uint32_t, int64_t> number;
	int64_t next = 0;
	for (const CordonDecree *c : zones) {
		for (const CordonPostDecree &p : c->posts) {
			number[p.number] = next++;
		}
	}
	using Row = std::tuple<uint32_t, uint32_t, std::string, std::string>;
	std::vector<Row> got, want;
	for (const LogRecord &r : mobility.log()) {
		switch (r.event) {
			case LogEvent::denied: got.emplace_back(r.time, r.id, "denied", r.a == 0 ? "pass" : "path"); break;
			case LogEvent::free_way: got.emplace_back(r.time, r.id, "free", ""); break;
			case LogEvent::post_queue: got.emplace_back(r.time, r.id, "post_queue", std::to_string(number[r.a])); break;
			case LogEvent::post_pass: got.emplace_back(r.time, r.id, "post_pass", std::to_string(number[r.a])); break;
			case LogEvent::post_cancel: got.emplace_back(r.time, r.id, "post_cancel", std::to_string(number[r.a])); break;
			default: break;
		}
	}
	for (const json::Value &x : expected.items) {
		const std::vector<json::Value> &w = x.items;
		want.emplace_back(uint32_t(inum(&w[0])), uint32_t(inum(&w[1])), w[2].string,
				w.size() < 4 ? "" : w[3].is_string() ? w[3].string : std::to_string(inum(&w[3])));
	}
	std::sort(got.begin(), got.end());
	std::sort(want.begin(), want.end());
	CHECK(got.size() == want.size());
	for (size_t i = 0; i < std::min(got.size(), want.size()); ++i) {
		CHECK(got[i] == want[i]);
		if (got[i] != want[i]) {
			const auto show = [](const char *who, const Row &x) {
				std::fprintf(stderr, "%s: %u житель %u %s %s\n", who, std::get<0>(x), std::get<1>(x), std::get<2>(x).c_str(), std::get<3>(x).c_str());
			};
			show("ядро", got[i]);
			show("эталон", want[i]);
			break;
		}
	}
}

// Пропавшие смены: у эталона — список [сутки, житель, причина], у ядра — сумма их длин по причинам.
void check_lost_work(const LostWork &lost, const json::Value &absent, const std::vector<uint32_t> &arrive_by, const std::vector<uint32_t> &leave_at) {
	uint64_t illness = 0, remote = 0, cordon = 0;
	for (const json::Value &x : absent.items) {
		const size_t id = size_t(inum(&x.items[1]));
		const uint64_t length = leave_at[id] + (leave_at[id] < arrive_by[id] ? kDay : 0) - arrive_by[id];
		const std::string &cause = x.items[2].string;
		(cause == "illness" ? illness : cause == "remote" ? remote : cordon) += length;
	}
	CHECK(lost.illness_s == illness && lost.remote_s == remote && lost.cordon_s == cordon);
	if (lost.illness_s != illness || lost.remote_s != remote || lost.cordon_s != cordon) {
		std::fprintf(stderr, "потерянные часы: ядро %.2f %.2f %.2f, эталон %.2f %.2f %.2f\n", lost.illness_s / 3600.0, lost.remote_s / 3600.0,
				lost.cordon_s / 3600.0, illness / 3600.0, remote / 3600.0, cordon / 3600.0);
	}
	uint64_t in_zones = 0;
	for (const LostWork::Zone &z : lost.zones) {
		in_zones += z.lost_s;
		CHECK(z.cancelled > 0);
	}
	CHECK(in_zones <= lost.cordon_s && (lost.cordon_s == 0) == lost.zones.empty());
}

void test_scene(const std::string &dir, const std::string &name, unsigned threads, uint32_t step, uint32_t chunk) {
	json::Value data, expected;
	scene_test::Scene scene;
	CHECK(scene_test::read_json(dir + "/" + name + "/scene.json", data));
	CHECK(scene_test::read_json(dir + "/" + name + "/expected.json", expected));
	if (g_failures > 0 || !scene_test::load_scene(dir + "/" + data.get("mobility_scene")->string + "/scene.json", scene)) {
		CHECK(false);
		return;
	}
	TripPlanner planner;
	CHECK(planner.build(scene.net).ok());
	std::vector<uint32_t> owner;
	const std::vector<TripRequest> requests = scene_test::scene_requests(scene, owner);
	std::vector<TripPlan> plans;
	PathCache cache;
	PlanStats plan_stats;
	CrowdingParams crowding;
	crowding.iterations = 0;
	CrowdingReport report;
	CHECK(plan_with_crowding(scene.net, planner, requests, plans, cache, scene.fleet, crowding, PlanOptions(), report, plan_stats).ok());
	const uint32_t n = uint32_t(scene.residents.size());
	std::vector<uint32_t> home, place, arrive_by, leave_at, plan_index(n, kRouteNone);
	std::vector<uint8_t> car, health;
	for (size_t k = 0; k < owner.size(); k += 2) {
		plan_index[owner[k]] = uint32_t(k);
	}
	for (const scene_test::Resident &r : scene.residents) {
		home.push_back(r.home);
		place.push_back(r.place);
		car.push_back(r.car);
		arrive_by.push_back(r.arrive_by);
		leave_at.push_back(r.leave_at);
	}
	MobilityPopulation pop;
	pop.persons = n;
	pop.home = home.data();
	pop.place = place.data();
	pop.car = car.data();
	pop.plan_index = plan_index.data();
	pop.plans = plans.data();
	pop.plan_count = plans.size();
	std::vector<uint32_t> household, household_first = { 0 }, collective(n, kNoGroup), collective_first = { 0 }, members;
	for (const json::Value &size : data.get("household_sizes")->items) {
		household.insert(household.end(), size_t(inum(&size)), uint32_t(household_first.size()) - 1);
		household_first.push_back(uint32_t(household.size()));
	}
	for (const json::Value &list : data.get("collectives")->items) {
		for (const json::Value &id : list.items) {
			collective[size_t(inum(&id))] = uint32_t(collective_first.size()) - 1;
			members.push_back(uint32_t(inum(&id)));
		}
		collective_first.push_back(uint32_t(members.size()));
	}
	for (const json::Value &p : data.get("persons")->items) {
		health.push_back(uint8_t(inum(&p)));
	}
	const uint32_t end = uint32_t(inum(data.get("days"))) * kDay;
	const uint64_t seed = uint64_t(inum(data.get("seed")));
	const json::Value *decrees = data.get("measures");
	const std::vector<uint8_t> worker = decrees != nullptr ? scene_test::scene_workers(*decrees, n) : std::vector<uint8_t>(n, 0);
	const FixedSchedule schedule(pop, arrive_by.data(), leave_at.data(), end, worker.data());
	MobilityOptions options;
	options.horizon = end;
	options.threads = threads;
	options.resident_chunk = options.cluster_chunk = chunk;
	options.presence = PresenceGroups{ household.data(), household_first.data(), uint32_t(household_first.size()) - 1,
		collective.data(), collective_first.data(), members.data(), uint32_t(collective_first.size()) - 1 };
	const json::Value *cordon = decrees != nullptr ? decrees->get("cordon") : nullptr;
	Cordons cordons;
	MeasuresSim measures;
	if (cordon != nullptr) {
		Cordons::Rules rules;
		rules.service_s = uint32_t(inum(cordon->get("service_s")));
		rules.patience_s = uint32_t(dnum(cordon->get("patience_h")) * 3600.0);
		CHECK(cordons.init(planner, cache, pop, rules, measures.pass_bits()).ok());
		pop.cordons = &cordons;
		options.log_all = true;
	}
	MobilitySim mobility;
	CHECK(mobility.init(planner, cache, scene.fleet, scene.seed, pop, schedule, options).ok());
	DiseaseParams params;
	TransmissionOptions transmission_options;
	transmission_options.sweep_s = uint32_t(inum(data.get("sweep_s")));
	transmission_options.log_all = true;
	const MeasureSettings measure_settings = decrees != nullptr ? scene_test::scene_measures(*decrees) : MeasureSettings();
	transmission_options.mask_source = measure_settings.mask_source;
	transmission_options.mask_receiver = measure_settings.mask_receiver;
	for (int k = 0; k < kPresenceKinds; ++k) {
		transmission_options.rate_per_h[size_t(k)] = dnum(data.get("contexts")->get(presence_kind_name(PresenceKind(k))));
	}
	CHECK(make_disease_params(scene_test::scene_settings(data), transmission_options.sweep_s, params).ok());
	DiseaseOptions disease_options;
	disease_options.log_all = disease_options.keep_changes = true;
	disease_options.pool = &mobility.workers();
	DiseaseSim disease;
	CHECK(disease.init(params, seed, health.data(), n, disease_options).ok());
	TransmissionSim sim;
	CHECK(sim.init(mobility, disease, params, seed, mobility.workers(), transmission_options).ok());
	mobility.set_presence_observer(&sim);
	std::vector<uint16_t> profile;
	for (uint32_t id = 0; id < n; ++id) {
		ProfileCodes codes;
		codes.behavior = uint8_t(inum(&data.get("behavior")->items[id]));
		codes.socio = uint8_t(inum(&data.get("resources")->items[id]));
		profile.push_back(encode_profile(codes));
	}
	IllnessTrips trips;
	CHECK(trips.init(disease, scene_levels(data.get("stay_home")), seed, profile.data(), n).ok());
	Recorder gate;
	gate.trips = &trips;
	MedicineSim medicine;
	const json::Value *care = data.get("medicine");
	if (care != nullptr) {
		std::vector<uint32_t> clinics;
		for (const json::Value &b : care->get("clinics")->items) {
			clinics.push_back(uint32_t(inum(&b)));
		}
		std::vector<HospitalSite> hospitals;
		for (size_t h = 0; care->get("hospitals") != nullptr && h < care->get("hospitals")->items.size(); ++h) {
			hospitals.push_back({ uint32_t(inum(&care->get("hospitals")->items[h])), uint64_t(inum(&care->get("hospital_areas")->items[h])) });
		}
		MedicineOptions medicine_options;
		medicine_options.start_weekday = uint8_t(inum(care->get("start_weekday")));
		medicine_options.log_all = true;
		const Status st = medicine.init(mobility, disease, trips, sim, scene_medicine(*care), scene_levels(data.get("stay_home")), seed,
				profile.data(), home.data(), car.data(), clinics, hospitals, medicine_options);
		CHECK(st.ok());
		mobility.set_presence_observer(&medicine);
		gate.trips = &medicine;
	}
	mobility.set_trip_gate(&gate);
	RemoteWork remote;
	std::vector<Command> commands;
	if (decrees != nullptr) {
		CHECK(measures.init(measure_settings, seed, profile.data(), worker.data(), n,
				kDefaultIntervalS, mobility.workers()).ok());
		remote.init(measures, *gate.trips);
		gate.trips = &remote;
		json::Value roads;
		if (cordon != nullptr) {
			CHECK(scene_test::read_json(dir + "/" + data.get("mobility_scene")->string + "/scene.json", roads));
			CHECK(measures.init_cordons(scene_test::scene_cordon(*cordon), planner.network(), worker.data()).ok());
		}
		commands = scene_test::scene_decrees(*decrees, &measures, &roads);
	}
	size_t next_command = 0;
	LostWork lost, day;  // day — ещё не закрытые сутки
	std::vector<std::array<uint64_t, 3>> work;  // [полночь, потеряно, запланировано]
	for (const json::Value &p : data.get("initial")->items) {
		CHECK(sim.infect(uint32_t(inum(p.get("person"))), p.get("stage")->string == "Ip").ok());
	}
	// Смены, пропавшие из-за болезни к секунде t, по эталону: и посреди приёма, и в больнице.
	std::vector<std::pair<uint32_t, uint32_t>> missed;
	if (decrees != nullptr) {
		for (const json::Value &x : expected.get("absent")->items) {
			const uint32_t id = uint32_t(inum(&x.items[1]));
			Shift shift;
			if (x.items[2].string == "illness" && schedule.last_shift(id, uint32_t(inum(&x.items[0])) * kDay + arrive_by[id], shift)) {
				missed.emplace_back(shift.out, shift.length_s);
			}
		}
	}
	auto illness_by = [&](uint32_t t) {
		uint64_t sum = 0;
		for (const auto &[out, length] : missed) {
			sum += out < t ? length : 0;
		}
		return sum;
	};
	auto advance = [&](uint32_t t) {
		while (mobility.now() < t) {
			uint32_t to = std::min(t, mobility.now() + step);
			if (decrees != nullptr) {  // границы интервалов — как у сессии
				const uint32_t now = mobility.now();
				if (now % kDefaultIntervalS == 0) {
					day.add(mobility.take_lost_work());
					CHECK(cordon != nullptr || lost.illness_s + day.illness_s == illness_by(now));  // с кордоном выезды сдвигает объезд
				}
				if (now % kDay == 0) {
					lost.add(day);
					const uint64_t gone = day.illness_s + day.remote_s * kRemoteLossPercent / 100 + day.cordon_s;
					measures.set_work(gone, day.planned_s);
					if (day.planned_s > 0) {
						work.push_back({ now, gone, day.planned_s });
					}
					day = LostWork();
				}
				to = std::min(to, (now / kDefaultIntervalS + 1) * kDefaultIntervalS);
				if (now % kDefaultIntervalS == 0) {
					for (; next_command < commands.size() && commands[next_command].time == now; ++next_command) {
						measures.apply_command(commands[next_command]);
					}
					measures.begin(now);
					if (measures.cordons_changed()) {
						mobility.change_cordons(measures.sync_cordons(cordons, now));
					}
					CHECK(!measures.masks_changed() || sim.set_masks(measures.mask_places(), measures.complying_bits(Measure::masks)).ok());
				}
			}
			const Status st = mobility.advance_to(to);
			CHECK(st.ok());
			if (!st.ok()) {
				std::fprintf(stderr, "%s\n", st.message.c_str());
				return;
			}
		}
	};
	for (const json::Value &c : expected.get("checkpoints")->items) {
		advance(uint32_t(inum(c.get("t"))));
		const std::vector<json::Value> &stages = c.get("stages")->items;
		CHECK(stages.size() == n);
		for (uint32_t id = 0; id < n && id < stages.size(); ++id) {
			CHECK(stages[id].string == stage_name(disease.stage(id)));
		}
		CHECK(disease.conserved() && sim.groups_consistent());
	}
	advance(end);
	CHECK(mobility.violation_count() == 0 && sim.stats().violations == 0);
	if (decrees != nullptr) {
		lost.add(day);
		lost.add(mobility.take_lost_work());
		check_lost_work(lost, *expected.get("absent"), arrive_by, leave_at);
		// Часы по суткам и доход, который они дали.
		size_t row = 0;
		for (const json::Value &w : expected.get("work")->items) {
			if (inum(&w.items[0]) < int64_t(end)) {
				CHECK(row < work.size() && work[row][0] == uint64_t(inum(&w.items[0])) && work[row][1] == uint64_t(inum(&w.items[1])) &&
						work[row][2] == uint64_t(inum(&w.items[2])));
				++row;
			}
		}
		CHECK(row == work.size() && row > 5);
		const std::vector<json::Value> &budget = expected.get("budget")->items;
		CHECK(budget.size() == measures.budget().size());
		for (size_t i = 0; i < std::min(budget.size(), measures.budget().size()); ++i) {
			CHECK(measures.budget()[i].income == inum(&budget[i].items[1]) && measures.budget()[i].left == inum(&budget[i].items[3]));
		}
	}
	if (cordon != nullptr) {
		check_cordon_log(mobility, measures, *expected.get("cordon"));
	}
	if (care != nullptr) {
		CHECK(medicine.conserved());
		const std::vector<CareEvent> got = medicine.log();
		const std::vector<json::Value> &want = expected.get("medicine")->items;
		CHECK(got.size() == want.size());
		for (size_t i = 0; i < got.size() && i < want.size(); ++i) {
			const std::vector<json::Value> &w = want[i].items;
			CHECK(got[i].time == uint32_t(inum(&w[0])) && got[i].id == uint32_t(inum(&w[1])) &&
					w[2].string == care_event_name(got[i].kind) && got[i].clinic == uint32_t(inum(&w[3])));
			CHECK(w.size() == 4 || got[i].slot == uint32_t(inum(&w[4])));
		}
		if (const json::Value *stays = expected.get("hospital")) {
			const std::vector<HospitalEvent> beds = medicine.hospital().log();
			CHECK(beds.size() == stays->items.size());
			for (size_t i = 0; i < beds.size() && i < stays->items.size(); ++i) {
				const std::vector<json::Value> &w = stays->items[i].items;
				CHECK(beds[i].time == uint32_t(inum(&w[0])) && beds[i].id == uint32_t(inum(&w[1])) &&
						w[2].string == hospital_event_name(beds[i].kind) && int32_t(beds[i].hospital) == inum(&w[3]));
			}
		}
		const json::Value *reports = expected.get("reports");
		CHECK(medicine.reports().active() == (reports != nullptr));
		if (reports != nullptr) {
			const std::vector<ReportDay> days = medicine.reports().days(end);
			uint64_t cases = 0, deaths = 0;
			CHECK(days.size() == reports->items.size());
			for (size_t d = 0; d < days.size() && d < reports->items.size(); ++d) {
				const std::vector<json::Value> &w = reports->items[d].items;
				CHECK(days[d].cases == uint64_t(inum(&w[0])) && days[d].deaths == uint64_t(inum(&w[1])));
				cases += days[d].cases;
				deaths += days[d].deaths;
			}
			CHECK(cases == medicine.reports().cases() && deaths == medicine.reports().deaths());
		}
	}

	const std::vector<json::Value> &skipped = expected.get("skipped")->items;
	CHECK(gate.skipped.size() == skipped.size() && mobility.stats().skipped == skipped.size());
	for (const json::Value &x : skipped) {
		CHECK(gate.skipped.count({ uint32_t(inum(&x.items[0])), uint32_t(inum(&x.items[1])), int(inum(&x.items[2])) }) == 1);
	}
	std::vector<int64_t> departures(n, 0);
	for (const auto &x : gate.started) {
		++departures[std::get<1>(x)];
	}
	for (const LogRecord &r : mobility.log()) {  // кого кордон не пустил, тот не выехал
		departures[r.id] -= r.event == LogEvent::denied;
	}
	for (uint32_t id = 0; id < n; ++id) {
		CHECK(departures[id] == inum(&expected.get("departures")->items[id]));
	}

	const std::vector<json::Value> &want = expected.get("infections")->items;
	const std::vector<InfectionRecord> got = sim.log();
	CHECK(got.size() == want.size());
	for (size_t i = 0; i < got.size() && i < want.size(); ++i) {
		const std::vector<json::Value> &w = want[i].items;
		const InfectionRecord &r = got[i];
		CHECK(r.time == uint32_t(inum(&w[0])) && r.id == uint32_t(inum(&w[1])));
		CHECK((r.source == kNoSource ? -1 : int64_t(r.source)) == inum(&w[3]));
		const std::vector<json::Value> &where = w[2].items;
		CHECK(where.empty() == (r.place.a == kNoGroup));
		if (!where.empty()) {
			CHECK(where[0].string == presence_kind_name(r.place.kind) && r.place.a == uint32_t(inum(&where[1])));
			if (r.place.kind == PresenceKind::ride) {
				CHECK(r.place.b == uint32_t(inum(&where[2])) && r.place.c == uint32_t(inum(&where[3])));
			}
		}
	}
	const std::vector<StageRecord> log = disease.log();
	const std::vector<json::Value> &transitions = expected.get("transitions")->items;
	CHECK(log.size() == transitions.size());
	for (size_t i = 0; i < log.size() && i < transitions.size(); ++i) {
		const std::vector<json::Value> &w = transitions[i].items;
		CHECK(log[i].time == uint32_t(inum(&w[0])) && log[i].id == uint32_t(inum(&w[1])) &&
				w[2].string == stage_name(log[i].from) && w[3].string == stage_name(log[i].to));
	}
}

// ---------- Мини-город ----------

struct CityOutcome {
	Outcome epidemic;
	std::vector<uint64_t> movement;
	TransmissionStats stats;
	std::set<std::tuple<uint32_t, uint32_t, int>> skipped;
	std::vector<CareEvent> care;
	uint64_t care_hash = 0;
	std::vector<HospitalEvent> beds;
};

MedicineSettings city_medicine() {
	MedicineSettings s;
	s.seek_care.behavior.fill(0.9);
	s.seek_care.resources.fill(1.0);
	s.isolation.behavior.fill(1.0);
	s.isolation.resources.fill(1.0);
	for (size_t i = 0; i < size_t(kDurationQuantiles); ++i) {
		s.seek_delay_h[i] = double(i);
		s.result_delay_h[i] = 4.0 + double(i);
	}
	s.clinic_visits_per_1000 = 40.0;
	s.arrive_early_min = 2;
	s.test_sensitivity = 0.8;
	s.isolation_days = 14;
	return s;
}

// Журнал медицины против настоящих выездов и стадий: приёмов в день не больше мощности, очередь
// поликлиники по порядку, на приёме — доехавшие, изолированные и записанные на сегодня дома.
void check_care(const Recorder &gate, const MedicineSim &medicine, const Population &population, const RouteNetwork &net) {
	std::map<std::pair<uint32_t, uint32_t>, uint32_t> per_day;
	std::map<uint32_t, uint32_t> last_slot, slot_of;
	std::array<uint32_t, size_t(CareEventKind::count)> kinds{};
	for (const CareEvent &e : medicine.log()) {
		++kinds[size_t(e.kind)];
		if (e.kind == CareEventKind::book) {
			const uint32_t today = ++per_day[{ e.clinic, e.slot / kDay }];
			CHECK(today <= medicine.clinic_capacity(e.clinic));
			CHECK(e.slot >= last_slot[e.clinic] && e.slot / kDay % 7 < 5 && e.slot >= e.time + 2 * 3600);
			last_slot[e.clinic] = slot_of[e.id] = e.slot;
		} else if (e.kind == CareEventKind::visit || e.kind == CareEventKind::miss) {
			CHECK(slot_of[e.id] == e.time);
		}
	}
	for (CareEventKind k : { CareEventKind::book, CareEventKind::visit, CareEventKind::miss, CareEventKind::cancel,
				 CareEventKind::positive, CareEventKind::negative }) {
		CHECK(kinds[size_t(k)] > 0);
	}
	std::printf("мини-город, медицина: обратились %zu, записей %u, приёмов %u, пропусков %u, отмен %u, выявлено %u\n",
			medicine.records().size(), kinds[size_t(CareEventKind::book)], kinds[size_t(CareEventKind::visit)],
			kinds[size_t(CareEventKind::miss)], kinds[size_t(CareEventKind::cancel)], kinds[size_t(CareEventKind::positive)]);
	bool kept = true;
	std::set<uint32_t> went;
	for (const auto &[t, id, kind] : gate.started) {
		const CareRecord *r = medicine.record(id);
		if (kind == int(TripKind::clinic)) {
			went.insert(id);
		} else if (r != nullptr && kind != int(TripKind::back) && kind != int(TripKind::visit_back) &&
				kind != int(TripKind::clinic_back)) {
			kept = kept && !(t >= r->result && t < r->isolated_until);
		}
	}
	CHECK(kept);
	for (const CareRecord &r : medicine.records()) {
		CHECK(r.state != CareState::tested || went.count(r.id) == 1);
		CHECK(r.state != CareState::done || went.count(r.id) == 1);
	}
	for (size_t id = 0; id < population.persons(); ++id) {
		const uint32_t b = population.home[id];
		uint32_t best = 0;
		for (uint32_t c = 1; c < medicine.clinics(); ++c) {
			if (route_distance(net.endpoint_pos[b], net.endpoint_pos[medicine.clinic_building(c)]) <
					route_distance(net.endpoint_pos[b], net.endpoint_pos[medicine.clinic_building(best)])) {
				best = c;
			}
		}
		CHECK(medicine.clinic_of_building(b) == best);
	}
}

// Журнал больницы против переходов болезни и выездов: занято не больше коек, очередь по порядку, койка —
// в ближайшей больнице, где есть место, в больнице не ездят, один исход на человека и он не хуже прежнего.
void check_hospital(const Recorder &gate, const HospitalSim &hospital, const DiseaseSim &disease, const DiseaseParams &params,
		const Population &population, const RouteNetwork &net, double factor) {
	std::vector<std::tuple<uint32_t, int, uint32_t, uint32_t, uint32_t>> steps;  // граница, порядок, V, житель, больница
	std::map<uint32_t, uint32_t> need;
	std::array<uint32_t, size_t(HospitalEventKind::count)> kinds{};
	for (const HospitalEvent &e : hospital.log()) {
		++kinds[size_t(e.kind)];
		if (e.kind == HospitalEventKind::need) {
			need[e.id] = e.time;
		} else if (e.kind == HospitalEventKind::bed) {
			steps.emplace_back(e.time, 1, need[e.id], e.id, e.hospital);
		} else if (e.kind == HospitalEventKind::release || e.kind == HospitalEventKind::discharge || e.kind == HospitalEventKind::death) {
			steps.emplace_back((e.time / 60 + 1) * 60, 0, 0, e.id, e.hospital);
		}
	}
	for (size_t k = 0; k < kinds.size(); ++k) {
		CHECK(kinds[k] > 0 || k == size_t(HospitalEventKind::release));
	}
	std::sort(steps.begin(), steps.end());
	std::vector<uint32_t> free;
	uint64_t beds = 0;
	for (uint32_t h = 0; h < hospital.hospitals(); ++h) {
		free.push_back(hospital.beds(h));
		beds += hospital.beds(h);
	}
	CHECK(beds == hospital.total_beds() && beds > 0);
	bool nearest = true, ordered = true, full = false;
	std::pair<uint32_t, uint32_t> last{ 0, 0 };
	for (const auto &[t, taken, since, id, h] : steps) {
		if (!taken) {
			++free[h];
			continue;
		}
		ordered = ordered && last < std::make_pair(since, id);
		last = { since, id };
		const RoutePoint &home = net.endpoint_pos[population.home[id]];
		for (uint32_t other = 0; other < free.size(); ++other) {
			nearest = nearest && (free[other] == 0 || route_distance(home, net.endpoint_pos[hospital.building(h)]) <=
					route_distance(home, net.endpoint_pos[hospital.building(other)]));
		}
		nearest = nearest && free[h] > 0;
		--free[h];
		full = full || std::all_of(free.begin(), free.end(), [](uint32_t f) { return f == 0; });
	}
	CHECK(nearest && ordered && full);
	const uint64_t key = rng_stream_key(3, RngStream::course);
	std::map<uint32_t, StageRecord> outcome;
	bool allowed = true;
	uint32_t saved = 0;
	for (const StageRecord &r : disease.log()) {
		allowed = allowed && stage_transition_allowed(r.from, r.to);
		if (r.to == Stage::H) {
			CHECK(hospital.record(r.id)->admitted == r.time);
		} else if (r.from == Stage::V || r.from == Stage::H) {
			CHECK(outcome.insert({ r.id, r }).second);
			const BedRecord &b = *hospital.record(r.id);
			const uint64_t p = params.health[disease.health(r.id)].death;
			const uint32_t waited = r.from == Stage::H ? b.admitted - b.need : r.time - b.need;
			const uint64_t limit = treated_death(p, uint32_t(factor * 65536.0), waited, r.time - b.need);
			const uint32_t u = philox4x32_10({ { r.id, 6, 0, 0 } }, { { uint32_t(key), uint32_t(key >> 32) } }).c[0];
			CHECK((r.to == Stage::D) == (u < limit) && limit <= p);
			saved += r.to == Stage::R && u < p;
		}
	}
	CHECK(allowed && saved > 0);
	bool still = true;
	for (const auto *list : { &gate.started, &gate.skipped }) {
		for (const auto &[t, id, kind] : *list) {
			const BedRecord *b = hospital.record(id);
			still = still && (b == nullptr || t < b->admitted || (b->closed != kNoEvent && t > b->closed));
			still = still && (list == &gate.skipped || kind != int(TripKind::outbound) || !hospital.isolated(id, t));
		}
	}
	CHECK(still);
	std::printf("мини-город, больница: коек %llu, тяжёлых %u, поступили %u, выписаны %u, умерли %u, спасены %u\n",
			(unsigned long long)beds, kinds[size_t(HospitalEventKind::need)], kinds[size_t(HospitalEventKind::admit)],
			kinds[size_t(HospitalEventKind::discharge)], kinds[size_t(HospitalEventKind::death)], saved);
}

// Кто выехал и кто остался — по журналу переходов, независимо от stage_at.
void check_trips(const Recorder &gate, const IllnessTrips &trips, const DiseaseSim &disease, uint32_t n) {
	std::vector<std::vector<StageRecord>> history(n);
	for (const StageRecord &r : disease.log()) {
		history[r.id].push_back(r);
	}
	uint32_t kept[kStages] = {}, went_ill = 0;
	bool right = true;
	for (const auto *list : { &gate.started, &gate.skipped }) {
		const bool started = list == &gate.started;
		for (const auto &[t, id, kind] : *list) {
			Stage stage = Stage::S;
			for (const StageRecord &r : history[id]) {
				stage = r.time <= t ? r.to : stage;
			}
			const bool from_home = kind == int(TripKind::outbound) || kind == int(TripKind::visit);
			const bool stay = stage == Stage::D ||
					(from_home && (stage == Stage::V || (stage == Stage::Is && trips.stays_home(id))));
			right = right && started != stay;
			kept[int(stage)] += !started;
			went_ill += started && from_home && stage == Stage::Is;
		}
	}
	CHECK(right);
	CHECK(kept[int(Stage::Is)] > 0 && kept[int(Stage::V)] > 0 && kept[int(Stage::D)] > 0 && went_ill > 0);
}

CityOutcome run_city(mini_world::World &w, PathCache &cache, uint32_t days, unsigned threads, uint32_t step, double scale,
		bool with_disease, bool with_trips = false, const MedicineSettings *care = nullptr) {
	CityOutcome out;
	const uint32_t n = uint32_t(w.population.persons());
	MobilityOptions options;
	options.horizon = days * kDay;
	options.threads = threads;
	options.resident_chunk = options.cluster_chunk = 1;
	options.presence = PresenceGroups{ w.population.household.data(), w.population.household_first.data(),
		uint32_t(w.population.households()), w.places.person_group.data(), w.places.group_first.data(),
		w.places.group_members.data(), uint32_t(w.places.groups()) };
	MobilitySim mobility;
	CHECK(mobility.init(w.planner, cache, w.fleet, mini_world::kSeed, w.trips.pop, w.schedule, options).ok());
	DiseaseSettings s;
	const double base[kCourseDurations] = { 6, 6, 48, 48, 24, 48 };
	for (int d = 0; d < kCourseDurations; ++d) {
		s.durations_h[d].fill(base[d]);
		s.durations_h[d][10] *= 2.0;
	}
	for (Stage stage : { Stage::Ip, Stage::Ia, Stage::Is, Stage::V }) {
		s.infectiousness[int(stage)] = 1.0;
	}
	s.health = { { 0.8, 0.5, 0.1, 0.1 }, { 1.0, 0.6, 0.2, 0.2 }, { 1.2, 0.7, 0.4, 0.3 }, { 1.5, 0.8, 0.6, 0.5 } };
	DiseaseParams params;
	CHECK(make_disease_params(s, 3600, params).ok());
	std::vector<uint8_t> health;
	for (uint32_t id = 0; id < n; ++id) {
		health.push_back(decode_profile(w.population.profile[id]).health);
	}
	DiseaseOptions disease_options;
	disease_options.log_all = disease_options.keep_changes = true;
	disease_options.pool = &mobility.workers();
	DiseaseSim disease;
	CHECK(disease.init(params, 3, health.data(), n, disease_options).ok());
	TransmissionOptions transmission;
	transmission.rate_per_h = { { 0.05 * scale, 0.05 * scale, 0.5 * scale, 2.0 * scale } };
	transmission.log_all = true;
	TransmissionSim sim;
	if (with_disease) {
		CHECK(sim.init(mobility, disease, params, 3, mobility.workers(), transmission).ok());
		mobility.set_presence_observer(&sim);
		for (uint32_t id = 0; id < n; id += n / (with_trips ? 200 : 5)) {
			CHECK(sim.infect(id, true).ok());
		}
	}
	IllnessTrips trips;
	Recorder gate;
	if (with_trips) {
		CHECK(trips.init(disease, StayHomeSettings(), 3, w.population.profile.data(), n).ok());
		gate.trips = &trips;
		mobility.set_trip_gate(&gate);
	}
	MedicineSim medicine;
	if (care != nullptr) {
		std::vector<uint32_t> clinics;
		CHECK(clinics_from_city(w.city, w.net, clinics).ok());
		if (clinics.size() < 2) {
			clinics = { w.population.home[0], w.population.home[n - 1], w.population.home[n / 2] };
		}
		std::vector<HospitalSite> hospitals;
		CHECK(hospitals_from_city(w.city, w.net, hospitals).ok());
		if (hospitals.size() < 2) {
			hospitals = { { w.population.home[n / 3], 100 }, { w.population.home[n / 4], 250 } };
		}
		MedicineOptions medicine_options;
		medicine_options.log_all = true;
		CHECK(medicine.init(mobility, disease, trips, sim, *care, StayHomeSettings(), 3, w.population.profile.data(),
				w.population.home.data(), w.trips.car.data(), clinics, hospitals, medicine_options).ok());
		gate.trips = &medicine;
		mobility.set_presence_observer(&medicine);
	}
	bool conserved = true, held = true;
	uint32_t recovering = 0;
	for (uint32_t t = 3 * 3600; t <= days * kDay; t += 3 * 3600) {
		while (mobility.now() < t) {
			CHECK(mobility.advance_to(std::min(t, mobility.now() + step)).ok());
		}
		out.movement.push_back(mobility.state_hash());
		conserved = conserved && mobility.conserved();
		if (with_disease) {
			CHECK(disease.now() == t && disease.conserved() && sim.groups_consistent());
			out.epidemic.hashes.push_back(disease.state_hash());
		}
		if (care != nullptr) {
			conserved = conserved && medicine.conserved();
			// Изоляция держит дома и в секунду смены стадии, до которой расчёт ещё не дошёл.
			for (const CareRecord &r : medicine.records()) {
				const uint32_t change = disease.next_change(r.id);
				if (disease.stage(r.id) == Stage::V && r.isolated_until != 0 && change != kNoEvent && change >= r.result && change < r.isolated_until &&
						disease.stage_at(r.id, change) == Stage::R) {
					++recovering;
					held = held && medicine.decide(r.id, TripKind::outbound, change) == TripDecision::skip;
				}
			}
		}
	}
	CHECK(held && (care == nullptr || care->seek_care.behavior[0] == 0.0 || recovering > 0));
	CHECK(mobility.violation_count() == 0 && sim.stats().violations == 0);
	out.epidemic.infections = infections_of(sim);
	out.epidemic.transitions = transitions_of(disease);
	out.stats = sim.stats();
	CHECK(conserved);
	if (with_trips) {
		out.skipped = gate.skipped;
		CHECK(mobility.stats().skipped == gate.skipped.size());
		if (care == nullptr) {
			check_trips(gate, trips, disease, n);
		} else {
			CHECK(medicine.conserved());
			out.care = medicine.log();
			out.care_hash = medicine.state_hash();
			out.beds = medicine.hospital().log();
			if (threads == 1 && medicine.hospital().total_beds() > 0) {
				check_hospital(gate, medicine.hospital(), disease, params, w.population, w.net, care->hospital.death_factor);
			} else if (threads == 1) {
				check_care(gate, medicine, w.population, w.net);
			}
		}
	}
	return out;
}

void test_city(const std::string &fixture) {
	auto w = std::make_unique<mini_world::World>();
	PathCache cache;
	CrowdingReport report;
	const uint32_t days = 8;
	CHECK(mini_world::build_world(fixture, *w) && mini_world::plan_world(*w, cache, report, 0, days * kDay));
	if (g_failures > 0) {
		return;
	}
	const CityOutcome base = run_city(*w, cache, days, 1, kDay, 1.0, true);
	const auto &k = base.stats.infections;
	std::printf("мини-город: %zu жителей, заражений дома %llu, в коллективе %llu, на посещении %llu, в рейсе %llu\n",
			w->population.persons(), (unsigned long long)k[0], (unsigned long long)k[1], (unsigned long long)k[2],
			(unsigned long long)k[3]);
	CHECK(k[0] > 0 && k[1] > 0 && k[2] > 0 && k[3] > 0);
	for (const auto &mode : { std::pair<unsigned, uint32_t>{ 4, 300 }, { 8, 3601 }, { 3, 47 } }) {
		const CityOutcome other = run_city(*w, cache, days, mode.first, mode.second, 1.0, true);
		CHECK(other.epidemic.infections == base.epidemic.infections);
		CHECK(other.epidemic.transitions == base.epidemic.transitions);
		CHECK(other.epidemic.hashes == base.epidemic.hashes);
		CHECK(other.movement == base.movement);
	}
	CHECK(run_city(*w, cache, days, 2, kDay, 1.0, false).movement == base.movement);
	const CityOutcome careful = run_city(*w, cache, days, 1, kDay, 1.0, true, true);
	CHECK(careful.movement != base.movement);
	for (const auto &mode : { std::pair<unsigned, uint32_t>{ 4, 300 }, { 8, 3601 }, { 3, 47 } }) {
		const CityOutcome other = run_city(*w, cache, days, mode.first, mode.second, 1.0, true, true);
		CHECK(other.epidemic.infections == careful.epidemic.infections);
		CHECK(other.epidemic.transitions == careful.epidemic.transitions);
		CHECK(other.movement == careful.movement && other.skipped == careful.skipped);
	}
	const MedicineSettings medicine = city_medicine();
	const CityOutcome cared = run_city(*w, cache, days, 1, kDay, 1.0, true, true, &medicine);
	CHECK(cared.movement != careful.movement && !cared.care.empty());
	for (const auto &mode : { std::pair<unsigned, uint32_t>{ 4, 300 }, { 8, 3601 }, { 3, 47 } }) {
		const CityOutcome other = run_city(*w, cache, days, mode.first, mode.second, 1.0, true, true, &medicine);
		CHECK(other.epidemic.infections == cared.epidemic.infections);
		CHECK(other.movement == cared.movement && other.skipped == cared.skipped);
		CHECK(other.care_hash == cared.care_hash && other.care.size() == cared.care.size());
	}
	// Без коек — как без больниц: все тяжёлые ждут, болезнь идёт своим чередом.
	MedicineSettings beds = medicine;
	beds.has_hospitals = true;
	beds.hospital = { 0.0, 1.5, 0.25 };
	const CityOutcome full = run_city(*w, cache, days, 2, kDay, 1.0, true, true, &beds);
	CHECK(full.movement == cared.movement && full.epidemic.transitions == cared.epidemic.transitions && !full.beds.empty());
	beds.hospital.beds_per_1000 = 15.0;
	const CityOutcome treated = run_city(*w, cache, days, 1, kDay, 1.0, true, true, &beds);
	CHECK(treated.movement != cared.movement);
	for (const auto &mode : { std::pair<unsigned, uint32_t>{ 4, 300 }, { 8, 3601 }, { 3, 47 } }) {
		const CityOutcome other = run_city(*w, cache, days, mode.first, mode.second, 1.0, true, true, &beds);
		CHECK(other.epidemic.infections == treated.epidemic.infections);
		CHECK(other.epidemic.transitions == treated.epidemic.transitions);
		CHECK(other.movement == treated.movement && other.skipped == treated.skipped);
		CHECK(other.care_hash == treated.care_hash && other.beds.size() == treated.beds.size());
	}
	// Никто не обращается — ничего не меняется.
	MedicineSettings idle = medicine;
	idle.seek_care.behavior.fill(0.0);
	const CityOutcome unseen = run_city(*w, cache, days, 2, kDay, 1.0, true, true, &idle);
	CHECK(unseen.movement == careful.movement && unseen.care.empty() && unseen.epidemic.infections == careful.epidemic.infections);
	const CityOutcome none = run_city(*w, cache, days, 2, kDay, 0.0, true);
	CHECK(none.epidemic.infections.size() == none.stats.seeds && none.stats.seeds > 0);
	CHECK(none.movement == base.movement);
}

void test_medicine_rejects() {
	auto code = [](void (*change)(MedicineSettings &)) {
		MedicineSettings s = city_medicine();
		change(s);
		return check_medicine_settings(s, StayHomeSettings()).code;
	};
	const StatusCode bad = StatusCode::invalid_argument;
	CHECK(code([](MedicineSettings &) {}) == StatusCode::ok);
	CHECK(code([](MedicineSettings &s) { s.isolation.behavior[1] = 0.59; }) == bad);  // меньше stay_home
	CHECK(code([](MedicineSettings &s) { s.isolation.resources[3] = 0.9; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.seek_care.behavior[0] = 1.1; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.seek_delay_h[3] = 1.0; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.result_delay_h[0] = -1.0; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.test_sensitivity = std::nan(""); }) == bad);
	CHECK(code([](MedicineSettings &s) { s.clinic_open_h = 20; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.clinic_close_h = 25; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.arrive_early_min = 0; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.visit_min = 0; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.isolation_days = 367; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.hospital.death_factor = 2.0; }) == StatusCode::ok);  // больниц нет
	CHECK(code([](MedicineSettings &s) { s.has_hospitals = true; }) == StatusCode::ok);
	CHECK(code([](MedicineSettings &s) { s.has_hospitals = true; s.hospital.death_factor = 1.1; }) == bad);
	CHECK(code([](MedicineSettings &s) { s.has_hospitals = true; s.hospital.beds_per_1000 = std::nan(""); }) == bad);
	CHECK(code([](MedicineSettings &s) { s.has_hospitals = true; s.hospital.transfer_h = -1.0; }) == bad);
}

void test_beds() {
	using Beds = std::vector<uint32_t>;
	const Beds uneven = { 3, 2, 5 }, equal = { 2, 1 }, gap = { 1, 0, 1 }, none = { 0 };
	CHECK(share_beds(10, { { 0, 1 }, { 0, 1 }, { 0, 2 } }) == uneven);
	CHECK(share_beds(3, { { 0, 0 }, { 0, 0 } }) == equal);
	CHECK(share_beds(2, { { 0, 5 }, { 0, 0 }, { 0, 5 } }) == gap);
	CHECK(share_beds(0, { { 0, 7 } }) == none);
	// Пример «Одна койка, двое тяжёлых» из docs/medicine.md.
	const auto risk = [](uint32_t waited_h) {
		return double(treated_death(uint64_t(0.4 * 4294967296.0), 16384, waited_h * 3600, 360000)) / 4294967296.0;
	};
	CHECK(std::abs(risk(0) - 0.1) < 1e-4 && std::abs(risk(40) - 0.22) < 1e-4 && std::abs(risk(100) - 0.4) < 1e-4);
}

void test_rejects() {
	Case c;
	make_case(1, 40, 1, c);
	WorkerPool pool(1);
	DiseaseOptions disease_options;
	disease_options.pool = &pool;
	disease_options.keep_changes = true;
	DiseaseSim disease;
	CHECK(disease.init(c.params, 1, c.health.data(), c.health.size(), disease_options).ok());
	auto code = [&](void (*change)(TransmissionOptions &)) {
		TransmissionOptions options;
		change(options);
		TransmissionSim sim;
		return sim.init(c.town, disease, c.params, 1, pool, options).code;
	};
	CHECK(code([](TransmissionOptions &) {}) == StatusCode::ok);
	CHECK(code([](TransmissionOptions &o) { o.rate_per_h[1] = -0.1; }) == StatusCode::invalid_argument);
	CHECK(code([](TransmissionOptions &o) { o.rate_per_h[0] = 11.0; }) == StatusCode::invalid_argument);
	CHECK(code([](TransmissionOptions &o) { o.sweep_s = 90; }) == StatusCode::invalid_argument);
	CHECK(code([](TransmissionOptions &o) { o.sweep_s = 7200; }) == StatusCode::invalid_argument);  // дольше латентного
	TransmissionSim sim;
	CHECK(sim.on_window(0, 60, {}).code == StatusCode::invalid_state);
	CHECK(sim.init(c.town, disease, c.params, 1, pool, TransmissionOptions()).ok());
	CHECK(sim.on_window(60, 120, {}).code == StatusCode::invalid_state);
	CHECK(sim.infect(0, true).ok());
	CHECK(sim.infect(0, true).code == StatusCode::invalid_state);
}

} // namespace

int main(int argc, char **argv) {
	if (argc != 3) {
		std::fprintf(stderr, "Запуск: mesim_transmission_tests <каталог tests/scenarios> <каталог tests/fixtures/sim_mini>\n");
		return 2;
	}
	test_rejects();
	test_stay_home_share();
	for (uint32_t seed : { 1u, 2u, 3u }) {
		test_random(seed, false);
		test_random(seed, true);
	}
	for (const char *name : { "epidemic_mini", "epidemic_long", "clinic_mini", "clinic_early", "hospital_mini", "hospital_early", "measures_mini",
				 "measures_clinic", "cordon_mini" }) {
		test_scene(argv[1], name, 1, kDay, 128);
		test_scene(argv[1], name, 4, 1801, 1);
		test_scene(argv[1], name, 8, 37, 1);
	}
	test_medicine_rejects();
	test_beds();
	test_city(argv[2]);
	if (g_failures > 0) {
		std::fprintf(stderr, "Провалено проверок: %d из %d\n", g_failures, g_checks);
		return 1;
	}
	std::printf("OK: %d проверок заражения пройдено\n", g_checks);
	return 0;
}
