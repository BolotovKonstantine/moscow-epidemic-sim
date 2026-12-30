// Тесты указов ядра (#141, docs/measures.md): на сценах tests/scenarios/measures_* журнал указов, бюджет,
// соблюдение по конкретным ID и оценки совпадают с эталоном при любом числе потоков и порциях времени;
// на случайных жителях — вступление в свою секунду, монотонная усталость и отказы.
// Запуск: mesim_measures_tests <каталог tests/scenarios>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "mesim/measures.h"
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
constexpr uint32_t kHour = 3600;

// Часы вызывают меры так же, как сессия: команды границы, затем begin.
struct Model {
	MeasuresSim &sim;
	std::vector<std::vector<uint32_t>> who;  // состав при каждом изменении

	void apply_command(const Command &c) { sim.apply_command(c); }
	Status run_interval(int64_t begin, int64_t) {
		sim.begin(uint32_t(begin));
		while (who.size() < sim.changes().size()) {
			std::vector<uint32_t> ids;
			for (uint32_t id = 0; id < 4096; ++id) {
				if (sim.complies(sim.changes()[who.size()].measure, id)) {
					ids.push_back(id);
				}
			}
			who.push_back(ids);
		}
		return Status::success();
	}
};

Command command(uint32_t t, uint32_t kind, Measure m, uint8_t places = 0) {
	return { int64_t(t), kind, uint32_t(m), int64_t(places) };
}

Measure measure_of(const std::string &name) {
	return name == "masks" ? Measure::masks : Measure::remote;
}

uint8_t places_of(const json::Value *names) {
	uint8_t places = 0;
	for (size_t i = 0; names != nullptr && i < names->items.size(); ++i) {
		const std::string &n = names->items[i].string;
		places |= n == "collective" ? kMaskCollective : n == "visit" ? kMaskVisit : kMaskRide;
	}
	return places;
}

template <size_t N>
void fill(const json::Value *v, std::array<double, N> &out) {
	CHECK(v != nullptr && v->items.size() == N);
	for (size_t i = 0; v != nullptr && i < std::min(N, v->items.size()); ++i) {
		out[i] = dnum(&v->items[i]);
	}
}

MeasureSettings scene_measures(const json::Value &v) {
	MeasureSettings s;
	fill(v.get("compliance"), s.compliance);
	fill(v.get("masks")->get("capability"), s.mask_capability);
	fill(v.get("remote")->get("eligible"), s.remote_eligible);
	s.grace_days = uint32_t(inum(v.get("fatigue")->get("grace_days")));
	s.fatigue_per_day = dnum(v.get("fatigue")->get("per_day"));
	s.fatigue_floor = dnum(v.get("fatigue")->get("floor"));
	s.mask_source = dnum(v.get("masks")->get("source_factor"));
	s.mask_receiver = dnum(v.get("masks")->get("receiver_factor"));
	s.budget_start = dnum(v.get("budget")->get("start"));
	s.budget_income = dnum(v.get("budget")->get("income"));
	for (const char *name : { "masks", "remote" }) {
		const size_t m = size_t(measure_of(name));
		s.prepare_h[m] = uint32_t(inum(v.get(name)->get("prepare_h")));
		s.price[m] = { dnum(&v.get("budget")->get(name)->items[0]), dnum(&v.get("budget")->get(name)->items[1]) };
	}
	s.estimate_sample = uint32_t(inum(v.get("estimate_sample")));
	return s;
}

