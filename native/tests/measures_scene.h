#pragma once

// Объект measures сцен measures_* (#141): настройки, работники и команды указов. Числа списков сверяет эталон.

#include "mesim/measures.h"
#include "scene_loader.h"

namespace mesim {
namespace scene_test {

inline Command decree(uint32_t t, uint32_t kind, Measure m, uint8_t places = 0) {
	return { int64_t(t), kind, uint32_t(m), int64_t(places) };
}

inline Measure measure_of(const std::string &name) {
	return name == "masks" ? Measure::masks : Measure::remote;
}

inline uint8_t places_of(const json::Value *names) {
	uint8_t places = 0;
	for (size_t i = 0; names != nullptr && i < names->items.size(); ++i) {
		const std::string &n = names->items[i].string;
		places |= n == "collective" ? kMaskCollective : n == "visit" ? kMaskVisit : kMaskRide;
	}
	return places;
}

template <size_t N>
void fill(const json::Value *v, std::array<double, N> &out) {
	for (size_t i = 0; v != nullptr && i < std::min(N, v->items.size()); ++i) {
		out[i] = dnum(&v->items[i]);
	}
}

inline MeasureSettings scene_measures(const json::Value &v) {
	MeasureSettings s;
	fill(v.get("compliance"), s.compliance);
	fill(v.get("masks")->get("capability"), s.mask_capability);
	fill(v.get("remote")->get("eligible"), s.remote_eligible);
	s.grace_days = uint32_t(inum(v.get("fatigue")->get("grace_days")));
	s.fatigue_per_day = dnum(v.get("fatigue")->get("per_day"));
	s.fatigue_floor = dnum(v.get("fatigue")->get("floor"));
	s.mask_source = dnum(v.get("masks")->get("source_factor"));
	s.mask_receiver = dnum(v.get("masks")->get("receiver_factor"));
	s.budget_start = dnum(v.get("budget")->get("start"));
	s.budget_income = dnum(v.get("budget")->get("income"));
	for (const char *name : { "masks", "remote" }) {
		const size_t m = size_t(measure_of(name));
		s.prepare_h[m] = uint32_t(inum(v.get(name)->get("prepare_h")));
		s.price[m] = { dnum(&v.get("budget")->get(name)->items[0]), dnum(&v.get("budget")->get(name)->items[1]) };
	}
	s.estimate_sample = uint32_t(inum(v.get("estimate_sample")));
	return s;
}

inline std::vector<uint8_t> scene_workers(const json::Value &measures, size_t persons) {
	std::vector<uint8_t> worker(persons, 0);
	for (const json::Value &id : measures.get("remote")->get("workers")->items) {
		worker[size_t(inum(&id))] = 1;
	}
	return worker;
}

inline std::vector<Command> scene_decrees(const json::Value &measures) {
	std::vector<Command> out;
	for (const json::Value &d : measures.get("decrees")->items) {
		out.push_back(decree(uint32_t(inum(d.get("time_s"))), d.get("action")->string == "issue" ? kCommandDecree : kCommandRepeal,
				measure_of(d.get("measure")->string), places_of(d.get("places"))));
	}
	return out;
}

} // namespace scene_test
} // namespace mesim
