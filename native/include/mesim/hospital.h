#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mesim/case_reports.h"
#include "mesim/disease.h"
#include "mesim/illness_trips.h"
#include "mesim/mobility.h"
#include "mesim/population.h"
#include "mesim/status.h"

// Больница (#117, docs/medicine.md#больница): каждому тяжёлому нужна койка; ожидающие стоят в одной очереди
// региона по (время перехода в V, ID), первому достаётся ближайшая к дому больница со свободной койкой.
// Нехватка коек болезнь не останавливает: время исхода прежнее, лечение меняет только вероятность смерти.
// Всё решается на границах минут в одном потоке. На сценах hospital_mini и hospital_early совпадает с
// эталоном game/sim/disease/medicine_reference.gd.

namespace mesim {

class CityData;

// Все числа — game_setting.
struct HospitalSettings {
	double beds_per_1000 = 0.0;  // коек на 1000 жителей региона; койка — место с персоналом
	double transfer_h = 0.0;     // от назначения койки до поступления
	double death_factor = 1.0;   // какая доля риска смерти остаётся при лечении, 0–1
};

Status check_hospital_settings(const HospitalSettings &settings);

// Площадь — вес при дележе коек региона, оценка.
struct HospitalSite {
	uint32_t building = 0;
	uint64_t area = 0;
};

// Больницы пакета (учреждения вида hospital) в порядке таблицы: место — первое здание, площадь — сумма
// этажей всех зданий; учреждение без здания — в ближайшем.
Status hospitals_from_city(const CityData &city, const RouteNetwork &net, std::vector<HospitalSite> &sites);

// Койки по площади: целые части, остаток — наибольшим дробным частям, при равенстве — меньшему номеру; если
// площадь у всех нулевая — поровну.
std::vector<uint32_t> share_beds(uint64_t total, const std::vector<HospitalSite> &sites);

// Анализ на приёме и при поступлении: одни правила, разные номера розыгрышей потока медицины.
struct DiseaseTest {
	uint64_t key = 0, behavior_key = 0;
	uint64_t sensitivity = 0;
	std::array<uint32_t, kDurationQuantiles> delay{};
	std::array<uint64_t, size_t(kBehaviorLevels) * kSocioLevels> isolate{};  // порог соблюдения по классу профиля
	uint32_t isolation_s = 0;
	const uint16_t *profile = nullptr;

	struct Result {
		uint32_t time = 0;
		uint32_t isolated_until = 0;  // изоляция — [time, isolated_until)
		bool positive = false;
	};
	// ill — у жителя есть что найти; test_draw — номер розыгрыша анализа, следующий номер — задержка.
	Result take(uint32_t id, uint32_t t, bool ill, uint32_t test_draw) const;
	size_t profile_class(uint32_t id) const;
};

enum class BedState : uint8_t {
	waiting,   // ждёт койку
	assigned,  // койка занята, больного везут
	admitted,  // в больнице
	closed,    // болезнь закончилась
	count
};
constexpr int kBedStates = static_cast<int>(BedState::count);
const char *bed_state_name(BedState state);

constexpr uint32_t kNoHospital = 0xFFFFFFFFu;

struct BedRecord {
	uint32_t id = 0;
	uint32_t hospital = kNoHospital;  // номер больницы (HospitalSim::building)
	uint32_t need = 0;                // когда болезнь стала тяжёлой
	uint32_t assigned = kNoEvent;
	uint32_t admitted = kNoEvent;
	uint32_t closed = kNoEvent;       // секунда исхода
	uint32_t result = kNoEvent;       // секунда результата анализа; выявленным до поступления его не делают
	uint32_t isolated_until = 0;
	BedState state = BedState::waiting;
	bool positive = false;
};

// Порядок — порядок записей одного жителя в одну секунду (HOSPITAL_EVENTS эталона): стал тяжёлым, выделена
// койка, поступил, результат анализа, болезнь кончилась до поступления (с койкой и без неё), выписан, умер.
enum class HospitalEventKind : uint8_t { need, bed, admit, negative, positive, release, unserved, discharge, death, count };
const char *hospital_event_name(HospitalEventKind kind);

struct HospitalEvent {
	uint32_t time = 0, id = 0;
	HospitalEventKind kind = HospitalEventKind::need;
	uint32_t hospital = kNoHospital;
};

struct HospitalStats {
	std::array<uint64_t, size_t(HospitalEventKind::count)> events{};
	uint64_t max_waiting = 0;  // наибольшая очередь на койку
	uint64_t wait_s = 0;       // сумма ожиданий от перехода в V до назначения койки
};

class HospitalSim {
public:
	// Все объекты живут, пока жив этот. test копируется; watch — чей журнал вести, log_all — всех.
	Status init(MobilitySim &mobility, DiseaseSim &disease, const HospitalSettings &settings, const std::vector<HospitalSite> &sites,
			const DiseaseTest &test, const uint32_t *home, bool log_all, uint32_t watch);
	void clear() { *this = HospitalSim(); }
	bool active() const { return mobility_ != nullptr; }

