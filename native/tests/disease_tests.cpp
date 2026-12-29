// Тесты состояний болезни ядра (#112): целочисленный порог риска, отказы параметров, доли веток и
// длительности течения, разрешённые переходы, сохранение населения, независимость от числа потоков и
// порций времени. На сцене tests/scenarios/infection_mini ядро получает заражения эталона #111 и
// обязано повторить его переходы и контрольные состояния.
// Запуск: mesim_disease_tests <каталог tests/scenarios>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

#include "mesim/disease.h"
#include "mesim/event_queue.h"
#include "mesim/rng.h"
#include "disease_scene.h"
#include "scene_loader.h"

using namespace mesim;
using scene_test::inum;
using scene_test::scene_settings;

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

constexpr uint32_t kHour = 3600;

DiseaseSettings sample_settings() {
	DiseaseSettings s;
	const double base[kCourseDurations] = { 24, 12, 72, 72, 48, 96 };
	for (int d = 0; d < kCourseDurations; ++d) {
		for (int i = 0; i < kDurationQuantiles; ++i) {
			s.durations_h[d][i] = base[d] * (1.0 + 0.1 * i);
		}
	}
	s.infectiousness[int(Stage::Ip)] = 1.0;
	s.infectiousness[int(Stage::Ia)] = 0.5;
	s.infectiousness[int(Stage::Is)] = 1.0;
	s.infectiousness[int(Stage::V)] = 0.75;
	s.health = { { 1.0, 0.6, 0.4, 0.3 }, { 1.5, 0.9, 0.8, 0.5 } };
	return s;
}

void test_risk_limit() {
	for (uint32_t r : { 0u, 1u, 2u, 12345u, 0x3FFFFFFFu, 0x40000000u, 0x7FFFFFFFu, 0x80000000u, 0xDEADBEEFu, 0xFFFFFFF0u }) {
		const double exact = -std::log((double(r) + 1.0) / 4294967296.0) * 67108864.0;
		CHECK(std::abs(double(infection_risk_limit(r)) - exact) <= 16.0);
	}
	CHECK(infection_risk_limit(0xFFFFFFFFu) == 1);
	// Точные значения эталона на GDScript.
	CHECK(infection_risk_limit(0u) == 1488522240u);
	CHECK(infection_risk_limit(1u) == 1442005920u);
	CHECK(infection_risk_limit(2u) == 1414795617u);
	CHECK(infection_risk_limit(12345u) == 856283765u);
}

void test_rejects() {
	DiseaseParams out;
	CHECK(make_disease_params(sample_settings(), kHour, out).ok());
	CHECK(out.health_count == 2 && out.health[1].susceptibility == 1536);
	auto rejected = [](void (*change)(DiseaseSettings &)) {
		DiseaseSettings s = sample_settings();
		change(s);
		DiseaseParams p;
		const Status status = make_disease_params(s, kHour, p);
		return status.code == StatusCode::invalid_argument && !status.message.empty() && p.health_count == 0;
	};
	CHECK(rejected([](DiseaseSettings &s) { s.health.clear(); }));
	CHECK(rejected([](DiseaseSettings &s) { s.health.resize(17); }));
	CHECK(rejected([](DiseaseSettings &s) { s.health[0].p_death = 1.5; }));
	CHECK(rejected([](DiseaseSettings &s) { s.health[0].p_severe = std::nan(""); }));
	CHECK(rejected([](DiseaseSettings &s) { s.health[1].susceptibility = -1.0; }));
	CHECK(rejected([](DiseaseSettings &s) { s.infectiousness[int(Stage::E)] = 0.1; }));
	CHECK(rejected([](DiseaseSettings &s) { s.infectiousness[int(Stage::Ip)] = 5.0; }));
	CHECK(rejected([](DiseaseSettings &s) { s.durations_h[5][10] = 1.0; }));
	CHECK(rejected([](DiseaseSettings &s) { s.durations_h[2][0] = 0.0; }));
	CHECK(rejected([](DiseaseSettings &s) { s.durations_h[0][0] = 0.5; }));

	const uint8_t health[3] = { 0, 1, 2 };
	DiseaseSim sim;
	CHECK(sim.init(out, 1, health, 3, {}).code == StatusCode::invalid_argument);
	CHECK(sim.init(out, 1, health, 2, {}).ok());
	CHECK(sim.infect(2, 0).code == StatusCode::invalid_argument);
	CHECK(sim.infect(0, 1).code == StatusCode::invalid_argument);  // позже текущего времени
	CHECK(sim.infect(0, 0).ok());
	CHECK(sim.infect(0, 0).code == StatusCode::invalid_state);  // второй раз
	CHECK(sim.advance_to(30 * kSecondsPerDay).ok());
	CHECK(sim.advance_to(0).code == StatusCode::invalid_argument);
	CHECK(sim.infect(1, 0).code == StatusCode::invalid_state);  // латентный период давно прошёл
	CHECK(sim.stage(1) == Stage::S && sim.counts()[int(Stage::S)] == 1 && sim.conserved());
}

