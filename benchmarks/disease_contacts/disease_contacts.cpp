// Прототип расчёта заражений по группам присутствия (#109, #113): сутки всего населения на
// синтетической нагрузке. Сравниваются «точно по событиям» (накопленный риск группы, у жителя —
// остаток личного порога) и шаги по 5 минут (розыгрыш каждого присутствующего или один на группу).
// Меряется только добавка к движению: пакет, маршруты и переходы стадий не участвуют.
// Запуск — benchmarks/disease_contacts/run.sh.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <thread>
#include <vector>

#include "../../native/src/core/worker_pool.h"
#include "mesim/rng.h"

using namespace mesim;

namespace {

constexpr uint32_t kDay = 86400, kWindow = 60, kStep = 300, kNone = 0xFFFFFFFFu;
constexpr uint32_t kLeave = 1u << 31, kIll = 1u << 30, kIdMask = kIll - 1;
constexpr unsigned kShards = 64;

struct Event {
	uint32_t t, id, group;  // id с флагами kLeave и kIll
};

struct Group {
	uint64_t risk = 0;  // накоплено к времени t, 2⁻³²
	uint32_t t = 0;
	uint32_t slope = 0;  // 2⁻³² в секунду
	uint32_t src = 0;    // сумма заразности, 1/1024
	uint32_t n = 0;
};

double seconds_since(std::chrono::steady_clock::time_point t) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - t).count();
}

uint32_t draw(uint64_t key, uint32_t id, uint32_t n, uint32_t slot) {
	return philox4x32_10({ { id, n, slot, 0 } }, { { uint32_t(key), uint32_t(key >> 32) } }).c[0];
}

struct City {
	uint32_t persons = 0, groups = 0, homes = 0, places = 0, rides = 0;
	std::vector<uint32_t> home;
	std::vector<Event> events;        // по минутам
	std::vector<size_t> minute_first;  // минут + 1
	uint32_t rate(uint32_t g) const {  // риск × контактов в час, игровые числа замера
		const double per_h = g < homes ? 0.02 : g < homes + places ? 0.03 : 0.1;
		return uint32_t(per_h / 3600.0 * 4294967296.0 + 0.5);
	}
};

// Доли — по замеру недели движения (benchmarks/schedules): 13,1 млн жителей с местом, около 23 млн
// посадок и 1 млн посещений за будний день на 17,3 млн жителей. Состав групп случайный: для кеша
// процессора это худший случай.
City make_city(uint32_t persons, uint64_t seed) {
	City c;
	c.persons = persons;
	c.home.resize(persons);
	uint32_t in_home = 0, size = 0;
	for (uint32_t id = 0; id < persons; ++id) {
		if (in_home == size) {
			size = 1 + draw(seed, id, 0, 0) % 4;
			in_home = 0;
			++c.homes;
		}
		c.home[id] = c.homes - 1;
		++in_home;
	}
	c.places = std::max(1u, uint32_t(persons * 0.76 / 20.0));
	c.rides = std::max(48u, persons / 43);
	const uint32_t visits = std::max(1u, persons / 100);
	c.groups = c.homes + c.places + c.rides + visits;
	std::vector<Event> raw;
	raw.reserve(size_t(persons) * 6 + 16);
	auto stay = [&](uint32_t id, uint32_t g, uint32_t a, uint32_t b) {
		raw.push_back({ a, id, g });
		raw.push_back({ b, id | kLeave, g });
	};
	auto ride = [&](uint32_t id, uint32_t r, uint32_t a, uint32_t b) {
		const uint32_t slot = c.rides / 48;
		stay(id, c.homes + c.places + (a / 1800 % 48) * slot + r % slot, a, b);
	};
	for (uint32_t id = 0; id < persons; ++id) {
		const uint32_t kind = draw(seed, id, 1, 0) % 100;
		if (kind < 76) {
			const uint32_t out = 23400 + draw(seed, id, 2, 0) % 10800, back = out + 30600 + draw(seed, id, 3, 0) % 7200;
			raw.push_back({ out, id | kLeave, c.home[id] });
			const uint32_t legs = draw(seed, id, 4, 0) % 100;  // в среднем 0,87 посадки в одну сторону
			const uint32_t k = legs < 42 ? 0 : legs < 71 ? 1 : 2;
			for (uint32_t i = 0; i < k; ++i) {
				ride(id, draw(seed, id, 5 + i, 0), out + 480 + i * 1140, out + 480 + i * 1140 + 960);
				ride(id, draw(seed, id, 7 + i, 0), back + 480 + i * 1140, back + 480 + i * 1140 + 960);
			}
			stay(id, c.homes + draw(seed, id, 9, 0) % c.places, out + 3000, back);
			raw.push_back({ back + 3000, id, c.home[id] });
		} else if (kind < 82) {
			const uint32_t out = 36000 + draw(seed, id, 2, 0) % 32400;
			raw.push_back({ out, id | kLeave, c.home[id] });
			stay(id, c.homes + c.places + c.rides + draw(seed, id, 9, 0) % visits, out + 600, out + 4200);
			raw.push_back({ out + 4800, id, c.home[id] });
		}
	}
	c.minute_first.assign(kDay / kWindow + 1, 0);
	for (const Event &e : raw) {
		++c.minute_first[e.t / kWindow + 1];
	}
	for (size_t m = 0; m < kDay / kWindow; ++m) {
		c.minute_first[m + 1] += c.minute_first[m];
	}
	std::vector<size_t> at(c.minute_first.begin(), c.minute_first.end() - 1);
	c.events.resize(raw.size());
	for (const Event &e : raw) {
		c.events[at[e.t / kWindow]++] = e;
	}
	return c;
}

