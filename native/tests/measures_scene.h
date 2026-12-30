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
	return name == "masks" ? Measure::masks : name == "remote" ? Measure::remote : Measure::cordon;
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
	s.loss_factor = v.get("budget")->get("loss_factor") != nullptr ? dnum(v.get("budget")->get("loss_factor")) : 0.0;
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

inline CordonSettings scene_cordon(const json::Value &c) {
	CordonSettings s;
	s.pass = dnum(c.get("pass"));
	s.service_s = uint32_t(inum(c.get("service_s")));
	s.patience_h = dnum(c.get("patience_h"));
	s.prepare_h = uint32_t(inum(c.get("prepare_h")));
	s.post_prepare_h = dnum(c.get("post_prepare_h"));
	s.area_min_km2 = dnum(&c.get("area_m2")->items[0]) / 1.0e6;
	s.area_max_km2 = dnum(&c.get("area_m2")->items[1]) / 1.0e6;
	s.max_zones = uint32_t(inum(c.get("max_zones")));
	s.max_posts = uint32_t(inum(c.get("max_posts")));
	s.zone = { dnum(&c.get("intro")->items[0]), dnum(&c.get("daily")->items[0]) };
	s.post = { dnum(&c.get("intro")->items[1]), dnum(&c.get("daily")->items[1]) };
	s.new_post = dnum(c.get("new_post"));
	return s;
}

// Команды сцены; зоны кордонов предлагаются в sim, улицы постов — рёбра сцены движения moves.
inline std::vector<Command> scene_decrees(const json::Value &measures, MeasuresSim *sim = nullptr, const json::Value *moves = nullptr) {
	std::vector<Command> out;
	auto street = [&](const json::Value &edge) {
		const json::Value &e = moves->get("road_edges")->items[size_t(inum(&edge))];
		return std::make_pair(uint32_t(inum(e.get("from"))), uint32_t(inum(e.get("to"))));
	};
	for (const json::Value &d : measures.get("decrees")->items) {
		const uint32_t t = uint32_t(inum(d.get("time_s")));
		const std::string &action = d.get("action")->string;
		const Measure m = measure_of(d.get("measure")->string);
		if (m != Measure::cordon) {
			out.push_back(decree(t, action == "issue" ? kCommandDecree : kCommandRepeal, m, places_of(d.get("places"))));
			continue;
		}
		Command c;
		c.time = t;
		if (action == "issue") {
			Polygon points;
			std::vector<std::pair<uint32_t, uint32_t>> streets;
			for (const json::Value &p : d.get("polygon")->items) {
				points.push_back(RoutePoint{ dnum(&p.items[0]), dnum(&p.items[1]) });
			}
			for (const json::Value &e : d.get("posts")->items) {
				streets.push_back(street(e));
			}
			uint32_t index = UINT32_MAX;
			const Status st = sim->propose_cordon(points, streets, index);
			if (!st.ok()) {
				std::fprintf(stderr, "%s\n", st.message.c_str());
			}
			c.kind = kCommandCordon;
			c.value = index;
		} else {
			c.target = uint32_t(inum(d.get("decree")));
			c.kind = action == "repeal" ? kCommandCordonRepeal : action == "add_post" ? kCommandCordonPost : kCommandCordonPostOff;
			if (action == "add_post") {
				const auto [a, b] = street(*d.get("edge"));
				c.value = int64_t(uint64_t(a) << 32 | b);
			} else if (action == "remove_post") {
				c.value = inum(d.get("post"));
			}
		}
		out.push_back(c);
	}
	return out;
}

} // namespace scene_test
} // namespace mesim