struct Outcome {
	std::vector<StageRecord> log;
	std::vector<uint64_t> hashes;
};

// Много жителей заражаются в разное время; порции и потоки задаёт вызывающий.
Outcome run_many(uint32_t persons, unsigned threads, const std::vector<uint32_t> &chunks) {
	DiseaseParams params;
	CHECK(make_disease_params(sample_settings(), kHour, params).ok());
	std::vector<uint8_t> health(persons);
	std::vector<std::pair<uint32_t, uint32_t>> cases;  // (время, житель)
	for (uint32_t id = 0; id < persons; ++id) {
		health[id] = id % 4 == 0;
		if (id % 10 != 9) {
			cases.push_back({ (id * 7919u) % (10 * kSecondsPerDay), id });
		}
	}
	std::sort(cases.begin(), cases.end());
	DiseaseOptions options;
	options.threads = threads;
	options.log_all = true;
	DiseaseSim sim;
	CHECK(sim.init(params, 42, health.data(), persons, options).ok());
	Outcome out;
	size_t next_case = 0, chunk = 0;
	const uint32_t end = 40 * kSecondsPerDay;
	while (sim.now() < end) {
		// Заражения обнаруживаются на границе часа, как при проверке порога в #113.
		const uint32_t hour = (sim.now() / kHour + 1) * kHour;
		const uint32_t to = chunks.empty() ? hour : std::min(hour, sim.now() + chunks[chunk++ % chunks.size()]);
		CHECK(sim.advance_to(to).ok());
		if (to == hour) {
			for (; next_case < cases.size() && cases[next_case].first <= to; ++next_case) {
				CHECK(sim.infect(cases[next_case].second, cases[next_case].first).ok());
			}
			if (to % (5 * kSecondsPerDay) == 0) {
				out.hashes.push_back(sim.state_hash());
				CHECK(sim.conserved());
			}
		}
	}
	const auto &n = sim.counts();
	CHECK(n[int(Stage::S)] == persons / 10 && n[int(Stage::H)] == 0);
	CHECK(n[int(Stage::S)] + n[int(Stage::R)] + n[int(Stage::D)] == persons);
	out.log = sim.log();
	CHECK(out.log.size() == sim.transitions());
	return out;
}

bool near_share(uint64_t hits, uint64_t total, double p) {
	return total > 0 && std::abs(double(hits) / double(total) - p) <= 4.0 * std::sqrt(p * (1.0 - p) / double(total));
}

