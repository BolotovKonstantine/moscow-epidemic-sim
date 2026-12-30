#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "mesim/disease.h"
#include "mesim/hospital.h"
#include "mesim/illness_trips.h"
#include "mesim/mobility.h"
#include "mesim/population.h"
#include "mesim/presence.h"
#include "mesim/status.h"

// Обращение к врачу (#116, docs/medicine.md): заболевший с симптомами записывается в ближайшую к дому
// поликлинику, ждёт приёма в общей очереди, едет на него обычной поездкой, сдаёт анализ и при
// положительном результате выявлен и может изолироваться. Запись, выявление и изоляция — отдельные
// флаги, не стадии. Решения принимаются между окнами на границах минут по порядку (время, ID), поэтому
// от числа потоков не зависят. Больница (#117, hospital.h) решает после врачей той же границы. На сценах
// tests/scenarios/clinic_* и hospital_* совпадает с эталоном game/sim/disease/medicine_reference.gd.

namespace mesim {

class CityData;

// Все числа — game_setting.
struct MedicineSettings {
	StayHomeSettings seek_care{ { { 0.4, 0.6, 0.8, 0.9 } }, { { 0.8, 0.9, 1.0, 1.0 } } };
	std::array<double, kDurationQuantiles> seek_delay_h{};
	std::array<double, kDurationQuantiles> result_delay_h{};
	double clinic_visits_per_1000 = 2.0;  // приёмов в рабочий день на 1000 прикреплённых; у поликлиники не меньше 1
	uint32_t clinic_open_h = 8, clinic_close_h = 20;
	uint32_t visit_min = 30;
	uint32_t arrive_early_min = 15;  // с каким запасом выезжают; пришедший к началу приёма уже опоздал
	uint32_t booking_lead_h = 2;     // ближайший приём — не раньше
	double test_sensitivity = 1.0;
	uint32_t isolation_days = 7;
	StayHomeSettings isolation;      // не меньше stay_home болезни по каждому множителю
	bool has_hospitals = false;      // без больниц тяжёлым никто не помогает
	HospitalSettings hospital;
	bool has_reports = false;        // без отчётов мэр ничего не видит
	double report_delay_h = 0.0;     // от результата или смерти до отчёта мэру
};

Status check_medicine_settings(const MedicineSettings &settings, const StayHomeSettings &stay_home);

// Здания поликлиник пакета (учреждения вида clinic) в порядке таблицы; учреждение без здания — в ближайшем.
Status clinics_from_city(const CityData &city, const RouteNetwork &net, std::vector<uint32_t> &buildings);

enum class CareState : uint8_t {
	waiting,     // обратится или ждёт новой записи после пропуска
	booked,      // записан
	travelling,  // выехал на приём
	tested,      // был на приёме, ждёт результата
	done,        // результат получен
	closed,      // запись отменена (выздоровел, стал тяжёлым) или доехать нельзя
	count
};
constexpr int kCareStates = static_cast<int>(CareState::count);
const char *care_state_name(CareState state);

struct CareRecord {
	uint32_t id = 0;
	uint32_t clinic = 0;            // номер поликлиники (MedicineSim::clinic_building)
	uint32_t booked = kNoEvent;     // время последней записи
	uint32_t slot = kNoEvent;       // начало приёма
	uint32_t depart = kNoEvent;
	uint32_t result = kNoEvent;     // секунда результата; положительный — выявление
	uint32_t isolated_until = 0;    // изоляция — [result, isolated_until)
	uint16_t missed = 0;
	CareState state = CareState::waiting;
	bool positive = false;
};

// Порядок — порядок записей одного жителя в одну секунду (EVENTS эталона).
enum class CareEventKind : uint8_t { miss, visit, negative, positive, cancel, book, no_path, count };
const char *care_event_name(CareEventKind kind);

struct CareEvent {
	uint32_t time = 0, id = 0;
	CareEventKind kind = CareEventKind::book;
	uint32_t clinic = 0;
	uint32_t slot = kNoEvent;  // только book
};

struct MedicineStats {
	std::array<uint64_t, size_t(CareEventKind::count)> events{};
	uint64_t seekers = 0;      // решили обратиться
	uint64_t isolated = 0;     // выявленных, соблюдающих изоляцию
	uint64_t max_waiting = 0;  // наибольшая очередь всех поликлиник
	double plan_s = 0.0;       // время расчёта путей на приём (замер, на результат не влияет)
	double step_s = 0.0;       // время всей медицины, вместе с plan_s
};

struct MedicineOptions {
	uint8_t start_weekday = 0;  // 0 — понедельник
	bool log_all = false;       // журнал всех (малые сцены)
	uint32_t watch = kNoEvent;  // журнал этого жителя
};

class MedicineSim : public PresenceObserver, public TripGate {
public:
	// inner — расчёт заражения: получает окна движения раньше медицины и ведёт болезнь. disease — с
	// keep_changes. trips — решения больных о поездках (#114). Все живут, пока жив этот объект;
	// profile (номер профиля жителя) и home нужны всё время. hospitals — если больницы есть в settings.
	Status init(MobilitySim &mobility, DiseaseSim &disease, const IllnessTrips &trips, PresenceObserver &inner,
			const MedicineSettings &settings, const StayHomeSettings &stay_home, uint64_t seed, const uint16_t *profile,
			const uint32_t *home, const uint8_t *car, const std::vector<uint32_t> &clinics, const std::vector<HospitalSite> &hospitals,
			const MedicineOptions &options);

