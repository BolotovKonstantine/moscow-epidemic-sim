#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <set>
#include <utility>
#include <vector>

#include "mesim/buffer.h"
#include "mesim/disease.h"
#include "mesim/presence.h"
#include "mesim/status.h"

// Заражение по группам присутствия (#113, docs/infection.md): риск группы копится между событиями,
// житель сравнивает набранное с личным порогом, секунда заражения и источник находятся по истории
// группы. Попарного перебора нет. Результат не зависит от числа потоков, порций и частоты проверок и
// совпадает с эталоном game/sim/disease/disease_reference.gd.

namespace mesim {

class WorkerPool;

constexpr double kMaxContactRate = 10.0;  // β·c, 1/ч
constexpr uint32_t kNoSource = 0xFFFFFFFFu;

struct TransmissionOptions {
	std::array<double, kPresenceKinds> rate_per_h{};  // β·c по виду группы, 0..10 — game_setting
	uint32_t sweep_s = 3600;            // проверка порога у присутствующих; кратно минуте, не длиннее суток
	size_t history_limit = size_t(4) << 20;  // записей истории, после которых проверка идёт раньше срока
	bool log_all = false;               // все заражения (малые сцены)
	uint32_t watch = kNoSource;         // в журнал — заражение этого жителя и все, где источник он
	bool keep_origins = false;          // для каждого заражённого — когда, кем и где (origin())
	// Множители маски, 0–1 (docs/measures.md#маски): вклад заразного и риск восприимчивого в маске.
	double mask_source = 1.0, mask_receiver = 1.0;
};

struct InfectionRecord {
	uint32_t time = 0, id = 0;
	uint32_t source = kNoSource;  // у нулевого пациента источника нет
	PresencePlace place;          // a == kNoGroup — вне групп
};

struct TransmissionStats {
	std::array<uint64_t, kPresenceKinds> infections{};  // без нулевых пациентов
	uint64_t seeds = 0;
	uint64_t events = 0;       // входов и выходов
	uint64_t sweeps = 0;
	uint64_t violations = 0;   // нарушения инвариантов (0 — норма)
	double events_s = 0.0;     // время: переходы стадий и события, проверка всех, разбор заражений
	double sweep_s = 0.0;
	double resolve_s = 0.0;
};

class TransmissionSim : public PresenceObserver {
public:
	TransmissionSim();
	~TransmissionSim() override;
	TransmissionSim(const TransmissionSim &) = delete;
	TransmissionSim &operator=(const TransmissionSim &) = delete;

	// disease — с keep_changes и тем же временем, что у движения; view, disease и pool должны жить, пока
	// жив расчёт. Состав групп на старте берётся из view.
	Status init(const PresenceView &view, DiseaseSim &disease, const DiseaseParams &params, uint64_t seed,
			WorkerPool &pool, const TransmissionOptions &options);

	// Нулевой пациент на текущее время (между окнами).
	Status infect(uint32_t id, bool without_latent);

	// Кто в масках (бит на жителя) и в каких видах групп (биты PresenceKind) с текущего времени: прежний
	// риск засчитывается по прежним множителям. Дома масок нет. Между окнами, раньше событий этой секунды.
	Status set_masks(uint8_t kinds, const std::vector<uint64_t> &who);

	// Продвигает и болезнь до end.
	Status on_window(uint32_t begin, uint32_t end, const std::vector<const std::vector<PresenceEvent> *> &events) override;

	const TransmissionStats &stats() const { return stats_; }
	std::vector<InfectionRecord> log() const;  // по (время, житель)
	// Заражение жителя (keep_origins); false — не заражён или записи не ведутся.
	bool origin(uint32_t id, InfectionRecord &out) const;
	uint64_t memory_bytes() const;
	// Состав всех групп сходится с view (малые сцены и тесты).
	bool groups_consistent() const;

private:
	struct Group {  // накопленный риск на время t, 2⁻³²
		uint64_t risk = 0;
		uint32_t t = 0;
		uint32_t sources = 0;  // сумма заразности присутствующих, 1/1024
		uint32_t present = 0;
		uint32_t last = 0;     // последняя запись истории; раньше Shard::base — истории нет
	};
	// Изменение группы: вход, выход или смена стадии присутствующего.
	struct Change {
		uint32_t id = 0, group = 0, t = 0;
		int16_t sources = 0;
		int8_t present = 0;
		uint8_t susceptible = 0;
	};
	struct Past {  // запись истории группы
		uint32_t previous = 0, id = 0, t = 0;
		int16_t sources = 0;
		int8_t present = 0;
	};
	// Вход или выход восприимчивого в группе с риском: доля риска жителя в этот момент.
	struct Passage {
		uint32_t id = 0, group = 0, t = 0;
		bool enter = false;
		uint64_t gain = 0;
	};
	struct Shard {
		std::vector<Past> history;
		uint32_t base = 1;  // номер первой записи history
		std::set<std::pair<uint32_t, uint32_t>> visitors;  // (здание посещения, заразный в нём)
		std::vector<Passage> passages;
	};
	struct Found {  // риск жителя дошёл до порога
		uint32_t id = 0, group = kNoGroup;
		uint64_t need = 0;  // доля риска группы, на которой это случилось
		uint32_t t = 0, source = kNoSource;
		bool ok = false;
	};
	struct alignas(128) Lane {
		std::vector<std::vector<Change>> bins;  // по Shard
		std::vector<Change> ordered;
		std::vector<PresenceEvent> marked;
		std::vector<Found> found;
		std::vector<uint32_t> buffer;
		std::vector<PresentRider> riders;
		uint64_t violations = 0;
	};