void test_scene(const std::string &root, const std::string &name, unsigned threads, uint32_t portion) {
	json::Value scene, expected;
	CHECK(scene_test::read_json(root + "/" + name + "/scene.json", scene));
	CHECK(scene_test::read_json(root + "/" + name + "/expected.json", expected));
	if (g_failures > 0) {
		return;
	}
	const json::Value &m = *scene.get("measures");
	std::vector<uint16_t> profile;
	for (size_t id = 0; id < scene.get("behavior")->items.size(); ++id) {
		ProfileCodes codes{};
		codes.behavior = uint8_t(inum(&scene.get("behavior")->items[id]));
		codes.socio = uint8_t(inum(&scene.get("resources")->items[id]));
		profile.push_back(encode_profile(codes));
	}
	std::vector<uint8_t> worker(profile.size(), 0);
	for (const json::Value &id : m.get("remote")->get("workers")->items) {
		worker[size_t(inum(&id))] = 1;
	}
	WorkerPool pool(threads);
	MeasuresSim sim;
	CHECK(sim.init(scene_measures(m), uint64_t(inum(scene.get("seed"))), profile.data(), worker.data(), profile.size(),
			kDefaultIntervalS, pool).ok());
	SimClock clock;
	CHECK(clock.init(ClockConfig(), 0).ok());
	for (const json::Value &d : m.get("decrees")->items) {
		const Command c = command(uint32_t(inum(d.get("time_s"))), d.get("action")->string == "issue" ? kCommandDecree : kCommandRepeal,
				measure_of(d.get("measure")->string), places_of(d.get("places")));
		int64_t applied = 0;
		CHECK(MeasuresSim::check_command(c).ok() && clock.submit(c, applied).ok() && applied == c.time);
	}
	Model model{ sim, {} };
	const int64_t end = inum(scene.get("days")) * kDay;
	while (clock.now() < end) {
		CHECK(clock.advance_to(std::min(end, clock.now() + portion), model).ok());
	}

	const auto &log = expected.get("decrees")->items;
	CHECK(log.size() == sim.log().size());
	for (size_t i = 0; i < std::min(log.size(), sim.log().size()); ++i) {
		const DecreeRecord &r = sim.log()[i];
		const auto &e = log[i].items;
		CHECK(inum(&e[0]) == r.time && e[1].string == decree_event_name(r.event) && inum(&e[2]) == r.index &&
				measure_of(e[3].string) == r.measure && inum(&e[4]) == r.money);
	}
	const auto &budget = expected.get("budget")->items;
	CHECK(budget.size() == sim.budget().size());
	for (size_t i = 0; i < std::min(budget.size(), sim.budget().size()); ++i) {
		const BudgetDay &b = sim.budget()[i];
		const auto &e = budget[i].items;
		CHECK(inum(&e[0]) == b.time && inum(&e[1]) == b.income && inum(&e[2]) == b.spent && inum(&e[3]) == b.left);
	}
	const auto &estimates = expected.get("estimates")->items;
	CHECK(estimates.size() == sim.estimates().size() && !estimates.empty());
	for (size_t i = 0; i < std::min(estimates.size(), sim.estimates().size()); ++i) {
		const ComplianceEstimate &x = sim.estimates()[i];
		const auto &e = estimates[i].items;
		CHECK(inum(&e[0]) == x.time && measure_of(e[1].string) == x.measure && inum(&e[2]) == x.yes && inum(&e[3]) == x.asked);
	}
	const auto &changes = expected.get("compliance")->items;
	CHECK(changes.size() == sim.changes().size() && model.who.size() == changes.size());
	for (size_t i = 0; i < std::min(changes.size(), sim.changes().size()); ++i) {
		const ComplianceChange &x = sim.changes()[i];
		const auto &e = changes[i].items;
		std::vector<uint32_t> ids;
		for (const json::Value &id : e[3].items) {
			ids.push_back(uint32_t(inum(&id)));
		}
		CHECK(inum(&e[0]) == x.time && measure_of(e[1].string) == x.measure && places_of(&e[2]) == x.places);
		CHECK(ids == model.who[i] && ids.size() == x.persons);
	}
	std::printf("%s: потоков %u, порция %u с, событий %zu, изменений %zu\n", name.c_str(), threads, portion, log.size(), changes.size());
}

