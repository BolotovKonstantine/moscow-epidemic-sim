#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <unordered_map>
#include <vector>

#include "mesim/buffer.h"
#include "mesim/status.h"

// Состояние болезни каждого жителя и переходы между стадиями (#112, docs/infection.md): течение
// разыгрывается от (житель, номер розыгрыша), поэтому план переходов не хранится — следующий переход
// вычисляется при текущем. Кого и когда заразить, решает расчёт групп присутствия (#113), кого положить в
// больницу — медицина (#117, hospital.h). На сцене tests/scenarios/infection_mini переходы совпадают с эталоном #111.

namespace mesim {

class MinuteWheel;
class WorkerPool;

enum class Stage : uint8_t { S, E, Ip, Ia, Is, V, H, R, D, count };
constexpr int kStages = static_cast<int>(Stage::count);
const char *stage_name(Stage stage);
// Переход разрешён моделью (docs/model.md#состояния-болезни).
bool stage_transition_allowed(Stage from, Stage to);

constexpr int kDurationQuantiles = 11;  // 0, 10, …, 100 %
constexpr int kHealthProfilesMax = 16;
constexpr uint32_t kDiseaseUnit = 1024;  // заразность и восприимчивость 1,0

// Длительность по квантилям 0, 10, …, 100 % с линейной интерполяцией, r — 32 бита розыгрыша.
uint32_t quantile_duration(const std::array<uint32_t, kDurationQuantiles> &q, uint32_t r);

enum class CourseDuration : uint8_t { latent, presymptomatic, asymptomatic, symptomatic, to_severe, severe, count };
constexpr int kCourseDurations = static_cast<int>(CourseDuration::count);

// Настройки болезни в единицах сценария — game_setting.
struct DiseaseSettings {
	std::array<std::array<double, kDurationQuantiles>, kCourseDurations> durations_h{};
	std::array<double, kStages> infectiousness{};  // 0..4; ненулевая только у Ip, Ia, Is, V
	struct Health {
		double susceptibility = 1.0;  // 0..4
		double p_symptomatic = 0.0;
		double p_severe = 0.0;  // среди заболевших с симптомами
		double p_death = 0.0;   // среди тяжёлых
	};
	std::vector<Health> health;  // 1..kHealthProfilesMax
};

// То же в целых единицах ядра.
struct DiseaseParams {
	std::array<std::array<uint32_t, kDurationQuantiles>, kCourseDurations> duration_s{};
	std::array<uint16_t, kStages> infectiousness{};
	struct Health {
		uint32_t susceptibility = kDiseaseUnit;
		uint64_t symptomatic = 0, severe = 0, death = 0;  // пороги ⌊P·2³²⌋
	};
	std::array<Health, kHealthProfilesMax> health{};
	uint32_t health_count = 0;
};

// Проверка диапазонов и перевод; min_latent_s — период проверки порога заражения (#113): латентный
// период не может быть короче.
Status make_disease_params(const DiseaseSettings &settings, uint32_t min_latent_s, DiseaseParams &out);

// Личный порог риска −ln((r + 1) / 2³²) в единицах 2⁻²⁶, целыми числами; не меньше 1.
uint32_t infection_risk_limit(uint32_t r);
uint32_t infection_risk_limit(uint64_t transmission_key, uint32_t id);

// Стадия после stage без больницы: ветки течения не зависят от времени. У S, R, D и H — та же стадия.
Stage next_stage(const DiseaseParams &params, uint64_t course_key, uint32_t id, uint32_t health, Stage stage);

struct StageChange {
	Stage to = Stage::S;
	uint32_t time = 0xFFFFFFFFu;  // kNoEvent — переходов больше нет
};

// Следующий переход жителя, вошедшего в стадию stage в момент t. Чистая функция.
StageChange next_stage_change(const DiseaseParams &params, uint64_t course_key, uint32_t id, uint32_t health,
		Stage stage, uint32_t t);

// Порог смерти при лечении (docs/medicine.md#исход-тяжёлой-болезни): death — порог без помощи, factor —
// доля риска в больнице в единицах 2⁻¹⁶, waited — сколько из total секунд тяжёлого периода прошло без койки.
uint64_t treated_death(uint64_t death, uint32_t factor, uint32_t waited, uint32_t total);

struct StageRecord {
	uint32_t time = 0, id = 0;
	Stage from = Stage::S, to = Stage::S;
};

// Переходы одних суток по их времени — истинный ряд (#118): entered[E] — заражения, entered[D] — смерти.
struct DiseaseDay {
	std::array<uint64_t, kStages> entered{};
	std::array<uint64_t, kStages> left{};
};

struct DiseaseOptions {
	unsigned threads = 0;  // 0 — по числу ядер; результат от числа потоков не зависит
	bool log_all = false;  // все переходы (малые сцены)
	bool keep_changes = false;  // хранить переходы последнего advance_to (changes())
	WorkerPool *pool = nullptr;  // общий пул потоков (threads не нужен); должен жить, пока жив расчёт
};

class DiseaseSim {
public:
	DiseaseSim();
	~DiseaseSim();
	DiseaseSim(const DiseaseSim &) = delete;
	DiseaseSim &operator=(const DiseaseSim &) = delete;

