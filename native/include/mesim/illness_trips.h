#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "mesim/disease.h"
#include "mesim/mobility.h"
#include "mesim/population.h"
#include "mesim/status.h"

// Болезнь меняет поездки (#114, docs/infection.md#болезнь-и-поездки): с симптомами часть жителей остаётся
// дома, тяжёлые из дома не выезжают, умершие новых поездок не начинают. Решение — в момент выезда.

namespace mesim {

// Вероятность остаться дома при симптомах — game_setting: склонность соблюдать меры × возможность
// пропустить день по ресурсам семьи.
struct StayHomeSettings {
	std::array<double, kBehaviorLevels> behavior{ { 0.3, 0.6, 0.85, 0.95 } };
	std::array<double, kSocioLevels> resources{ { 0.6, 0.8, 0.95, 1.0 } };
};

class IllnessTrips : public TripGate {
public:
	// profile — номер общего профиля каждого из persons жителей, не хранится. disease должен жить, пока
	// идёт движение, и продвигаться не дальше его (так делает TransmissionSim).
	Status init(const DiseaseSim &disease, const StayHomeSettings &settings, uint64_t seed, const uint16_t *profile,
			size_t persons);

	TripDecision decide(uint32_t id, TripKind kind, uint32_t t) const override;
	// Останется ли житель дома, если появятся симптомы: одно решение на всю болезнь.
	bool stays_home(uint32_t id) const { return (stays_[id >> 6] >> (id & 63) & 1) != 0; }
	uint64_t memory_bytes() const { return stays_.capacity() * sizeof(uint64_t); }

private:
	const DiseaseSim *disease_ = nullptr;
	std::vector<uint64_t> stays_;  // по биту на жителя
};

} // namespace mesim