MeasureSettings settings() {
	MeasureSettings s;
	s.compliance = { 0.3, 0.6, 0.85, 0.95 };
	s.mask_capability = { 0.8, 0.9, 1.0, 1.0 };
	s.remote_eligible = { 0.1, 0.3, 0.5, 0.6 };
	s.grace_days = 14;
	s.fatigue_per_day = 0.01;
	s.fatigue_floor = 0.5;
	s.mask_source = 0.5;
	s.mask_receiver = 0.7;
	s.prepare_h = { 24, 48 };
	s.budget_start = 60.0;
	s.budget_income = 0.2;
	s.price[0] = { 2.0, 0.3 };
	s.price[1] = { 5.0, 0.5 };
	s.estimate_sample = 1000;
	return s;
}

struct Town {
	std::vector<uint16_t> profile;
	std::vector<uint8_t> worker;
	explicit Town(uint32_t persons) {
		for (uint32_t id = 0; id < persons; ++id) {
			ProfileCodes codes{};
			codes.behavior = uint8_t(id % 4);
			codes.socio = uint8_t(id / 4 % 4);
			profile.push_back(encode_profile(codes));
			worker.push_back(id % 2);
		}
	}
};

// Доли соблюдающих по профилям, секунда вступления и усталость на 200 000 жителей.
void test_shares() {
	const uint32_t n = 200000;
	const Town town(n);
	std::vector<uint64_t> hashes;
	for (const unsigned threads : { 1u, 3u, 8u }) {
		WorkerPool pool(threads);
		MeasuresSim sim;
		CHECK(sim.init(settings(), 11, town.profile.data(), town.worker.data(), n, 300, pool).ok());
		CHECK(sim.state_hash() == 0);
		sim.begin(0);
		CHECK(sim.state_hash() == 0 && sim.complying(Measure::masks) == 0);
		uint32_t before = 0;
		bool only_leave = true;
		std::vector<uint64_t> last;
		for (uint32_t t = 300; t <= 90 * kDay; t += 300) {
			if (t == 9 * kHour) {
				sim.apply_command(command(t, kCommandDecree, Measure::masks, kMaskPlaces));
				sim.apply_command(command(t, kCommandDecree, Measure::remote));
			}
			sim.begin(t);
			if (t == 33 * kHour - 300) {
				CHECK(sim.in_force(Measure::masks) == nullptr && sim.preparing(Measure::masks)->from == 33 * kHour);
			}
			if (t == 33 * kHour) {
				CHECK(sim.in_force(Measure::masks) != nullptr && sim.preparing(Measure::masks) == nullptr);
				before = sim.complying(Measure::masks);
				// Среднее по 16 профилям: 0,675 × 0,925.
				CHECK(before > n * 0.62 && before < n * 0.63);
			}
			if (t == 3 * kDay) {
				CHECK(sim.in_force(Measure::remote) != nullptr);
				// Половина жителей работает; нечётные ID — поведение 1 и 3: 0,775 × 0,375.
				CHECK(sim.complying(Measure::remote) > n * 0.1433 && sim.complying(Measure::remote) < n * 0.1473);
			}
			if (t % kDay == 0 && t >= 2 * kDay && t <= 80 * kDay) {
				std::vector<uint64_t> now(n / 64 + 1, 0);
				for (uint32_t id = 0; id < n; ++id) {
					now[id >> 6] |= uint64_t(sim.complies(Measure::masks, id)) << (id & 63);
				}
				for (size_t w = 0; w < last.size(); ++w) {
					only_leave = only_leave && (now[w] & ~last[w]) == 0;
				}
				last.swap(now);
			}
			if (t == 15 * kDay) {
				CHECK(sim.complying(Measure::masks) == before && sim.fatigue(Measure::masks) == kFatigueFull);
			}
		}
		CHECK(only_leave);
		// Деньги кончаются раньше 90 суток: удалённая работа издана последней и снимается первой.
		CHECK(sim.log().back().event == DecreeEvent::no_money && sim.money() >= 0);
		CHECK(std::none_of(sim.budget().begin(), sim.budget().end(), [](const BudgetDay &b) { return b.left < 0; }));
		const ComplianceEstimate &e = sim.estimates().front();
		CHECK(e.measure == Measure::masks && e.asked == 1000 && e.yes > 560 && e.yes < 690);
		hashes.push_back(sim.state_hash());
	}
	CHECK(hashes[0] != 0 && hashes[0] == hashes[1] && hashes[0] == hashes[2]);
}

