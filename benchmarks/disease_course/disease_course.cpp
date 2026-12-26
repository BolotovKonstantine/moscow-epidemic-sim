// Переходы между стадиями болезни на полном населении (#112): волна заражений без групп присутствия.
// Меряется время суток и память DiseaseSim. Запуск — benchmarks/disease_course/run.sh.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

#include "mesim/disease.h"
#include "mesim/event_queue.h"
#include "mesim/rng.h"

using namespace mesim;

namespace {

constexpr uint32_t kDays = 60;

double seconds_since(std::chrono::steady_clock::time_point t) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

bool fail(const Status &s) {
	if (!s.ok()) {
		std::fprintf(stderr, "Ошибка: %s\n", s.message.c_str());
	}
	return !s.ok();
}

// Числа выдуманы для нагрузки; это не настройки игры.
DiseaseSettings load_settings() {
	DiseaseSettings s;
	const double base[kCourseDurations] = { 24, 12, 72, 72, 48, 96 };
	for (int d = 0; d < kCourseDurations; ++d) {
		for (int i = 0; i < kDurationQuantiles; ++i) {
			s.durations_h[d][i] = base[d] * (1.0 + 0.2 * i);
		}
	}
	s.health = { { 1.0, 0.6, 0.1, 0.1 } };
	return s;
}

} // namespace

int main(int argc, char **argv) {
	const uint32_t persons = argc > 1 ? uint32_t(std::atoi(argv[1])) : 17286718;
	const uint64_t seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 20261226;
	std::vector<unsigned> threads;
	for (int i = 3; i < argc; ++i) {
		threads.push_back(unsigned(std::atoi(argv[i])));
	}
	if (threads.empty()) {
		threads = { 1, std::max(1u, std::thread::hardware_concurrency()) };
	}
	DiseaseParams params;
	if (fail(make_disease_params(load_settings(), 3600, params))) {
		return 1;
	}
	// Заражения первых 30 суток: 80% жителей, треугольная волна с пиком на 15-е сутки.
	std::vector<std::vector<uint32_t>> cases(kDays * 24);
	for (uint32_t id = 0; id < persons; ++id) {
		RngDraws r(seed, id, 0, 0);
		if (r.below(10) < 8) {
			cases[(r.below(360) + r.below(360))].push_back(id);
		}
	}
	const std::vector<uint8_t> health(persons, 0);
	uint64_t hash = 0;
	for (unsigned t : threads) {
		DiseaseOptions options;
		options.threads = t;
		DiseaseSim sim;
		if (fail(sim.init(params, seed, health.data(), persons, options))) {
			return 1;
		}
		double worst = 0, total = 0, infect_s = 0, worst_infect = 0;
		uint64_t worst_n = 0, peak_memory = 0;
		for (uint32_t day = 0; day < kDays; ++day) {
			const uint64_t before = sim.transitions();
			double day_s = 0, day_infect = 0;
			for (uint32_t h = day * 24; h < day * 24 + 24; ++h) {
				auto start = std::chrono::steady_clock::now();
				if (fail(sim.advance_to((h + 1) * 3600))) {
					return 1;
				}
				day_s += seconds_since(start);
				start = std::chrono::steady_clock::now();
				for (uint32_t id : cases[h]) {
					if (fail(sim.infect(id, h * 3600 + id % 3600))) {
						return 1;
					}
				}
				day_infect += seconds_since(start);
			}
			total += day_s;
			infect_s += day_infect;
			worst_infect = std::max(worst_infect, day_infect);
			if (day_s > worst) {
				worst = day_s;
				worst_n = sim.transitions() - before;
			}
			peak_memory = std::max(peak_memory, sim.memory_bytes());
		}
		std::printf("потоков %u: переходов %llu за %u суток; худшие сутки %.3f с (%.2f млн переходов), в среднем %.3f с; "
					"заражения — худшие сутки %.3f с, всего %.2f с; память до %.0f МБ (%.1f байт на жителя); хеш %016llx\n",
				t, (unsigned long long)sim.transitions(), kDays, worst, double(worst_n) / 1e6, total / kDays, worst_infect,
				infect_s, double(peak_memory) / 1e6, double(peak_memory) / persons, (unsigned long long)sim.state_hash());
		if (!sim.conserved() || (hash != 0 && hash != sim.state_hash())) {
			std::fprintf(stderr, "Население не сходится или хеш зависит от числа потоков\n");
			return 1;
		}
		hash = sim.state_hash();
	}
	return 0;
}