enum class Method { events, step_person, step_group };

struct Result {
	double window_s = 0, sweep_s = 0, max_window_s = 0;
	uint32_t sweeps = 0;
	uint64_t infections = 0, active_groups = 0, hash = 0;
};

class Contacts {
public:
	Contacts(const City &c, double ill_share, uint64_t seed, unsigned threads) :
			c_(c), pool_(threads), seed_(seed), groups_(c.groups), left_(new std::atomic<uint32_t>[c.persons]),
			where_(c.home), ill_(c.persons), bins_(threads, std::vector<std::vector<Event>>(kShards)), found_(threads) {
		const uint64_t threshold = uint64_t(ill_share * 4294967296.0);
		for (uint32_t id = 0; id < c.persons; ++id) {
			ill_[id] = draw(seed, id, 20, 0) < threshold || id == c.persons / 2;
			left_[id].store(limit(id), std::memory_order_relaxed);
			Group &g = groups_[c.home[id]];
			++g.n;
			g.src += ill_[id] ? 1024 : 0;
		}
		for (uint32_t g = 0; g < c.groups; ++g) {
			retune(g);
		}
	}

	Result run(Method method, uint32_t sweep_s, uint32_t sample) {
		Result r;
		for (const Group &g : groups_) {
			r.active_groups += g.src > 0;
		}
		for (uint32_t m = 0; m < kDay / kWindow; ++m) {
			const uint32_t begin = m * kWindow;
			if (method != Method::events && begin % kStep == 0 && begin / kStep % sample == 0) {
				const auto t = std::chrono::steady_clock::now();
				method == Method::step_person ? step_person(begin) : step_group(begin);
				r.sweep_s += seconds_since(t);
				++r.sweeps;
			}
			auto t = std::chrono::steady_clock::now();
			window(m, method == Method::events);
			const double s = seconds_since(t);
			r.window_s += s;
			r.max_window_s = std::max(r.max_window_s, s);
			if (method == Method::events && (begin + kWindow) % sweep_s == 0) {
				t = std::chrono::steady_clock::now();
				sweep(begin + kWindow);
				r.sweep_s += seconds_since(t);
				++r.sweeps;
			}
		}
		for (auto &f : found_) {
			r.infections += f.n;
			r.hash += f.hash;
		}
		return r;
	}

private:
	struct alignas(128) Found {
		uint64_t n = 0, hash = 0;
	};
	const City &c_;
	WorkerPool pool_;
	uint64_t seed_;
	std::vector<Group> groups_;
	std::unique_ptr<std::atomic<uint32_t>[]> left_;  // остаток порога, 2⁻²⁶, по модулю 2³²
	std::vector<uint32_t> where_;
	std::vector<uint8_t> ill_;
	std::vector<std::vector<std::vector<Event>>> bins_;
	std::vector<Found> found_;
	std::vector<uint32_t> step_p_;

