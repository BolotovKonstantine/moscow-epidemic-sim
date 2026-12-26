#pragma once

// Минутное колесо движения (#49): что исполнить в минуту m. Как у EventQueue, кольцо минутных корзин
// на 48 часов и суточные корзины дальше, но записи без порядка внутри минуты, каждый поток пишет в
// свои корзины (дорожку), и устаревших записей нет: запись снимает только сама минута.

#include <cstddef>
#include <cstdint>
#include <map>
#include <utility>
#include <vector>

#include "mesim/event_queue.h"

namespace mesim {

class MinuteWheel {
public:
	void init(unsigned lanes) {
		lanes_ = lanes;
		day_ = 0;
		ring_.assign(size_t(kRingMinutes) * lanes, {});
		far_.assign(lanes, {});
	}

	// Из потока lane; время не раньше текущей минуты.
	void push(unsigned lane, uint32_t time, uint32_t value) {
		const uint32_t minute = time / kSecondsPerMinute;
		const uint32_t day = minute / kMinutesPerDay;
		if (day < day_ + kRingDays) {
			bucket(minute, lane).push_back(value);
		} else {
			far_[lane][day].push_back({ time, value });
		}
	}

	// Наступили сутки day: далёкие записи дорожки, попавшие в горизонт кольца, — в минутные корзины.
	// Сначала set_day из одного потока, затем refill по дорожкам — можно в разных потоках.
	uint32_t day() const { return day_; }
	void set_day(uint32_t day) { day_ = day; }
	void refill(unsigned lane) {
		std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>> &far = far_[lane];
		while (!far.empty() && far.begin()->first < day_ + kRingDays) {
			for (const auto &[time, value] : far.begin()->second) {
				bucket(time / kSecondsPerMinute, lane).push_back(value);
			}
			far.erase(far.begin());
		}
	}

	// Забрать все записи минуты; память корзин освобождается.
	void take(uint32_t minute, std::vector<uint32_t> &out) {
		out.clear();
		for (unsigned lane = 0; lane < lanes_; ++lane) {
			std::vector<uint32_t> &b = bucket(minute, lane);
			out.insert(out.end(), b.begin(), b.end());
			std::vector<uint32_t>().swap(b);
		}
	}

	uint64_t memory_bytes() const {
		uint64_t bytes = ring_.capacity() * sizeof(ring_[0]);
		for (const auto &b : ring_) {
			bytes += b.capacity() * sizeof(uint32_t);
		}
		for (const auto &far : far_) {
			for (const auto &day : far) {
				bytes += sizeof(day) + 4 * sizeof(void *) + day.second.capacity() * sizeof(day.second[0]);
			}
		}
		return bytes;
	}

private:
	unsigned lanes_ = 0;
	uint32_t day_ = 0;
	std::vector<std::vector<uint32_t>> ring_;  // [минута кольца × дорожки + дорожка]
	std::vector<std::map<uint32_t, std::vector<std::pair<uint32_t, uint32_t>>>> far_;  // дорожка: сутки → (время, запись)

	std::vector<uint32_t> &bucket(uint32_t minute, unsigned lane) {
		return ring_[size_t(minute % kRingMinutes) * lanes_ + lane];
	}
};

} // namespace mesim
