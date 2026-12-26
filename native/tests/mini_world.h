#pragma once

// Мини-город пакета (tests/fixtures/sim_mini) с населением, местами, расписаниями и планами — общий для
// тестов расписаний и заражения.

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "mesim/assignment.h"
#include "mesim/city_data.h"
#include "mesim/mobility.h"
#include "mesim/population.h"
#include "mesim/route_network.h"
#include "mesim/schedule.h"
#include "mesim/session_trips.h"
#include "mesim/trip_planner.h"

namespace mesim {
namespace mini_world {

constexpr uint64_t kSeed = 20261019;

struct World {
	CityData city;
	RouteNetwork net;
	TripPlanner planner;
	Population population;
	Places places;
	PlacesInput places_input;
	VisitCandidates visits;
	FleetParams fleet;
	CrowdingParams crowding;
	ScheduleParams params;
	SessionTrips trips;
	TemplateSchedule schedule;
	std::vector<TripRequest> requests;
	std::vector<double> retail;
	PopulationInput population_input;
	std::string places_key;  // ключ хранилища мест — до назначения
};

inline bool build_world(const std::string &fixture, World &w) {
	Status st = load_city_package(fixture, w.city);
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return false;
	}
	PopulationInput &pin = w.population_input;
	bool ok = population_input_from_city(w.city, pin).ok() && build_route_network(w.city, w.net).ok() &&
			w.planner.build(w.net).ok() && places_input_from_city(w.city, w.places_input).ok() &&
			generate_population(pin, PopulationParams(), 20261013, w.population).ok() &&
			fleet_params_from_city(w.city, w.fleet, w.crowding).ok();
	if (!ok) {
		return false;
	}
	// Тестовые настройки: мини-город мал, и с параметрами пакета все ходят пешком. Короткий предел
	// пешей поездки и малая вместимость рейсов задействуют транспорт, очереди, отмены и учёт загрузки.
	w.net.params.walk_only_max_s = 240;
	for (uint32_t &c : w.fleet.capacity) {
		c = 3;  // с разбросом начала работы 7:30–10:30 (#69) при 4 отмен уже нет
	}
	AssignmentReport rep;
	PlaceParams pp;
	w.places_key = places_store_key("sim_mini", w.population, pp, kSeed);
	if (!assign_places(w.places_input, w.planner, pp, kSeed, w.population, w.places, rep).ok()) {
		return false;
	}
	std::vector<uint8_t> has(w.net.buildings, 0);
	for (size_t id = 0; id < w.population.persons(); ++id) {
		has[w.population.home[id]] = 1;
	}
	w.retail.assign(w.net.buildings, 0.0);
	for (uint32_t b = 0; b < w.net.buildings; ++b) {
		w.retail[b] = w.places_input.shares[b][2];
	}
	return build_visit_candidates(w.net, w.places_input.floor_area_m2, w.retail, has, w.params, w.visits).ok() &&
			session_residents(w.net, w.population, w.places, w.trips).ok();
}

// Расписание и регулярные поездки сессии: запросы, планы с учётом загрузки.
inline bool plan_world(World &w, PathCache &cache, CrowdingReport &report, uint8_t start_weekday, uint32_t horizon) {
	if (!w.schedule.init(w.population, w.trips.pop, w.visits, w.params, kSeed, start_weekday, horizon).ok()) {
		return false;
	}
	if (!session_requests(w.net, w.schedule, w.trips, w.requests).ok()) {
		return false;
	}
	PlanStats stats;
	const Status st = plan_with_crowding(w.net, w.planner, w.requests, w.trips.plans, cache, w.fleet, w.crowding, PlanOptions(),
			report, stats);
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return false;
	}
	w.trips.refresh();
	return true;
}

} // namespace mini_world
} // namespace mesim