	// health — номер профиля каждого из persons жителей; копируется.
	Status init(const DiseaseParams &params, uint64_t seed, const uint8_t *health, size_t persons,
			const DiseaseOptions &options);

	// Заразить восприимчивого в момент t ≤ now(): S → E, а с without_latent (нулевой пациент) сразу
	// и E → Ip. Заражение находится при проверке позже момента t, но до конца латентного периода.
	// invalid_state — житель не в S или его следующий переход уже должен был случиться.
	Status infect(uint32_t id, uint32_t t, bool without_latent = false);

	// Положить в больницу в момент now(): V → H исполнит следующий advance_to первым. onset — когда житель
	// стал тяжёлым, factor — как у treated_death. Время исхода прежнее, меняется только вероятность смерти.
	// invalid_state — житель не в V или исход уже наступает.
	Status admit(uint32_t id, uint32_t onset, uint32_t factor);
	size_t pending_admissions() const { return pending_.size(); }

	uint32_t now() const { return now_; }
	// Исполнить переходы со временем строго меньше t (t ≥ now()).
	Status advance_to(uint32_t t);

	size_t persons() const { return state_.size(); }
	Stage stage(uint32_t id) const { return Stage(state_[id] & 15); }
	// Стадия в момент t ≥ now(), если до него не случится новых заражений и поступлений в больницу:
	// остальные переходы известны. Поступление, уже назначенное admit, учтено.
	Stage stage_at(uint32_t id, uint32_t t) const;
	uint32_t health(uint32_t id) const { return state_[id] >> 4; }
	// kNoEvent — нет. У V это исход: поступление в больницу заранее неизвестно.
	uint32_t next_change(uint32_t id) const { return next_[id]; }
	uint32_t infectiousness(uint32_t id) const { return params_.infectiousness[state_[id] & 15]; }
	const std::array<uint64_t, kStages> &counts() const { return counts_; }
	uint64_t transitions() const { return transitions_; }
	bool conserved() const;  // счётчики стадий сходятся с жителями
	std::vector<StageRecord> log() const;  // по (время, житель, стадия)
	// Переходы жителя раньше now(), если он заражён через infect(id, t, without_latent): течение
	// вычисляется заново, журнал для этого не нужен.
	std::vector<StageRecord> course(uint32_t id, uint32_t t, bool without_latent) const;
	std::vector<StageRecord> changes() const;  // переходы последнего advance_to, порядок любой
	std::vector<DiseaseDay> days() const;  // сутки 0 … сутки now()
	void prefetch(uint32_t id) const {
#if defined(__GNUC__) || defined(__clang__)
		__builtin_prefetch(state_.data() + id);
#else
		(void)id;
#endif
	}
	uint64_t memory_bytes() const;
	uint64_t state_hash() const;  // не зависит от числа потоков и порций

private:
	struct alignas(128) Lane {
		std::array<int64_t, kStages> delta{};
		uint64_t transitions = 0;
		std::vector<StageRecord> log;
		std::vector<StageRecord> changes;
		std::vector<DiseaseDay> days;
	};
	DiseaseParams params_;
	DiseaseOptions options_;
	uint64_t course_key_ = 0;
	uint32_t now_ = 0;
	Buffer<uint8_t> state_;   // стадия | профиль здоровья << 4
	Buffer<uint32_t> next_;   // время следующего перехода
	std::array<uint64_t, kStages> counts_{};
	uint64_t transitions_ = 0;
	std::vector<Lane> lanes_;
	std::unique_ptr<MinuteWheel> wheel_;
	std::unique_ptr<WorkerPool> own_pool_;
	WorkerPool *pool_ = nullptr;
	std::vector<uint32_t> due_;
	// Поступившие в больницу: порог смерти с учётом лечения. Меняется только между окнами.
	struct Admission {
		uint32_t time = 0;
		uint64_t death = 0;
	};
	std::unordered_map<uint32_t, Admission> admitted_;
	std::vector<uint32_t> pending_;  // ждут перехода V → H в now_

	Stage after(uint32_t id, Stage stage) const;  // next_stage с учётом больницы
	// Время у переходов одного жителя растёт, поэтому next_ — это и время текущей записи в колесе.
	void enter(Lane &lane, uint32_t id, Stage to, uint32_t t);
	void run_until(unsigned lane, uint32_t id, uint32_t end);
	void collect();
};

} // namespace mesim
