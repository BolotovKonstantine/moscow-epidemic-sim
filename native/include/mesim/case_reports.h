// Отчёты мэру (#118, docs/medicine.md#что-видит-мэр): выявленный случай и смерть выявленного становятся
// видны через report_delay_h и относятся к суткам отчёта. Это наблюдение: состояние болезни и решения
// жителей от отчётов не зависят.
#pragma once

#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace mesim {

struct ReportDay {
	uint64_t cases = 0;   // выявленных
	uint64_t deaths = 0;  // умерших среди выявленных
};

// Положительный результат: житель и секунда результата.
struct DetectedCase {
	uint32_t id = 0, time = 0;
};

class CaseReports {
public:
	void init(uint32_t delay_s);
	bool active() const { return active_; }

	void add_case(const DetectedCase &c);
	// Умер житель; detected — секунда его положительного результата, kNoEvent — результата пока нет:
	// если он придёт потом, смерть попадёт в отчёт вместе со случаем.
	void add_death(uint32_t id, uint32_t time, uint32_t detected);
	void advance_to(uint32_t now);  // отчёты со временем не позже now становятся видны

	std::vector<ReportDay> days(uint32_t now) const;  // сутки 0 … сутки now
	uint64_t cases() const { return total_.cases; }
	uint64_t deaths() const { return total_.deaths; }
	size_t pending() const { return pending_.size(); }
	uint64_t memory_bytes() const;

private:
	bool active_ = false;
	uint32_t delay_s_ = 0;
	std::vector<uint64_t> pending_;                // куча: время отчёта · 2 + 1, если это смерть
	std::unordered_map<uint32_t, uint32_t> dead_;  // умершие без положительного результата → время смерти
	std::vector<ReportDay> days_;
	ReportDay total_;

	void push(uint32_t time, bool death);
};

} // namespace mesim
