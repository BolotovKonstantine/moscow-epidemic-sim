#include "mesim/case_reports.h"

#include <algorithm>
#include <functional>

#include "mesim/event_queue.h"

namespace mesim {

void CaseReports::init(uint32_t delay_s) {
	*this = CaseReports();
	active_ = true;
	delay_s_ = delay_s;
}

void CaseReports::push(uint32_t time, bool death) {
	pending_.push_back((uint64_t(time) + delay_s_) * 2 + (death ? 1 : 0));
	std::push_heap(pending_.begin(), pending_.end(), std::greater<uint64_t>());
}

void CaseReports::add_case(const DetectedCase &c) {
	push(c.time, false);
	const auto it = dead_.find(c.id);
	if (it != dead_.end()) {  // результат пришёл после смерти
		push(std::max(c.time, it->second), true);
		dead_.erase(it);
	}
}

void CaseReports::add_death(uint32_t id, uint32_t time, uint32_t detected) {
	if (detected == kNoEvent) {
		dead_[id] = time;
	} else {
		push(std::max(time, detected), true);
	}
}

void CaseReports::advance_to(uint32_t now) {
	while (!pending_.empty() && pending_.front() / 2 <= now) {
		std::pop_heap(pending_.begin(), pending_.end(), std::greater<uint64_t>());
		const uint64_t item = pending_.back();
		pending_.pop_back();
		const size_t day = size_t(item / 2 / kSecondsPerDay);
		if (day >= days_.size()) {
			days_.resize(day + 1);
		}
		++(item % 2 ? days_[day].deaths : days_[day].cases);
		++(item % 2 ? total_.deaths : total_.cases);
	}
}

std::vector<ReportDay> CaseReports::days(uint32_t now) const {
	std::vector<ReportDay> out = days_;
	out.resize(now / kSecondsPerDay + 1);
	return out;
}

uint64_t CaseReports::memory_bytes() const {
	return pending_.capacity() * sizeof(uint64_t) + days_.capacity() * sizeof(ReportDay) +
			dead_.size() * (sizeof(uint64_t) + 2 * sizeof(void *)) + dead_.bucket_count() * sizeof(void *);
}

} // namespace mesim
