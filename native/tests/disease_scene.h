#pragma once

#include "mesim/disease.h"
#include "scene_loader.h"

namespace mesim {
namespace scene_test {

// Настройки болезни сцен infection_mini и epidemic_mini; квантилей должно быть kDurationQuantiles.
inline DiseaseSettings scene_settings(const json::Value &scene) {
	static const char *const kDurationNames[kCourseDurations] = { "latent", "presymptomatic", "asymptomatic", "symptomatic",
		"to_severe", "severe" };
	DiseaseSettings s;
	for (int d = 0; d < kCourseDurations; ++d) {
		const json::Value *q = scene.get("durations_h")->get(kDurationNames[d]);
		for (int i = 0; q != nullptr && q->items.size() == size_t(kDurationQuantiles) && i < kDurationQuantiles; ++i) {
			s.durations_h[d][i] = dnum(&q->items[i]);
		}
	}
	for (Stage stage : { Stage::Ip, Stage::Ia, Stage::Is, Stage::V }) {
		s.infectiousness[int(stage)] = dnum(scene.get("infectiousness")->get(stage_name(stage)));
	}
	for (const json::Value &h : scene.get("health")->items) {
		s.health.push_back({ dnum(h.get("susceptibility")), dnum(h.get("p_symptomatic")), dnum(h.get("p_severe")), dnum(h.get("p_death")) });
	}
	return s;
}

} // namespace scene_test
} // namespace mesim