void test_rejects() {
	const Town town(100);
	WorkerPool pool(1);
	MeasuresSim sim;
	auto code = [&](auto &&change) {
		MeasureSettings s = settings();
		change(s);
		return sim.init(s, 1, town.profile.data(), town.worker.data(), 100, 300, pool).code;
	};
	CHECK(code([](MeasureSettings &) {}) == StatusCode::ok && sim.active());
	CHECK(code([](MeasureSettings &s) { s.compliance[1] = 1.1; }) == StatusCode::invalid_argument && !sim.active());
	CHECK(code([](MeasureSettings &s) { s.mask_source = -0.1; }) == StatusCode::invalid_argument);
	CHECK(code([](MeasureSettings &s) { s.budget_income = -1.0; }) == StatusCode::invalid_argument);
	CHECK(code([](MeasureSettings &s) { s.price[1].daily = 1.0e9; }) == StatusCode::invalid_argument);
	CHECK(code([](MeasureSettings &s) { s.prepare_h[0] = 721; }) == StatusCode::invalid_argument);
	CHECK(sim.init(settings(), 1, town.profile.data(), town.worker.data(), 100, 7000, pool).code == StatusCode::invalid_argument);
	CHECK(MeasuresSim::check_command(command(0, kCommandDecree, Measure::masks, kMaskRide)).ok());
	CHECK(MeasuresSim::check_command(command(0, kCommandDecree, Measure::remote)).ok());
	CHECK(MeasuresSim::check_command(command(0, kCommandRepeal, Measure::masks)).ok());
	CHECK(!MeasuresSim::check_command(command(0, kCommandDecree, Measure::masks)).ok());
	CHECK(!MeasuresSim::check_command(command(0, kCommandDecree, Measure::masks, 8)).ok());
	CHECK(!MeasuresSim::check_command(command(0, kCommandDecree, Measure::remote, 1)).ok());
	CHECK(!MeasuresSim::check_command(command(0, kCommandDecree, Measure::count)).ok());
	CHECK(!MeasuresSim::check_command(command(0, 77, Measure::masks)).ok());
	// При интервале 45 минут час подготовки не попадает на границу: указ вступает на следующей.
	MeasureSettings s = settings();
	s.prepare_h[0] = 1;
	CHECK(sim.init(s, 1, town.profile.data(), town.worker.data(), 100, 2700, pool).ok());
	sim.apply_command(command(2700, kCommandDecree, Measure::masks, kMaskRide));
	CHECK(sim.preparing(Measure::masks)->from == 8100);
}

} // namespace

int main(int argc, char **argv) {
	if (argc != 2) {
		std::fprintf(stderr, "Запуск: mesim_measures_tests <каталог tests/scenarios>\n");
		return 2;
	}
	test_rejects();
	test_shares();
	for (const char *name : { "measures_mini", "measures_clinic" }) {
		test_scene(argv[1], name, 1, 24 * kDay);
		test_scene(argv[1], name, 4, 300);
		test_scene(argv[1], name, 8, 7 * 300);
	}
	if (g_failures > 0) {
		std::fprintf(stderr, "Провалено проверок: %d из %d\n", g_failures, g_checks);
		return 1;
	}
	std::printf("OK: %d проверок мер пройдено\n", g_checks);
	return 0;
}