	uint32_t limit(uint32_t id) const {
		return uint32_t(std::max(1.0, -std::log((draw(seed_, id, 21, 0) + 1.0) / 4294967296.0) * 67108864.0));
	}
	static uint32_t gain(uint64_t risk) { return uint32_t(risk >> 6); }  // восприимчивость 1

	void retune(uint32_t id) {
		Group &g = groups_[id];
		g.slope = g.src > 0 && g.n > 1 ? uint32_t(uint64_t(g.src) * c_.rate(id) / (uint64_t(g.n - 1) * 1024)) : 0;
	}

	void infect(uint32_t id, unsigned w) {
		++found_[w].n;
		found_[w].hash += (uint64_t(id) + 1) * 0x9E3779B97F4A7C15u;
		// Стадия не меняется, чтобы доля заразных в замере была постоянной; второго заражения нет.
		left_[id].store(0x7FFFFFFF, std::memory_order_relaxed);
		ill_[id] |= 2;
	}

	void window(uint32_t m, bool exact) {
		const Event *e = c_.events.data() + c_.minute_first[m];
		const size_t n = c_.minute_first[m + 1] - c_.minute_first[m];
		pool_.run(n, 8192, [&](size_t a, size_t b, unsigned w) {
			for (size_t i = a; i < b; ++i) {
				Event x = e[i];
				const uint32_t id = x.id & kIdMask;
				__atomic_store_n(&where_[id], x.id & kLeave ? kNone : x.group, __ATOMIC_RELAXED);
				if (ill_[id] & 1) {
					x.id |= kIll;
				}
				bins_[w][x.group * 0x9E3779B1u >> 26].push_back(x);
			}
		});
		pool_.run(kShards, 1, [&](size_t a, size_t b, unsigned w) {
			thread_local std::vector<Event> ordered, passed;  // passed — вышли, когда заразных в группе уже нет
			for (size_t s = a; s < b; ++s) {
				ordered.clear();
				passed.clear();
				if (exact) {
					// Группы с заразным в этой минуте — строго по времени; у остальных порядок не важен.
					for (auto &bin : bins_) {
						for (const Event &x : bin[s]) {
							if (x.id & kIll) {
								touch(groups_[x.group], (m + 1) * kWindow - kWindow);
								groups_[x.group].t |= kLeave;
							}
						}
					}
				}
				for (auto &bin : bins_) {
					for (const Event &x : bin[s]) {
						Group &g = groups_[x.group];
						if (exact && (g.src > 0 || (g.t & kLeave))) {
							ordered.push_back(x);
							continue;
						}
						if (exact && g.risk > 0) {
							settle(x, g);
							passed.push_back(x);
						}
						apply(x, g);
					}
					bin[s].clear();
				}
				if (!exact) {
					continue;
				}
				std::sort(ordered.begin(), ordered.end(), [](const Event &p, const Event &q) {
					return p.group != q.group ? p.group < q.group : p.t != q.t ? p.t < q.t : p.id < q.id;
				});
				for (const Event &x : ordered) {
					Group &g = groups_[x.group];
					g.t &= ~kLeave;
					touch(g, x.t);
					settle(x, g);
					apply(x, g);
					retune(x.group);
				}
				for (const auto *list : { &ordered, &passed }) {
					for (const Event &x : *list) {
						check(x, w);
					}
				}
			}
		});
	}

	static void touch(Group &g, uint32_t t) {
		if (g.t & kLeave) {
			return;
		}
		if (t > g.t) {
			g.risk += uint64_t(g.slope) * (t - g.t);
			g.t = t;
		}
	}

	void apply(const Event &x, Group &g) {
		const uint32_t q = x.id & kIll ? 1024 : 0;
		if (x.id & kLeave) {
			--g.n;
			g.src -= q;
		} else {
			++g.n;
			g.src += q;
		}
	}

	// Вход прибавляет к остатку накопленное группой, выход вычитает: слагаемые переставимы, поэтому
	// группы одной минуты считаются в разных потоках без блокировок.
	void settle(const Event &x, const Group &g) {
		const uint32_t d = gain(g.risk);
		if (d != 0) {
			left_[x.id & kIdMask].fetch_add(x.id & kLeave ? 0u - d : d, std::memory_order_relaxed);
		}
	}