	// Граница минуты now: changes — переходы с прошлой границы по (время, ID); detected — житель уже выявлен
	// или его положительный результат в пути.
	// found — сюда добавляются положительные результаты этой границы.
	Status step(uint32_t now, const std::vector<StageRecord> &changes, const std::function<bool(uint32_t)> &detected,
			std::vector<DetectedCase> &found);

	const BedRecord *record(uint32_t id) const;  // nullptr — тяжёлым не был
	const std::vector<BedRecord> &records() const { return records_; }
	// Изолирован после анализа при поступлении. Функция чистая.
	bool isolated(uint32_t id, uint32_t t) const;
	size_t hospitals() const { return sites_.size(); }
	uint32_t building(uint32_t hospital) const { return sites_[hospital].building; }
	uint32_t beds(uint32_t hospital) const { return sites_[hospital].beds; }
	uint32_t free_beds(uint32_t hospital) const { return sites_[hospital].free; }
	uint64_t total_beds() const { return total_beds_; }
	uint64_t busy_beds() const { return total_beds_ - free_; }  // вместе с теми, кого ещё везут
	uint64_t waiting() const { return queue_.size(); }
	const std::array<uint64_t, kBedStates> &counts() const { return counts_; }
	// Занятые койки сходятся с больными, из очереди никто не пропал. Верно на границе минуты.
	bool conserved() const;
	const HospitalStats &stats() const { return stats_; }
	std::vector<HospitalEvent> log() const;  // по (время, житель, вид)
	uint64_t memory_bytes() const;
	uint64_t state_hash() const;

private:
	struct Site {
		uint32_t building = 0;
		uint32_t beds = 0, free = 0;
		RoutePoint pos;
	};
	MobilitySim *mobility_ = nullptr;
	DiseaseSim *disease_ = nullptr;
	const uint32_t *home_ = nullptr;
	DiseaseTest test_;
	uint32_t transfer_s_ = 0, factor_ = 65536;
	bool log_all_ = false;
	uint32_t watch_ = kNoEvent;
	std::vector<Site> sites_;
	uint64_t total_beds_ = 0, free_ = 0;
	std::vector<BedRecord> records_;
	std::unordered_map<uint32_t, uint32_t> index_;  // житель → запись
	std::set<std::pair<uint32_t, uint32_t>> queue_;  // ждущие койку: (время перехода в V, житель)
	std::map<uint32_t, std::vector<uint32_t>> arrivals_, results_;  // граница → записи
	std::array<uint64_t, kBedStates> counts_{};
	std::vector<HospitalEvent> log_;
	HospitalStats stats_;

	void set_state(BedRecord &r, BedState state);
	void note(uint32_t time, const BedRecord &r, HospitalEventKind kind);
	void take_changes(const std::vector<StageRecord> &changes, std::vector<HospitalMove> &moves);
	void assign(uint32_t now);
	Status admit(uint32_t now, const std::function<bool(uint32_t)> &detected, std::vector<HospitalMove> &moves);
};

} // namespace mesim