	struct Origin {
		uint32_t time = 0, source = kNoSource;
		uint32_t place = 0;      // PresenceKind << 30 | семья, коллектив, здание или номер рейса
		uint32_t route = kNoGroup;
		uint32_t day_wagon = 0;  // сутки рейса << 8 | вагон
	};

	const PresenceView *view_ = nullptr;
	DiseaseSim *disease_ = nullptr;
	WorkerPool *pool_ = nullptr;
	DiseaseParams params_;
	TransmissionOptions options_;
	PresenceLayout layout_;
	std::array<uint32_t, kPresenceKinds> rate_{};  // 2⁻³² в секунду
	uint64_t key_ = 0;
	uint8_t mask_kinds_ = 0;
	std::vector<uint64_t> masks_;
	uint32_t mask_source_ = kDiseaseUnit, mask_receiver_ = kDiseaseUnit;  // 1/1024
	uint32_t now_ = 0;
	uint32_t next_sweep_ = 0;
	uint32_t sweep_every_ = 0;
	std::vector<Group> groups_;
	std::unique_ptr<std::atomic<uint32_t>[]> left_;  // порог минус набранное, 2⁻²⁶, по модулю 2³²
	size_t persons_ = 0;
	std::vector<uint64_t> marks_;  // биты жителей; между шагами пусты
	std::vector<Shard> shards_;
	std::vector<Lane> lanes_;
	std::vector<InfectionRecord> log_;
	Buffer<uint32_t> origin_of_;  // номер записи origins_ + 1; 0 — не заражён
	std::deque<Origin> origins_;  // в порядке обнаружения; растёт без копирования
	TransmissionStats stats_;

	static uint32_t shard_of(uint32_t group);
	uint32_t slope(const Group &g, uint32_t group) const;
	void touch(Group &g, uint32_t group, uint32_t t) const;
	uint64_t gain(uint32_t id, uint32_t group, uint64_t risk) const;
	bool masked(uint32_t id, uint32_t group) const {
		return mask_kinds_ != 0 && (masks_[id >> 6] >> (id & 63) & 1) != 0 && (mask_kinds_ >> int(layout_.kind(group)) & 1) != 0;
	}
	uint32_t susceptibility(uint32_t id, uint32_t group) const;
	uint32_t source_of(uint32_t id, uint32_t group, uint32_t infectiousness) const;
	uint64_t risk_at(const Group &g, uint32_t group, uint32_t t) const;
	bool has_history(const Group &g, const Shard &s) const { return g.last >= s.base; }
	void remember(Shard &s, Group &g, const Change &c) const;
	void apply(Shard &s, Group &g, const Change &c) const;
	bool marked(uint32_t id) const { return (marks_[id >> 6] >> (id & 63) & 1) != 0; }
	void mark(uint32_t id, bool on);

	void bin(Lane &lane, const PresenceEvent &e, uint32_t infectiousness, bool susceptible, bool dead);
	void split_marked(std::vector<StageRecord> &changes);
	void run_shard(Lane &lane, uint32_t shard, uint32_t begin);
	void check_passed(Lane &lane, const Shard &shard) const;
	int32_t left_now(uint32_t id, uint32_t group, uint64_t &gained) const;
	void locate(std::vector<Found> &found);
	void resolve(Found &f, std::vector<uint32_t> &members) const;
	Status infect_found(bool passed);
	void record(const InfectionRecord &r);
	Status sweep();
	void clear_rides(uint32_t day);
};

} // namespace mesim