void test_course_and_independence() {
	const Outcome base = run_many(20000, 1, {});
	uint64_t into[2][kStages] = {};
	std::vector<uint32_t> since(20000);
	bool allowed = true, ranges = true;
	const double low[kCourseDurations] = { 24, 12, 72, 72, 48, 96 };
	for (const StageRecord &r : base.log) {
		allowed = allowed && stage_transition_allowed(r.from, r.to);
		++into[r.id % 4 == 0][int(r.to)];
		if (r.from != Stage::S) {
			const int d = r.from == Stage::E ? 0 : r.from == Stage::Ip ? 1 : r.from == Stage::Ia ? 2 :
					r.from == Stage::V ? 5 : r.to == Stage::V ? 4 : 3;
			const double hours = double(r.time - since[r.id]) / kHour;
			ranges = ranges && hours >= low[d] && hours <= low[d] * 2.0 + 0.001;
		}
		since[r.id] = r.time;
	}
	CHECK(allowed);
	CHECK(ranges);
	const DiseaseSettings s = sample_settings();
	for (int h = 0; h < 2; ++h) {
		CHECK(near_share(into[h][int(Stage::Is)], into[h][int(Stage::Ip)], s.health[h].p_symptomatic));
		CHECK(near_share(into[h][int(Stage::V)], into[h][int(Stage::Is)], s.health[h].p_severe));
		CHECK(near_share(into[h][int(Stage::D)], into[h][int(Stage::V)], s.health[h].p_death));
	}

	auto same = [&base](const Outcome &o) {
		return o.hashes == base.hashes && o.log.size() == base.log.size() &&
				std::equal(o.log.begin(), o.log.end(), base.log.begin(), [](const StageRecord &a, const StageRecord &b) {
					return a.time == b.time && a.id == b.id && a.from == b.from && a.to == b.to;
				});
	};
	CHECK(same(run_many(20000, 3, {})));
	CHECK(same(run_many(20000, 8, { 300 })));
	CHECK(same(run_many(20000, 4, { 7, 61, 1799 })));
}

// Все заразились сразу и болеют одинаково долго: десятки тысяч переходов в одну минуту, поэтому
// порции действительно расходятся по потокам.
uint64_t run_burst(unsigned threads) {
	DiseaseSettings s = sample_settings();
	for (auto &q : s.durations_h) {
		q.fill(q[0]);
	}
	DiseaseParams params;
	CHECK(make_disease_params(s, kHour, params).ok());
	const uint32_t persons = 50000;
	std::vector<uint8_t> health(persons, 0);
	DiseaseOptions options;
	options.threads = threads;
	options.log_all = true;
	DiseaseSim sim;
	CHECK(sim.init(params, 7, health.data(), persons, options).ok());
	for (uint32_t id = 0; id < persons; ++id) {
		CHECK(sim.infect(id, 0).ok());
	}
	uint64_t hash = 0;
	for (uint32_t day = 1; day <= 12; ++day) {
		CHECK(sim.advance_to(day * kSecondsPerDay).ok());
		hash = hash * 31 + sim.state_hash();
		CHECK(sim.conserved());
	}
	CHECK(sim.counts()[int(Stage::R)] + sim.counts()[int(Stage::D)] == persons);
	CHECK(sim.log().size() == sim.transitions());
	return hash;
}