	Status on_window(uint32_t begin, uint32_t end, const std::vector<const std::vector<PresenceEvent> *> &events) override;
	// К решению по болезни: в день приёма и в изоляции из дома не ездят на работу и посещения.
	TripDecision decide(uint32_t id, TripKind kind, uint32_t t) const override;

	const CareRecord *record(uint32_t id) const;  // nullptr — не обращался
	const std::vector<CareRecord> &records() const { return records_; }
	size_t clinics() const { return clinic_.size(); }
	uint32_t clinic_building(uint32_t clinic) const { return clinic_[clinic].building; }
	uint32_t clinic_capacity(uint32_t clinic) const { return clinic_[clinic].capacity; }
	uint32_t clinic_of_building(uint32_t building) const { return clinic_of_[building]; }
	const std::array<uint64_t, kCareStates> &counts() const { return counts_; }
	bool conserved() const;  // счётчики сходятся с записями, никто из обратившихся не потерян
	const MedicineStats &stats() const { return stats_; }
	const HospitalSim &hospital() const { return hospital_; }
	const CaseReports &reports() const { return reports_; }
	// Выявленные: положительный результат получен после приёма или в больнице.
	uint64_t detected() const {
		return stats_.events[size_t(CareEventKind::positive)] + hospital_.stats().events[size_t(HospitalEventKind::positive)];
	}
	std::vector<CareEvent> log() const;  // по (время, житель, вид)
	uint64_t memory_bytes() const;
	uint64_t state_hash() const;

private:
	// Порядок видов — порядок внутри одной границы минуты.
	enum class Step : uint8_t { change, result, check, book, replan, depart };
	struct Event {
		uint32_t boundary = 0;
		Step step = Step::change;
		uint32_t time = 0;
		uint32_t index = 0;  // запись
		uint32_t id = 0;
		bool operator>(const Event &o) const;
	};
	struct Clinic {
		uint32_t building = 0;
		uint32_t capacity = 1;
		uint32_t day = 0, next = 0;  // первый ещё не выданный приём
	};

	MobilitySim *mobility_ = nullptr;
	const DiseaseSim *disease_ = nullptr;
	const IllnessTrips *trips_ = nullptr;
	PresenceObserver *inner_ = nullptr;
	const uint32_t *home_ = nullptr;
	const uint8_t *car_ = nullptr;
	MedicineOptions options_;
	uint64_t key_ = 0;
	std::array<uint64_t, size_t(kBehaviorLevels) * kSocioLevels> seek_{};
	std::array<uint32_t, kDurationQuantiles> seek_delay_{};
	DiseaseTest test_;
	HospitalSim hospital_;
	CaseReports reports_;
	std::vector<DetectedCase> found_;  // положительные результаты этой границы
	uint32_t open_s_ = 0, close_s_ = 0, visit_s_ = 0, early_s_ = 0, lead_s_ = 0;
	std::vector<Clinic> clinic_;
	std::vector<uint32_t> clinic_of_;  // здание → ближайшая поликлиника; без жителей — kRouteNone
	std::vector<CareRecord> records_;
	std::vector<uint32_t> index_;  // хеш-таблица ID → запись + 1, степень двойки, не заполнена и наполовину
	std::array<uint64_t, kCareStates> counts_{};
	std::vector<Event> events_;    // куча
	struct TripPair {
		TripPlan there, back;
	};
	uint32_t cordon_seen_ = kNoEvent;  // смена кордона, после которой выезды уже пересчитаны
	std::unordered_map<uint32_t, TripPair> plans_;  // запись → пути назначенного приёма до выезда
	std::vector<StageRecord> changed_;  // переходы с прошлой границы минуты
	std::vector<CareEvent> log_;
	MedicineStats stats_;

	size_t slot_of(uint32_t id) const;
	uint32_t add_record(uint32_t id);
	void push(uint32_t boundary, Step step, uint32_t time, uint32_t index);
	void set_state(CareRecord &r, CareState state);
	void note(uint32_t time, const CareRecord &r, CareEventKind kind, uint32_t slot = kNoEvent);
	uint32_t next_visit(Clinic &clinic, uint32_t earliest) const;
	uint32_t draw(uint32_t id, uint32_t n) const;
	void take_changes(uint32_t now);
	void check_visit(uint32_t now, uint32_t index);
	Status book(uint32_t now, const std::vector<Event> &batch);
	Status replan(uint32_t now);
	Status depart(const std::vector<Event> &batch);
	void report(uint32_t now);
	Status step(uint32_t now);
};

} // namespace mesim
