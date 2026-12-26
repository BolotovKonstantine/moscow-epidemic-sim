#pragma once

// Внутренний пул потоков расчёта: одни и те же потоки на всю жизнь модели. Окно движения (#49) длится
// от долей миллисекунды до десятков, и создавать потоки на каждое, как parallel_for, дорого. Поток
// без работы недолго ждёт новую в цикле, затем засыпает: на паузе пул процессор не занимает.
// Результат вызывающего кода не должен зависеть от того, какой поток взял какой элемент.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <type_traits>
#include <vector>

#if defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64)
#include <intrin.h>
#endif

namespace mesim {

inline void cpu_relax() {
#if defined(_M_X64) || defined(_M_IX86)
	_mm_pause();
#elif defined(_M_ARM64)
	__yield();
#elif defined(__x86_64__) || defined(__i386__)
	__builtin_ia32_pause();
#elif defined(__aarch64__) || defined(__arm__)
	__asm__ __volatile__("yield");
#endif
}

class WorkerPool {
public:
	// threads — вместе с вызывающим потоком.
	explicit WorkerPool(unsigned threads) {
		for (unsigned w = 1; w < threads; ++w) {
			threads_.emplace_back([this, w]() { loop(w); });
		}
	}
	WorkerPool(const WorkerPool &) = delete;
	WorkerPool &operator=(const WorkerPool &) = delete;
	~WorkerPool() {
		stop_.store(true);
		{
			std::lock_guard<std::mutex> lock(mutex_);
		}
		wake_.notify_all();
		for (std::thread &t : threads_) {
			t.join();
		}
	}

	unsigned size() const { return unsigned(threads_.size()) + 1; }

	// Индексы [0, n) порциями chunk; f(начало, конец, номер потока). Одна порция считается на месте.
	template <typename F>
	void run(size_t n, size_t chunk, F &&f) {
		if (n == 0) {
			return;
		}
		if (n <= chunk || threads_.empty()) {
			f(size_t(0), n, 0u);
			return;
		}
		using Body = std::remove_reference_t<F>;
		body_ = const_cast<void *>(static_cast<const void *>(&f));
		call_ = [](void *body, size_t a, size_t b, unsigned w) { (*static_cast<Body *>(body))(a, b, w); };
		n_ = n;
		chunk_ = chunk;
		next_.store(0, std::memory_order_relaxed);
		// Открыть задание: новый номер, флаг «открыто», участников нет.
		epoch_ = (epoch_ + 1) & (~uint64_t(0) >> kEpochShift);
		state_.store(epoch_ << kEpochShift | kOpen);
		if (sleepers_.load() > 0) {
			{
				std::lock_guard<std::mutex> lock(mutex_);
			}
			wake_.notify_all();
		}
		work(0);
		// Закрыть: опоздавшие потоки задание не возьмут; дождаться тех, кто успел.
		state_.fetch_and(~kOpen);
		while ((state_.load(std::memory_order_acquire) & kActiveMask) != 0) {
			cpu_relax();
		}
	}

private:
	static constexpr uint64_t kActiveMask = 0xFFFF;
	static constexpr uint64_t kOpen = 0x10000;
	static constexpr int kEpochShift = 17;
	static constexpr std::chrono::microseconds kSpin{ 100 };

	std::vector<std::thread> threads_;
	std::mutex mutex_;
	std::condition_variable wake_;
	std::atomic<uint32_t> sleepers_{ 0 };
	std::atomic<bool> stop_{ false };
	void *body_ = nullptr;
	void (*call_)(void *, size_t, size_t, unsigned) = nullptr;
	size_t n_ = 0;
	size_t chunk_ = 1;
	uint64_t epoch_ = 0;
	alignas(128) std::atomic<uint64_t> state_{ 0 };  // номер задания, «открыто», число участников
	alignas(128) std::atomic<size_t> next_{ 0 };

	void work(unsigned worker) {
		for (;;) {
			const size_t a = next_.fetch_add(chunk_, std::memory_order_relaxed);
			if (a >= n_) {
				return;
			}
			call_(body_, a, std::min(n_, a + chunk_), worker);
		}
	}

	bool ready(uint64_t seen) const {
		const uint64_t s = state_.load();
		return stop_.load() || ((s & kOpen) != 0 && s >> kEpochShift != seen);
	}

	void loop(unsigned worker) {
		uint64_t seen = 0;
		for (;;) {
			const auto start = std::chrono::steady_clock::now();
			unsigned spins = 0;
			while (!ready(seen)) {
				cpu_relax();
				if (++spins % 64 == 0 && std::chrono::steady_clock::now() - start > kSpin) {
					std::unique_lock<std::mutex> lock(mutex_);
					sleepers_.fetch_add(1);
					wake_.wait(lock, [&]() { return ready(seen); });
					sleepers_.fetch_sub(1);
					break;
				}
			}
			if (stop_.load()) {
				return;
			}
			uint64_t s = state_.load(std::memory_order_acquire);
			while ((s & kOpen) != 0 && s >> kEpochShift != seen) {
				if (state_.compare_exchange_weak(s, s + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
					seen = s >> kEpochShift;
					work(worker);
					state_.fetch_sub(1, std::memory_order_release);
					break;
				}
			}
		}
	}
};

} // namespace mesim