// Больница (#117): переход — в момент поступления, время исхода прежнее, лечение никому не вредит, а
// stage_at и course сходятся с журналом. При доле риска 1 исходы те же, при 0 умирают только ждавшие.
void test_hospital() {
	DiseaseParams params;
	CHECK(make_disease_params(sample_settings(), kHour, params).ok());
	const uint32_t n = 4000, end = 30 * 24 * kHour;
	const std::vector<uint8_t> health(n, 1);
	DiseaseOptions options;
	options.log_all = options.keep_changes = true;
	options.threads = 3;
	std::map<uint32_t, StageRecord> outcomes[4];  // без больницы и с долей риска 1; 0,3; 0
	const uint32_t factors[4] = { 0, 65536, 19661, 0 };
	for (int k = 0; k < 4; ++k) {
		DiseaseSim sim;
		CHECK(sim.init(params, 5, health.data(), n, options).ok());
		for (uint32_t id = 0; id < n; ++id) {
			CHECK(sim.infect(id, 0).ok());
		}
		CHECK(sim.admit(0, 0, 0).code == StatusCode::invalid_argument);  // onset не раньше now()
		std::map<uint32_t, uint32_t> due, admitted;  // житель → когда
		std::map<uint32_t, uint32_t> onset;
		std::map<uint32_t, Stage> forecast;  // исход по stage_at сразу после назначения поступления
		bool right = true;
		for (uint32_t t = 600; t <= end; t += 600) {
			CHECK(sim.advance_to(t).ok());
			for (const StageRecord &c : sim.changes()) {
				right = right && (c.to != Stage::H || (admitted.at(c.id) == c.time && c.time == t - 600));
				if (c.to == Stage::V && k > 0) {
					onset[c.id] = c.time;
					due[c.id] = t + c.id % 50 * kHour / 2;
				}
			}
			for (auto it = due.begin(); it != due.end();) {
				const uint32_t id = it->first;
				if (it->second > t) {
					++it;
					continue;
				}
				if (sim.stage(id) == Stage::V && sim.next_change(id) > t) {
					const uint32_t next = sim.next_change(id);
					CHECK(sim.admit(id, onset[id], factors[k]).ok() && sim.next_change(id) == next && sim.stage(id) == Stage::V);
					CHECK(sim.admit(id, onset[id], factors[k]).code == StatusCode::invalid_state);
					right = right && sim.stage_at(id, t) == Stage::H && sim.stage_at(id, next - 1) == Stage::H;
					forecast[id] = sim.stage_at(id, next);
					admitted[id] = t;
				} else {
					CHECK(sim.admit(id, onset[id], factors[k]).code == StatusCode::invalid_state);
				}
				it = due.erase(it);
			}
			right = right && sim.conserved();
		}
		std::vector<DiseaseDay> days(end / kSecondsPerDay + 1);  // ряд по суткам — тот же журнал
		for (const StageRecord &r : sim.log()) {
			++days[r.time / kSecondsPerDay].entered[int(r.to)];
			++days[r.time / kSecondsPerDay].left[int(r.from)];
		}
		const std::vector<DiseaseDay> got = sim.days();
		right = right && got.size() == days.size();
		for (size_t d = 0; right && d < days.size(); ++d) {
			right = got[d].entered == days[d].entered && got[d].left == days[d].left;
		}
		CHECK(right && sim.pending_admissions() == 0 && (k == 0) == admitted.empty());
		std::vector<std::vector<StageRecord>> logs(n);
		for (const StageRecord &r : sim.log()) {
			right = right && stage_transition_allowed(r.from, r.to);
			logs[r.id].push_back(r);
			if (r.from == Stage::H || (r.from == Stage::V && r.to != Stage::H)) {
				right = right && outcomes[k].insert({ r.id, r }).second;
				right = right && (r.from != Stage::H || forecast.at(r.id) == r.to);
			}
		}
		for (uint32_t id = 0; id < n; ++id) {
			const std::vector<StageRecord> course = sim.course(id, 0, false);
			right = right && course.size() == logs[id].size();
			for (size_t i = 0; right && i < course.size(); ++i) {
				right = course[i].time == logs[id][i].time && course[i].to == logs[id][i].to;
			}
		}
		CHECK(right);
	}
	uint32_t deaths[4] = {}, waited = 0;
	bool same_time = true, no_harm = true, equal = true;
	for (const auto &[id, plain] : outcomes[0]) {
		for (int k = 0; k < 4; ++k) {
			const StageRecord &r = outcomes[k].at(id);
			deaths[k] += r.to == Stage::D;
			same_time = same_time && r.time == plain.time;
			no_harm = no_harm && (r.to == Stage::R || plain.to == Stage::D);
		}
		equal = equal && outcomes[1].at(id).to == plain.to;
		waited += outcomes[3].at(id).to == Stage::D;
	}
	CHECK(outcomes[0].size() > 1000 && outcomes[0].size() == outcomes[3].size() && same_time && no_harm && equal);
	CHECK(deaths[0] == deaths[1] && deaths[1] > deaths[2] && deaths[2] > deaths[3] && waited > 0);
	std::printf("больница: тяжёлых %zu, умерли без помощи %u, при доле риска 0,3 — %u, при 0 — %u\n", outcomes[0].size(), deaths[0],
			deaths[2], deaths[3]);
}