	void check(const Event &x, unsigned w) {
		const uint32_t id = x.id & kIdMask;
		if ((x.id & kLeave) && ill_[id] == 0 && where_[id] == kNone &&
				int32_t(left_[id].load(std::memory_order_relaxed)) <= 0) {
			infect(id, w);
		}
	}

	void sweep(uint32_t t) {
		pool_.run(c_.persons, 65536, [&](size_t a, size_t b, unsigned w) {
			for (size_t id = a; id < b; ++id) {
				if (where_[id] == kNone) {
					continue;
				}
				const Group &g = groups_[where_[id]];
				const uint64_t risk = g.risk + uint64_t(g.slope) * (t - g.t);
				if (risk > 0 && ill_[id] == 0 && int32_t(left_[id].load(std::memory_order_relaxed) - gain(risk)) <= 0) {
					infect(uint32_t(id), w);
				}
			}
		});
	}

	double hazard(uint32_t id) const {
		const Group &g = groups_[id];
		return g.src > 0 && g.n > 1 ? double(g.src) * c_.rate(id) / (1024.0 * (g.n - 1)) / 4294967296.0 * kStep : 0.0;
	}

	void step_person(uint32_t t) {
		step_p_.resize(c_.groups);
		pool_.run(c_.groups, 65536, [&](size_t a, size_t b, unsigned) {
			for (size_t g = a; g < b; ++g) {
				const double h = hazard(uint32_t(g));
				step_p_[g] = h > 0.0 ? uint32_t(-std::expm1(-h) * 4294967296.0) : 0;
			}
		});
		pool_.run(c_.persons, 65536, [&](size_t a, size_t b, unsigned w) {
			for (size_t id = a; id < b; ++id) {
				const uint32_t p = where_[id] != kNone ? step_p_[where_[id]] : 0;
				if (p > 0 && ill_[id] == 0 && draw(seed_, uint32_t(id), 22, t) < p) {
					infect(uint32_t(id), w);
				}
			}
		});
	}

	// Нижняя граница шагового способа: один розыгрыш «заразился ли кто-нибудь» на активную группу.
	void step_group(uint32_t t) {
		pool_.run(c_.groups, 65536, [&](size_t a, size_t b, unsigned w) {
			for (size_t g = a; g < b; ++g) {
				const double h = hazard(uint32_t(g));
				if (h > 0.0 && draw(seed_, uint32_t(g), 23, t) < uint32_t(-std::expm1(-h * groups_[g].n) * 4294967296.0)) {
					++found_[w].n;
				}
			}
		});
	}
};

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
	const City city = make_city(persons, seed);
	std::printf("жителей %u, групп %u, событий входа и выхода за сутки %zu\n", city.persons, city.groups, city.events.size());
	std::printf("память: группа %zu байт (%.0f МБ), житель 4 байта остатка порога (%.0f МБ)\n", sizeof(Group),
			sizeof(Group) * double(city.groups) / 1e6, 4.0 * persons / 1e6);
	std::printf("потоки | заразных | способ | события, с | проверки, с | сутки, с | худшая минута, мс | заражений\n");
	for (unsigned t : threads) {
		for (double share : { 0.0, 0.001, 0.01, 0.05, 0.1 }) {
			struct Case {
				Method method;
				uint32_t sweep, sample;
				const char *name;
			};
			// Шаги меряются каждый 12-й и умножаются на 12.
			for (const Case &k : { Case{ Method::events, 3600, 1, "события, проверка раз в час" },
						 Case{ Method::events, kDay, 1, "события, проверка раз в сутки" },
						 Case{ Method::step_group, 0, 12, "5 минут, розыгрыш на группу" },
						 Case{ Method::step_person, 0, 12, "5 минут, розыгрыш на жителя" } }) {
				Contacts sim(city, share, seed, t);
				const Result r = sim.run(k.method, k.sweep, k.sample);
				const double checks = r.sweep_s * k.sample;
				std::printf("%u | %.1f%% | %s | %.2f | %.2f | %.2f | %.1f | %llu%s | %016llx\n", t, share * 100, k.name, r.window_s,
						checks, r.window_s + checks, r.max_window_s * 1e3, (unsigned long long)r.infections,
						k.sample > 1 ? " (1/12 шагов)" : "", (unsigned long long)r.hash);
				std::fflush(stdout);
			}
		}
	}
	return 0;
}
