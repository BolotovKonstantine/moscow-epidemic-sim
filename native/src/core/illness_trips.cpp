#include "mesim/illness_trips.h"

#include <cmath>

#include "mesim/rng.h"

namespace mesim {

Status IllnessTrips::init(const DiseaseSim &disease, const StayHomeSettings &settings, uint64_t seed, const uint16_t *profile,
		size_t persons) {
	disease_ = nullptr;
	if (persons != disease.persons()) {
		return Status::error(StatusCode::invalid_argument, "Поездки при болезни: число жителей не совпадает");
	}
	uint64_t threshold[kBehaviorLevels][kSocioLevels];  // ⌊P·2³²⌋
	for (int b = 0; b < kBehaviorLevels; ++b) {
		for (int s = 0; s < kSocioLevels; ++s) {
			const double p = settings.behavior[size_t(b)], q = settings.resources[size_t(s)];
			if (!(p >= 0.0 && p <= 1.0 && q >= 0.0 && q <= 1.0)) {
				return Status::error(StatusCode::invalid_argument, "Поездки при болезни: вероятность вне [0, 1]");
			}
			threshold[b][s] = uint64_t(std::floor(p * q * 4294967296.0));
		}
	}
	const uint64_t key = rng_stream_key(seed, RngStream::behavior);
	stays_.assign(persons / 64 + 1, 0);
	for (size_t id = 0; id < persons; ++id) {
		if (profile[id] >= kProfileCount) {
			return Status::error(StatusCode::invalid_argument, "Поездки при болезни: неизвестный профиль жителя");
		}
		const ProfileCodes codes = decode_profile(profile[id]);
		RngDraws draws(key, uint32_t(id), 0, 0);
		if (draws.next_u32() < threshold[codes.behavior][codes.socio]) {
			stays_[id >> 6] |= uint64_t(1) << (id & 63);
		}
	}
	disease_ = &disease;
	return Status::success();
}

TripDecision IllnessTrips::decide(uint32_t id, TripKind kind, uint32_t t) const {
	if (disease_ == nullptr) {
		return TripDecision::go;
	}
	const Stage stage = disease_->stage_at(id, t);
	if (stage == Stage::D) {
		return TripDecision::never;
	}
	const bool from_home = kind == TripKind::outbound || kind == TripKind::visit;
	const bool stay = stage == Stage::V || stage == Stage::H || (stage == Stage::Is && stays_home(id));
	if (kind == TripKind::clinic) {  // к врачу едут и те, кто остаётся дома, но не выздоровевшие и не тяжёлые
		return stage == Stage::Is ? TripDecision::go : TripDecision::skip;
	}
	return from_home && stay ? TripDecision::skip : TripDecision::go;
}

} // namespace mesim