void test_scene(const std::string &dir, unsigned threads, uint32_t chunk) {
	json::Value scene, expected;
	if (!scene_test::read_json(dir + "/infection_mini/scene.json", scene) ||
			!scene_test::read_json(dir + "/infection_mini/expected.json", expected)) {
		CHECK(false);
		return;
	}
	DiseaseParams params;
	CHECK(make_disease_params(scene_settings(scene), uint32_t(inum(scene.get("sweep_s"))), params).ok());
	std::vector<uint8_t> health;
	for (const json::Value &p : scene.get("persons")->items) {
		health.push_back(uint8_t(inum(&p)));
	}
	const json::Value &first = scene.get("initial")->items[0];
	const bool without_latent = first.get("stage")->string == "Ip";

	DiseaseOptions options;
	options.threads = threads;
	options.log_all = true;
	DiseaseSim sim;
	CHECK(sim.init(params, uint64_t(inum(scene.get("seed"))), health.data(), health.size(), options).ok());
	auto advance = [&](uint32_t t) {
		while (sim.now() < t) {
			CHECK(sim.advance_to(std::min(t, sim.now() + chunk)).ok());
		}
	};
	const std::vector<json::Value> &cases = expected.get("infections")->items;
	size_t next = 0;
	auto until = [&](uint32_t t) {
		for (; next < cases.size() && inum(&cases[next].items[0]) <= int64_t(t); ++next) {
			const uint32_t at = uint32_t(inum(&cases[next].items[0]));
			advance(at);
			CHECK(sim.infect(uint32_t(inum(&cases[next].items[1])), at, next == 0 && without_latent).ok());
		}
		advance(t);
	};
	for (const json::Value &c : expected.get("checkpoints")->items) {
		until(uint32_t(inum(c.get("t"))));
		const std::vector<json::Value> &stages = c.get("stages")->items;
		CHECK(stages.size() == sim.persons());
		for (uint32_t id = 0; id < stages.size() && id < sim.persons(); ++id) {
			CHECK(stages[id].string == stage_name(sim.stage(id)));
		}
		CHECK(sim.conserved());
	}
	until(uint32_t(inum(scene.get("days"))) * kSecondsPerDay);
	CHECK(next == cases.size());
	const std::vector<StageRecord> log = sim.log();
	const std::vector<json::Value> &want = expected.get("transitions")->items;
	CHECK(log.size() == want.size());
	for (size_t i = 0; i < log.size() && i < want.size(); ++i) {
		const std::vector<json::Value> &w = want[i].items;
		CHECK(log[i].time == uint32_t(inum(&w[0])) && log[i].id == uint32_t(inum(&w[1])));
		CHECK(w[2].string == stage_name(log[i].from) && w[3].string == stage_name(log[i].to));
	}
}

} // namespace

int main(int argc, char **argv) {
	if (argc != 2) {
		std::fprintf(stderr, "Запуск: mesim_disease_tests <каталог tests/scenarios>\n");
		return 2;
	}
	test_risk_limit();
	test_rejects();
	test_course_and_independence();
	test_hospital();
	{
		const uint64_t one = run_burst(1);
		CHECK(run_burst(3) == one);
		CHECK(run_burst(8) == one);
	}
	test_scene(argv[1], 1, kSecondsPerDay);
	test_scene(argv[1], 4, 1801);
	if (g_failures > 0) {
		std::fprintf(stderr, "Провалено проверок: %d из %d\n", g_failures, g_checks);
		return 1;
	}
	std::printf("OK: %d проверок болезни пройдено\n", g_checks);
	return 0;
}
