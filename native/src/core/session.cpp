#include "mesim/session.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <set>

#include "json.h"
#include "mesim/assignment.h"
#include "mesim/city_data.h"
#include "mesim/population.h"
#include "mesim/schedule.h"
#include "mesim/session_trips.h"
#include "mesim/trip_planner.h"
#include "mesim/version.h"
#include "mesim/rng.h"
#include "parallel.h"
#include "scenario_disease.h"

// Сессия ядра (#45): та же цепочка подготовки, что у замера benchmarks/schedules (#43, #44), но с
// параметрами из сценария, ходом подготовки и отменой, затем часы сессии и снимки только для чтения.

namespace mesim {

namespace fs = std::filesystem;

namespace {

constexpr size_t kSnapshotChunk = size_t(1) << 16;

Status scenario_error(const std::string &message) {
	return Status::error(StatusCode::format_error, "Сценарий: " + message);
}

// Целая клетка сетки 2 км для координаты в метрах (с округлением вниз и для отрицательных).
int64_t tile_of(double meters) {
	return int64_t(std::floor(meters / double(kSnapshotTileM)));
}

bool is_moving(Whereabouts w) {
	return w == Whereabouts::walk || w == Whereabouts::car || w == Whereabouts::wait || w == Whereabouts::ride ||
			w == Whereabouts::back || w == Whereabouts::post;
}

} // namespace

// ---------- Сценарий ----------

Status parse_scenario(const std::string &text, ScenarioConfig &out) {
	out = ScenarioConfig();
	json::Value root;
	std::string error;
	if (text.size() > kMaxScenarioBytes) {
		return scenario_error("файл больше 1 МиБ");
	}
	if (!json::parse(text.data(), text.size(), root, error)) {
		return scenario_error("неверный JSON: " + error);
	}
	if (!root.is_object()) {
		return scenario_error("ожидается объект");
	}
	static const char *const kKnown[] = { "format", "schema_version", "name", "package", "seed", "start_weekday",
		"interval_s", "days", "journal_ids", "disease", "medicine", "measures" };
	for (const auto &member : root.members) {
		if (std::find_if(std::begin(kKnown), std::end(kKnown), [&](const char *k) { return member.first == k; }) ==
				std::end(kKnown)) {
			return scenario_error("неизвестное поле «" + member.first + "»");
		}
	}
	const json::Value *format = root.get("format");
	if (format == nullptr || !format->is_string() || format->string != "mesim-scenario") {
		return scenario_error("format должен быть «mesim-scenario»");
	}
	const json::Value *schema = root.get("schema_version");
	if (schema == nullptr || !schema->is_integer()) {
		return scenario_error("нет schema_version");
	}
	if (!schema->unsigned_in(1, kScenarioSchemaVersion)) {
		return Status::error(StatusCode::version_mismatch, "Сценарий: версия схемы не поддерживается (ожидается 1–" +
						std::to_string(kScenarioSchemaVersion) + ")");
	}
	if (const json::Value *name = root.get("name")) {
		if (!name->is_string() || name->string.size() > 200) {
			return scenario_error("name — строка до 200 байт");
		}
		out.name = name->string;
	}
	const json::Value *package = root.get("package");
	if (package == nullptr || !package->is_object()) {
		return scenario_error("нет объекта package");
	}
	for (const auto &member : package->members) {
		if (member.first != "id" && member.first != "version") {
			return scenario_error("неизвестное поле package «" + member.first + "»");
		}
	}
	const json::Value *pid = package->get("id");
	if (pid == nullptr || !pid->is_string() || pid->string.empty()) {
		return scenario_error("package.id — непустая строка");
	}
	out.package_id = pid->string;
	if (const json::Value *pver = package->get("version")) {
		if (!pver->is_string() || pver->string.empty()) {
			return scenario_error("package.version — непустая строка (или поле не указано)");
		}
		out.package_version = pver->string;
	}
	const json::Value *seed = root.get("seed");
	if (seed == nullptr || !seed->unsigned_in(0, std::numeric_limits<uint64_t>::max())) {
		return scenario_error("seed — неотрицательное целое");
	}
	out.seed = seed->magnitude;
	if (const json::Value *weekday = root.get("start_weekday")) {
		if (!weekday->unsigned_in(0, kDaysPerWeek - 1)) {
			return scenario_error("start_weekday — 0 (понедельник) … 6 (воскресенье)");
		}
		out.clock.start_weekday = uint8_t(weekday->magnitude);
	}
	if (const json::Value *interval = root.get("interval_s")) {
		if (!interval->unsigned_in(kMinIntervalS, kMaxIntervalS)) {
			return scenario_error("interval_s — от 60 до 3600 с");
		}
		out.clock.interval_s = uint32_t(interval->magnitude);
	}
	Status st = check_clock_config(out.clock);
	if (!st.ok()) {
		return scenario_error(st.message);
	}
	const json::Value *days = root.get("days");
	if (days == nullptr || !days->unsigned_in(1, uint64_t(kMaxSimTime / kSecondsPerDay))) {
		return scenario_error("days — целое от 1 до " + std::to_string(kMaxSimTime / kSecondsPerDay));
	}
	out.days = uint32_t(days->magnitude);
	if (const json::Value *ids = root.get("journal_ids")) {
		if (!ids->is_array() || ids->items.size() > kMaxJournalIds) {
			return scenario_error("journal_ids — массив до 64 ID");
		}
		for (const json::Value &id : ids->items) {
			if (!id.unsigned_in(0, 0x7FFFFFFFu)) {
				return scenario_error("journal_ids — ID жителей от 0 до 2³¹ − 1");
			}
			out.journal_ids.push_back(uint32_t(id.magnitude));
		}
	}
	if (const json::Value *disease = root.get("disease")) {
		if (schema->magnitude < 2) {
			return scenario_error("disease — с версии схемы 2");
		}
		out.has_disease = true;
		st = parse_disease(*disease, out.disease);
		if (!st.ok()) {
			return st;
		}
	}
	if (const json::Value *medicine = root.get("medicine")) {
		if (schema->magnitude < 3) {
			return scenario_error("medicine — с версии схемы 3");
		}
		if (!out.has_disease) {
			return scenario_error("medicine — только вместе с disease");
		}
		out.has_medicine = true;
		st = parse_medicine(*medicine, out.disease.stay_home, out.medicine);
		if (st.ok() && out.medicine.has_hospitals && schema->magnitude < 4) {
			return scenario_error("medicine.beds_per_1000, transfer_h и hospital_death_factor — с версии схемы 4");
		}
		if (st.ok() && out.medicine.has_reports && schema->magnitude < 5) {
			return scenario_error("medicine.report_delay_h — с версии схемы 5");
		}
		if (!st.ok()) {
			return st;
		}
	}
	if (const json::Value *measures = root.get("measures")) {
		if (schema->magnitude < 6) {
			return scenario_error("measures — с версии схемы 6");
		}
		if (!out.has_disease) {
			return scenario_error("measures — только вместе с disease");
		}
		out.has_measures = true;
		st = parse_measures(*measures, out.measures, out.has_cordon, out.cordon);
		if (st.ok() && out.has_cordon && schema->magnitude < 7) {
			return scenario_error("measures.cordon — с версии схемы 7");
		}
		return st;
	}
	return Status::success();
}

Status read_scenario(const std::string &path, ScenarioConfig &out) {
	out = ScenarioConfig();
	std::error_code ec;
	const fs::path p = fs::u8path(path);
	if (!fs::is_regular_file(p, ec)) {
		return Status::error(StatusCode::io_error, "Сценарий: файл не найден: " + path);
	}
	const uintmax_t size = fs::file_size(p, ec);
	if (ec || size > kMaxScenarioBytes) {
		return scenario_error(ec ? "не удалось узнать размер файла" : "файл больше 1 МиБ");
	}
	std::ifstream stream(p, std::ios::binary);
	std::string text(size_t(size), '\0');
	if (!stream || !stream.read(&text[0], std::streamsize(size))) {
		return Status::error(StatusCode::io_error, "Сценарий: не удалось прочитать " + path);
	}
	return parse_scenario(text, out);
}

const char *session_stage_name(SessionStage stage) {
	switch (stage) {
		case SessionStage::idle: return "ожидание";
		case SessionStage::city: return "загрузка пакета";
		case SessionStage::population: return "создание жителей";
		case SessionStage::network: return "сеть маршрутов";
		case SessionStage::places: return "места работы и учёбы";
		case SessionStage::visits: return "посещения";
		case SessionStage::requests: return "расписания";
		case SessionStage::plans: return "регулярные поездки";
		case SessionStage::mobility: return "движение";
		case SessionStage::ready: return "готово";
		case SessionStage::count: break;
	}
	return "?";
}

uint64_t Snapshot::memory_bytes() const {
	uint64_t b = sizeof(Snapshot);
	b += (tile_present.capacity() + tile_moving.capacity()) * sizeof(uint32_t);
	b += point_xy.capacity() * sizeof(float) + point_id.capacity() * sizeof(uint32_t) + point_where.capacity() +
			point_stage.capacity();
	b += patient_care.capacity() * sizeof(CareEvent) + patient_beds.capacity() * sizeof(HospitalEvent) + patient_stages.capacity() * sizeof(StageRecord) +
			patient_infected.capacity() * sizeof(InfectionRecord) + report_days.capacity() * sizeof(ReportDay) +
			decrees.capacity() * sizeof(MayorDecree) + decree_log.capacity() * sizeof(DecreeRecord) + activity.capacity() * sizeof(ActivityDay) +
			disease_days.capacity() * sizeof(DiseaseDay);
	for (const SelectedPerson &p : selected) {
		b += sizeof(SelectedPerson) + p.infection_chain.capacity() * sizeof(uint32_t) + p.stages.capacity() * sizeof(StageRecord) +
				p.journal.capacity() * sizeof(LogRecord) +
				p.trip.geometry.points.capacity() * sizeof(RoutePoint) + p.trip.geometry.legs.capacity() * sizeof(TripLeg) +
				p.trip.geometry.car_arcs.capacity() * sizeof(uint32_t);
	}
	return b;
}

// ---------- Состояние ----------

// Порядок полей — порядок разрушения в обратную сторону: движение снимает закрепления кеша, поэтому
// уничтожается раньше кеша, а расписание и поездки — раньше населения и сети.
struct Session::State {
	ScenarioConfig scenario;
	std::string context;
	Population population;
	RouteNetwork net;
	TripPlanner planner;
	FleetParams fleet;
	CrowdingParams crowding;
	Places places;
	VisitCandidates visits;
	SessionTrips trips;
	TemplateSchedule schedule;
	std::unique_ptr<PathCache> cache;
	Cordons cordons;
	MobilitySim sim;
	// Болезнь считается в пуле потоков движения, поэтому уничтожается раньше него.
	DiseaseSim disease;
	IllnessTrips illness;
	TransmissionSim transmission;
	MedicineSim medicine;
	MeasuresSim measures;
	RemoteWork remote;
	std::vector<ActivityDay> activity;       // закончившиеся сутки (#146)
	std::vector<LostWork::Zone> zone_day;    // последние из них
	LostWork zone_total;
	std::vector<uint32_t> clinics;  // здания поликлиник пакета, если медицина есть в сценарии
	std::vector<HospitalSite> hospitals;
	uint32_t patient = kNoSource;
	std::vector<uint32_t> more_patients;  // остальные нулевые пациенты серии (SessionOptions::patients)
	uint64_t disease_seed = 0;  // seed сценария или SessionOptions::disease_seed
	// Журнал нулевого пациента идёт с начала; без with_disease он выглядит как у обычного выбранного:
	// с границы его команды.
	bool patient_in_scenario = false;  // он есть и в journal_ids
	int64_t patient_asked = -1;
	SimClock clock;
	unsigned threads = 0;
	// Точки привязки для снимков: метры плоскости и клетка сетки участков 2 км.
	int32_t tile_x0 = 0, tile_y0 = 0;
	uint32_t tile_nx = 0, tile_ny = 0;
	std::vector<float> endpoint_xy, stop_xy;
	std::vector<uint32_t> endpoint_tile, stop_tile;
	// Внешние ID для карточки выбранного (#47): номер OSM × 4 + тип (n, w, r) у зданий и остановок,
	// маршрут OSM и номер куска у маршрутов сети. Таблицы пакета после подготовки освобождаются.
	std::vector<uint64_t> building_osm, stop_osm, route_osm;
	std::vector<uint16_t> route_piece;
	std::unique_ptr<RouteWorkspace> ws;  // маршрут выбранных в снимке (поток расчёта)

	std::string endpoint_ref(uint32_t index) const {
		if (index == kRouteNone) {
			return std::string();
		}
		if (index >= net.endpoint_count()) {
			return "post:" + std::to_string((index - net.endpoint_count()) / 2);
		}
		return index < building_osm.size() ? osm_ref(building_osm[index])
										   : "gateway:" + std::to_string(index - net.buildings);
	}
	std::string route_ref(uint32_t route) const {
		return route < route_osm.size() ? "r" + std::to_string(route_osm[route]) + ":" + std::to_string(route_piece[route])
										: std::string();
	}
	// Где заражён: здание семьи, места или посещения, маршрут рейса.
	std::string place_ref(const PresencePlace &p) const {
		if (p.a == kNoGroup) {
			return std::string();
		}
		switch (p.kind) {
			case PresenceKind::household:
				return endpoint_ref(population.home[population.household_first[p.a]]);
			case PresenceKind::collective:
				return endpoint_ref(places.endpoint[places.group_place[p.a]]);
			case PresenceKind::visit:
				return endpoint_ref(p.a);
			default:
				return route_ref(p.route);
		}
	}
	void fill_disease(uint32_t id, SelectedPerson &p) const;
	static std::string osm_ref(uint64_t packed) {
		static const char kTypes[] = { 'n', 'w', 'r', '?' };
		return kTypes[packed & 3] + std::to_string(packed >> 2);
	}

	const float *anchor_xy(const Anchor &a) const {
		return a.stop ? &stop_xy[size_t(a.index) * 2] : &endpoint_xy[size_t(a.index) * 2];
	}
	uint32_t anchor_tile(const Anchor &a) const { return a.stop ? stop_tile[a.index] : endpoint_tile[a.index]; }
	// Положение жителя (#46): точка на прямой между точками привязки и её участок (kRouteNone — вне сетки).
	uint32_t place(uint32_t id, float &x, float &y) const {
		if (!is_moving(sim.where(id))) {
			const Anchor a = sim.anchor(id);
			const float *xy = anchor_xy(a);
			x = xy[0];
			y = xy[1];
			return anchor_tile(a);
		}
		const Placement p = sim.placement(id);
		const float *a = anchor_xy(p.from), *b = anchor_xy(p.to);
		x = a[0] + (b[0] - a[0]) * p.along;
		y = a[1] + (b[1] - a[1]) * p.along;
		return tile_at(x, y);
	}
	uint32_t tile_at(double x, double y) const {
		const int64_t tx = tile_of(x) - tile_x0, ty = tile_of(y) - tile_y0;
		return tx >= 0 && ty >= 0 && tx < int64_t(tile_nx) && ty < int64_t(tile_ny) ? uint32_t(ty) * tile_nx + uint32_t(tx)
																					: kRouteNone;
	}
	void build_grid();
	Status choose_patient(uint32_t patients);
	Status start_disease();
	Status start_medicine();
	Status start_measures();
	void close_activity_day();
	void fill_measures(Snapshot &out) const;
	// Модель для часов: решения мэра вступают на границе интервала раньше его поездок.
	void apply_command(const Command &command) {
		if (MeasuresSim::is_command(command.kind)) {
			measures.apply_command(command);
		} else {
			sim.apply_command(command);
		}
	}
	Status run_interval(int64_t begin, int64_t end) {
		measures.begin(uint32_t(begin));
		if (measures.masks_changed()) {
			const Status st = transmission.set_masks(measures.mask_places(), measures.complying_bits(Measure::masks));
			if (!st.ok()) {
				return st;
			}
		}
		if (measures.cordons_changed()) {
			sim.change_cordons(measures.sync_cordons(cordons, uint32_t(begin)));
			// Точки постов — после зданий и входов, как их коды (Cordons::post_code).
			for (size_t code = endpoint_tile.size(); code < net.endpoint_count() + 2 * cordons.posts().size(); ++code) {
				const RoutePoint &p = cordons.point(uint32_t(code));
				endpoint_xy.push_back(float(p.x));
				endpoint_xy.push_back(float(p.y));
				endpoint_tile.push_back(tile_at(p.x, p.y));
			}
		}
		if (cordons.ready()) {
			// Ввод зоны на полном регионе считается долго, поэтому — частями в сутки её подготовки.
			std::vector<CordonZone> zones;
			std::vector<uint32_t> open;
			measures.number_posts(cordons);
			const uint32_t at = measures.next_cordons(uint32_t(begin), zones, open);
			const uint32_t step = uint32_t(end - begin);
			if (at == UINT32_MAX) {
				zones.clear();
			}
			// Ошибка здесь не теряется: change посчитает всё заново и вернёт её.
			sim.prepare_cordons(zones, open, at == UINT32_MAX ? 1 : (at - uint32_t(begin) + step - 1) / step);
		}
		const Status st = sim.run_interval(begin, end);
		if (st.ok() && measures.active() && end % int64_t(kSecondsPerDay) == 0) {
			close_activity_day();
		}
		return st;
	}
	bool has_medicine() const { return scenario.has_disease && scenario.has_medicine; }
};

void Session::State::close_activity_day() {
	const LostWork lost = sim.take_lost_work();
	const ActivityDay day{ lost.illness_s, lost.remote_s * kRemoteLossPercent / 100, lost.cordon_s };
	activity.push_back(day);
	measures.set_work(day.illness_s + day.remote_s + day.cordon_s, lost.planned_s);
	zone_day = lost.zones;
	zone_total.add(lost);
}

void Session::State::fill_measures(Snapshot &out) const {
	const uint32_t t = uint32_t(clock.now());
	out.has_measures = true;
	out.money = measures.money();
	out.income = measures.income();
	out.daily_cost = measures.daily_cost(t);
	out.broke_at = measures.broke_at();
	out.bankrupt = measures.bankrupt();
	out.decree_log = measures.log();
	Decree one;
	one.places = kMaskRide;
	out.prices.masks = { measures.starts(Measure::masks, t), measures.intro_cost(Measure::masks, one), measures.cost(Measure::masks, one) };
	out.prices.remote = { measures.starts(Measure::remote, t), measures.intro_cost(Measure::remote, one), measures.cost(Measure::remote, one) };
	out.prices.has_cordon = measures.has_cordons();
	if (out.prices.has_cordon) {
		const CordonSettings &rules = measures.cordon_rules();
		out.prices.cordon = { measures.starts(Measure::cordon, t), measures.cordon_intro(0), measures.cordon_daily(0) };
		out.prices.post_intro = measures.cordon_intro(1) - measures.cordon_intro(0);
		out.prices.post_daily = measures.cordon_daily(1) - measures.cordon_daily(0);
		out.prices.new_post = measures.new_post_cost();
		out.prices.new_post_from = measures.post_starts(t);
		out.prices.max_posts = rules.max_posts;
		out.prices.max_zones = rules.max_zones;
	}
	out.activity = activity;
	for (int k = 0; k < kMeasures; ++k) {
		const Measure m = Measure(k);
		for (const Decree *decree : { measures.in_force(m), measures.preparing(m) }) {
			if (decree == nullptr) {
				continue;
			}
			MayorDecree d;
			d.index = decree->index;
			d.measure = m;
			d.from = decree->from;
			d.active = decree == measures.in_force(m);
			d.ending = d.active && measures.ending(m);
			d.places = decree->places;
			d.daily = measures.cost(m, *decree);
			d.spent = measures.spent(d.index);
			const std::vector<ComplianceEstimate> &all = measures.estimates();
			for (auto e = all.rbegin(); d.active && e != all.rend() && e->time >= d.from; ++e) {
				if (e->measure == m) {
					d.yes = e->yes;
					d.asked = e->asked;
					break;
				}
			}
			out.decrees.push_back(std::move(d));
		}
	}
	const auto find = [](const std::vector<LostWork::Zone> &zones, uint32_t decree) {
		for (const LostWork::Zone &z : zones) {
			if (z.decree == decree) {
				return z;
			}
		}
		return LostWork::Zone{ decree, 0, 0 };
	};
	for (const CordonDecree &c : measures.cordons()) {
		if (c.state == CordonDecree::State::over) {
			continue;
		}
		MayorDecree d;
		d.index = c.index;
		d.measure = Measure::cordon;
		d.from = c.from;
		d.active = c.state == CordonDecree::State::active;
		d.ending = c.ending;
		d.polygon = c.polygon;
		d.daily = measures.cost(c, std::max(t, c.from));
		d.spent = measures.spent(c.index);
		d.day = find(zone_day, c.index);
		d.total = find(zone_total.zones, c.index);
		for (size_t i = 0; i < c.posts.size(); ++i) {
			const CordonPostDecree &p = c.posts[i];
			MayorPost post;
			post.number = uint32_t(i);
			post.x = float(p.site.pos.x);
			post.y = float(p.site.pos.y);
			post.working = d.active && c.working(i, t);
			post.removed = p.to != UINT32_MAX;
			post.inner = p.site.inner;
			post.outer = p.site.outer;
			post.status = p.number != kRouteNone ? sim.post_status(p.number) : PostStatus();
			d.posts.push_back(post);
		}
		out.decrees.push_back(std::move(d));
	}
	std::sort(out.decrees.begin(), out.decrees.end(), [](const MayorDecree &a, const MayorDecree &b) { return a.index < b.index; });
}

void Session::State::build_grid() {
	int64_t x0 = std::numeric_limits<int64_t>::max(), y0 = x0, x1 = std::numeric_limits<int64_t>::min(), y1 = x1;
	auto extend = [&](const RoutePoint &p) {
		x0 = std::min(x0, tile_of(p.x));
		x1 = std::max(x1, tile_of(p.x));
		y0 = std::min(y0, tile_of(p.y));
		y1 = std::max(y1, tile_of(p.y));
	};
	for (const RoutePoint &p : net.endpoint_pos) {
		extend(p);
	}
	for (size_t i = 0; i < net.stop_pos.size(); ++i) {
		if (net.stop_inside[i]) {
			extend(net.stop_pos[i]);
		}
	}
	if (x0 > x1) {
		x0 = x1 = y0 = y1 = 0;
	}
	tile_x0 = int32_t(x0);
	tile_y0 = int32_t(y0);
	tile_nx = uint32_t(x1 - x0 + 1);
	tile_ny = uint32_t(y1 - y0 + 1);
	auto fill = [&](const std::vector<RoutePoint> &points, std::vector<float> &xy, std::vector<uint32_t> &tile) {
		xy.resize(points.size() * 2);
		tile.resize(points.size());
		for (size_t i = 0; i < points.size(); ++i) {
			xy[i * 2] = float(points[i].x);
			xy[i * 2 + 1] = float(points[i].y);
			const int64_t tx = tile_of(points[i].x), ty = tile_of(points[i].y);
			tile[i] = tx >= x0 && tx <= x1 && ty >= y0 && ty <= y1 ? uint32_t(ty - y0) * tile_nx + uint32_t(tx - x0) : kRouteNone;
		}
	};
	fill(net.endpoint_pos, endpoint_xy, endpoint_tile);
	fill(net.stop_pos, stop_xy, stop_tile);
}

// Нулевой пациент: ID сценария или один розыгрыш среди подходящих по возрасту и поездкам; остальные
// пациенты серии — следующие розыгрыши без повторов.
Status Session::State::choose_patient(uint32_t patients) {
	const PatientZero &p = scenario.disease.patient;
	const uint32_t n = uint32_t(population.persons());
	if (p.by_id) {
		if (p.id >= n) {
			return scenario_error("disease.patient_zero.id: нет жителя " + std::to_string(p.id) + " (жителей " + std::to_string(n) + ")");
		}
		if (patients != 1) {
			return scenario_error("disease.patient_zero.id: несколько пациентов возможны только при draw");
		}
		patient = p.id;
		return Status::success();
	}
	auto fits = [&](uint32_t id) {
		return population.age[id] >= p.min_age && population.age[id] <= p.max_age &&
				(!p.regular_trips || has_regular_trips(trips.pop, id));
	};
	uint32_t count = 0;
	for (uint32_t id = 0; id < n; ++id) {
		count += fits(id);
	}
	if (count == 0) {
		return scenario_error("disease.patient_zero.draw: подходящих жителей нет");
	}
	if (patients == 0 || (patients > 1 && patients > count / 2)) {
		return scenario_error("нулевых пациентов: от 1 до половины подходящих жителей (" + std::to_string(count) + ")");
	}
	RngDraws draws(rng_stream_key(disease_seed, RngStream::patient_zero), 0, 0, 0);
	const uint32_t first = uint32_t(draws.below(count));
	std::set<uint32_t> chosen = { first };  // номера среди подходящих
	while (chosen.size() < patients) {
		chosen.insert(uint32_t(draws.below(count)));
	}
	uint32_t index = 0;
	auto next = chosen.begin();
	for (uint32_t id = 0; id < n && next != chosen.end(); ++id) {
		if (!fits(id)) {
			continue;
		}
		if (index == *next) {
			if (index == first) {
				patient = id;
			} else {
				more_patients.push_back(id);
			}
			++next;
		}
		++index;
	}
	return Status::success();
}

void Session::State::fill_disease(uint32_t id, SelectedPerson &p) const {
	p.stage = uint8_t(disease.stage(id));
	p.infected = transmission.origin(id, p.infection);
	if (!p.infected) {
		return;
	}
	p.infection_ref = place_ref(p.infection.place);
	if (p.infection.place.route < net.route_count()) {
		p.infection_mode = net.route_mode[p.infection.place.route];
	}
	p.stages = disease.course(id, p.infection.time, p.infection.source == kNoSource && scenario.disease.patient.without_latent);
	if (const CareRecord *care = medicine.record(id)) {
		p.has_care = true;
		p.care = *care;
		p.clinic_ref = endpoint_ref(medicine.clinic_building(care->clinic));
	}
	const HospitalSim &hospital = medicine.hospital();
	if (const BedRecord *bed = hospital.record(id)) {
		p.has_bed = true;
		p.bed = *bed;
		p.hospital_ref = bed->hospital != kNoHospital ? endpoint_ref(hospital.building(bed->hospital)) : std::string();
	}
	// Источник заражён раньше заражённого им, поэтому цепочка конечна.
	InfectionRecord next = p.infection;
	while (next.source != kNoSource) {
		p.infection_chain.push_back(next.source);
		if (!transmission.origin(next.source, next)) {
			break;
		}
	}
}

Status Session::State::start_disease() {
	const DiseaseScenario &d = scenario.disease;
	TransmissionOptions transmission_options;
	transmission_options.rate_per_h = d.contact_rate_per_h;
	transmission_options.watch = patient;
	if (scenario.has_measures) {
		transmission_options.mask_source = scenario.measures.mask_source;
		transmission_options.mask_receiver = scenario.measures.mask_receiver;
	}
	transmission_options.keep_origins = true;
	DiseaseParams params;
	Status st = make_disease_params(d.settings, transmission_options.sweep_s, params);
	const size_t n = population.persons();
	if (st.ok()) {
		std::vector<uint8_t> health(n);
		for (size_t id = 0; id < n; ++id) {
			health[id] = decode_profile(population.profile[id]).health;
		}
		DiseaseOptions options;
		options.keep_changes = true;
		options.pool = &sim.workers();
		st = disease.init(params, disease_seed, health.data(), n, options);
	}
	if (st.ok()) {
		st = illness.init(disease, d.stay_home, disease_seed, population.profile.data(), n);
	}
	if (st.ok()) {
		st = transmission.init(sim, disease, params, disease_seed, sim.workers(), transmission_options);
	}
	if (st.ok()) {
		st = transmission.infect(patient, d.patient.without_latent);
	}
	for (size_t i = 0; i < more_patients.size() && st.ok(); ++i) {
		st = transmission.infect(more_patients[i], d.patient.without_latent);
	}
	if (st.ok()) {
		sim.set_presence_observer(&transmission);
		sim.set_trip_gate(&illness);
	}
	return st;
}

Status Session::State::start_medicine() {
	MedicineOptions options;
	options.start_weekday = scenario.clock.start_weekday;
	options.watch = patient;
	const Status st = medicine.init(sim, disease, illness, transmission, scenario.medicine, scenario.disease.stay_home, disease_seed,
			population.profile.data(), population.home.data(), trips.car.data(), clinics, hospitals, options);
	if (st.ok()) {
		sim.set_presence_observer(&medicine);
		sim.set_trip_gate(&medicine);
	}
	return st;
}

Status Session::State::start_measures() {
	const size_t n = population.persons();
	std::vector<uint8_t> worker(n);
	for (size_t id = 0; id < n; ++id) {
		worker[id] = Role(population.role[id]) == Role::worker && has_regular_trips(trips.pop, uint32_t(id));
	}
	Status st = measures.init(scenario.measures, disease_seed, population.profile.data(), worker.data(), n,
			scenario.clock.interval_s, sim.workers());
	if (st.ok() && scenario.has_cordon) {
		st = measures.init_cordons(scenario.cordon, net, worker.data());
	}
	if (st.ok()) {
		remote.init(measures, has_medicine() ? static_cast<const TripGate &>(medicine) : illness);
		sim.set_trip_gate(&remote);
	}
	return st;
}

Session::Session() = default;
Session::~Session() = default;

void Session::clear() {
	s_.reset();
}

bool Session::ready() const {
	return s_ != nullptr;
}

Status Session::create(const std::string &package_dir, const ScenarioConfig &scenario, const SessionOptions &options,
		SessionReport *report) {
	clear();
	SessionReport rep;
	std::unique_ptr<State> s(new (std::nothrow) State());
	if (s == nullptr) {
		return Status::error(StatusCode::limit_exceeded, "Сессия: не хватило памяти");
	}
	s->scenario = scenario;
	s->disease_seed = options.own_disease_seed ? options.disease_seed : scenario.seed;
	s->threads = worker_threads(options.threads);
	SessionStage current = SessionStage::idle;
	auto t0 = std::chrono::steady_clock::now();
	auto enter = [&](SessionStage stage) {
		rep.stage_s[int(current)] += seconds_since(t0);
		t0 = std::chrono::steady_clock::now();
		current = stage;
		if (options.stage != nullptr) {
			options.stage->store(uint8_t(stage));
		}
	};
	auto cancelled = [&]() { return options.cancel != nullptr && options.cancel->load(); };
	const Status cancel_status = Status::error(StatusCode::cancelled, "Подготовка сессии прервана");
	auto fail = [&](const Status &st) {
		if (options.stage != nullptr) {
			options.stage->store(uint8_t(SessionStage::idle));
		}
		return st;
	};
	if (scenario.journal_ids.size() > kMaxJournalIds) {
		return fail(scenario_error("journal_ids — до 64 ID"));
	}
	Status st = check_clock_config(scenario.clock);
	if (!st.ok() || scenario.days == 0 || int64_t(scenario.days) * kSecondsPerDay > kMaxSimTime) {
		return fail(st.ok() ? scenario_error("days вне диапазона") : st);
	}

	// Пакет. Таблицы нужны только на подготовку: всё, что нужно движению, копируется в сеть и население.
	enter(SessionStage::city);
	CityData city;
	ExpectedPackage expected;
	st = read_expected_package((fs::u8path(package_dir) / "manifest.json").u8string(), expected);
	if (st.ok()) {
		if (expected.package_id != scenario.package_id ||
				(!scenario.package_version.empty() && expected.package_version != scenario.package_version)) {
			st = Status::error(StatusCode::version_mismatch, "Сценарий рассчитан на пакет " + scenario.package_id +
							(scenario.package_version.empty() ? "" : " " + scenario.package_version) + ", а выбран " +
							expected.package_id + " " + expected.package_version);
		}
	}
	if (st.ok()) {
		st = load_city_package(package_dir, city);
	}
	if (!st.ok()) {
		return fail(st);
	}
	s->context = expected.package_id + "@" + expected.package_version + "#" + expected.index_sha256 + "/" +
			core_version_string();
	if (cancelled()) {
		return fail(cancel_status);
	}

	enter(SessionStage::population);
	{
		PopulationInput pin;
		st = population_input_from_city(city, pin);
		if (st.ok()) {
			st = generate_population(pin, PopulationParams(), scenario.seed, s->population);
		}
	}
	if (!st.ok()) {
		return fail(st);
	}
	if (s->population.persons() >= (size_t(1) << 31)) {
		return fail(Status::error(StatusCode::limit_exceeded, "Сессия: жителей больше 2³¹"));
	}
	for (uint32_t id : scenario.journal_ids) {
		if (id >= s->population.persons()) {
			return fail(scenario_error("journal_ids: нет жителя " + std::to_string(id) + " (жителей " +
					std::to_string(s->population.persons()) + ")"));
		}
	}
	if (cancelled()) {
		return fail(cancel_status);
	}

	enter(SessionStage::network);
	st = build_route_network(city, s->net);
	if (st.ok()) {
		st = s->planner.build(s->net);
	}
	if (st.ok()) {
		st = fleet_params_from_city(city, s->fleet, s->crowding);
	}
	if (!st.ok()) {
		return fail(st);
	}
	{
		auto osm = [&](TableId table, std::vector<uint64_t> &out) {
			const auto type = city.table(table).column<uint8_t>("osm_type");
			const auto id = city.table(table).column<uint64_t>("osm_id");
			out.resize(type.size);
			for (size_t i = 0; i < type.size; ++i) {
				out[i] = id[i] << 2 | std::min<uint8_t>(type[i], 3);
			}
		};
		osm(TableId::buildings, s->building_osm);
		osm(TableId::stops, s->stop_osm);
		const auto route = city.table(TableId::route_pieces).column<uint64_t>("route_osm_id");
		const auto piece = city.table(TableId::route_pieces).column<uint16_t>("piece");
		s->route_osm.assign(route.begin(), route.end());
		s->route_piece.assign(piece.begin(), piece.end());
		s->ws.reset(new (std::nothrow) RouteWorkspace(s->net));
		if (!s->ws) {
			return fail(Status::error(StatusCode::limit_exceeded, "Сессия: нет памяти под буферы путей"));
		}
	}
	if (cancelled()) {
		return fail(cancel_status);
	}

	// Хранилище мест и планов: недоступный каталог — не ошибка, всё считается заново.
	std::string store;
	if (!options.store_dir.empty()) {
		std::error_code ec;
		fs::create_directories(fs::u8path(options.store_dir), ec);
		if (!ec) {
			store = options.store_dir;
		}
	}
	auto store_path = [&](const char *prefix, const std::string &key) {
		return (fs::u8path(store) / (std::string(prefix) + key.substr(0, 16) + ".bin")).u8string();
	};

	if (s->has_medicine()) {
		st = clinics_from_city(city, s->net, s->clinics);
		if (st.ok() && scenario.medicine.has_hospitals) {
			st = hospitals_from_city(city, s->net, s->hospitals);
		}
		if (!st.ok()) {
			return fail(st);
		}
	}

	enter(SessionStage::places);
	PlacesInput places_input;
	st = places_input_from_city(city, places_input);
	if (!st.ok()) {
		return fail(st);
	}
	{
		PlaceParams params;
		params.threads = options.threads;
		params.cancel = options.cancel;
		const std::string key = places_store_key(s->context, s->population, params, scenario.seed);
		rep.places_from_store = !store.empty() &&
				load_places_store(store_path("places-", key), key, s->net, s->population, s->places).ok();
		if (!rep.places_from_store) {
			AssignmentReport arep;
			st = assign_places(places_input, s->planner, params, scenario.seed, s->population, s->places, arep);
			if (!st.ok()) {
				return fail(st);
			}
			if (!store.empty()) {
				save_places_store(store_path("places-", key), key, s->population, s->places);
			}
		}
	}
	if (cancelled()) {
		return fail(cancel_status);
	}

	enter(SessionStage::visits);
	const ScheduleParams sched_params;
	{
		std::vector<uint8_t> has(s->net.buildings, 0);
		for (size_t id = 0; id < s->population.persons(); ++id) {
			has[s->population.home[id]] = 1;
		}
		std::vector<double> retail(s->net.buildings, 0.0);
		for (uint32_t b = 0; b < s->net.buildings; ++b) {
			retail[b] = places_input.shares[b][2];
		}
		st = build_visit_candidates(s->net, places_input.floor_area_m2, retail, has, sched_params, s->visits);
	}
	PlacesInput().floor_area_m2.swap(places_input.floor_area_m2);
	city.clear();
	if (st.ok()) {
		st = session_residents(s->net, s->population, s->places, s->trips);
	}
	if (!st.ok()) {
		return fail(st);
	}
	if (cancelled()) {
		return fail(cancel_status);
	}

	enter(SessionStage::requests);
	const uint32_t horizon = scenario.days * kSecondsPerDay;
	std::vector<TripRequest> requests;
	st = s->schedule.init(s->population, s->trips.pop, s->visits, sched_params, scenario.seed, scenario.clock.start_weekday,
			horizon);
	if (st.ok()) {
		st = session_requests(s->net, s->schedule, s->trips, requests);
	}
	if (!st.ok()) {
		return fail(st);
	}
	if (cancelled()) {
		return fail(cancel_status);
	}

	enter(SessionStage::plans);
	s->cache.reset(new (std::nothrow) PathCache(options.path_cache_bytes));
	if (s->cache == nullptr) {
		return fail(Status::error(StatusCode::limit_exceeded, "Сессия: не хватило памяти на кеш путей"));
	}
	{
		const std::string key = plan_store_key(s->context, s->net, s->fleet, s->crowding, requests);
		if (!store.empty()) {
			std::vector<float> crowd;
			rep.plans_from_store = load_plan_store(store_path("plans-", key), key, s->net, s->trips.plans, crowd,
										   *s->cache)
										   .ok() &&
					s->trips.plans.size() == requests.size() && s->planner.set_crowding(crowd).ok();
			if (!rep.plans_from_store) {
				// Чужой или испорченный файл: начисто, как при первом старте.
				s->trips.plans.clear();
				s->cache.reset(new (std::nothrow) PathCache(options.path_cache_bytes));
				if (s->cache == nullptr) {
					return fail(Status::error(StatusCode::limit_exceeded, "Сессия: не хватило памяти на кеш путей"));
				}
			}
		}
		if (!rep.plans_from_store) {
			PlanOptions po;
			po.threads = options.threads;
			po.cancel = options.cancel;
			CrowdingReport crep;
			PlanStats pstats;
			st = plan_with_crowding(s->net, s->planner, requests, s->trips.plans, *s->cache, s->fleet, s->crowding, po, crep,
					pstats);
			if (!st.ok()) {
				return fail(st);
			}
			if (!store.empty()) {
				save_plan_store(store_path("plans-", key), key, s->net, s->trips.plans, s->planner.crowding(), *s->cache);
			}
		}
	}
	std::vector<TripRequest>().swap(requests);
	s->trips.refresh();
	if (cancelled()) {
		return fail(cancel_status);
	}

	enter(SessionStage::mobility);
	MobilityOptions mo;
	mo.horizon = horizon;
	mo.journal_ids = scenario.journal_ids;
	mo.journal_limit = uint32_t(kMaxJournalIds);
	if (scenario.has_disease) {
		st = s->choose_patient(options.patients);
		if (!st.ok()) {
			return fail(st);
		}
		// Журнал нулевого пациента — сверх предела остальных.
		mo.journal_ids.push_back(s->patient);
		s->patient_in_scenario = std::find(scenario.journal_ids.begin(), scenario.journal_ids.end(), s->patient) != scenario.journal_ids.end();
		++mo.journal_limit;
		mo.presence = PresenceGroups{ s->population.household.data(), s->population.household_first.data(),
			uint32_t(s->population.households()), s->places.person_group.data(), s->places.group_first.data(),
			s->places.group_members.data(), uint32_t(s->places.groups()) };
	}
	if (scenario.has_disease && scenario.has_measures && scenario.has_cordon) {
		Cordons::Rules rules;
		rules.service_s = scenario.cordon.service_s;
		rules.patience_s = uint32_t(scenario.cordon.patience_h * 3600.0 + 0.5);
		st = s->cordons.init(s->planner, *s->cache, s->trips.pop, rules, s->measures.pass_bits());
		if (!st.ok()) {
			return fail(st);
		}
		s->trips.pop.cordons = &s->cordons;
	}
	mo.threads = options.threads;
	mo.reroute_window_s = options.reroute_window_s;
	st = s->sim.init(s->planner, *s->cache, s->fleet, scenario.seed, s->trips.pop, s->schedule, mo);
	if (st.ok()) {
		st = s->clock.init(scenario.clock, 0);
	}
	if (st.ok() && scenario.has_disease) {
		st = s->start_disease();
	}
	if (st.ok() && s->has_medicine()) {
		st = s->start_medicine();
	}
	if (st.ok() && scenario.has_disease && scenario.has_measures) {
		st = s->start_measures();
	}
	if (!st.ok()) {
		return fail(st);
	}
	s->build_grid();
	enter(SessionStage::ready);
	s_ = std::move(s);
	rep.memory_bytes = memory_bytes();
	if (report != nullptr) {
		*report = rep;
	}
	return Status::success();
}

// ---------- Время и команды ----------

const ScenarioConfig &Session::scenario() const {
	static const ScenarioConfig empty;
	return s_ ? s_->scenario : empty;
}

const std::string &Session::package_context() const {
	static const std::string empty;
	return s_ ? s_->context : empty;
}

int64_t Session::now() const {
	return s_ ? s_->clock.now() : 0;
}

int64_t Session::end_time() const {
	return s_ ? int64_t(s_->scenario.days) * kSecondsPerDay : 0;
}

uint32_t Session::interval_s() const {
	return s_ ? s_->clock.config().interval_s : kDefaultIntervalS;
}

uint64_t Session::persons() const {
	return s_ ? s_->population.persons() : 0;
}

Status Session::submit(const Command &command, int64_t &applied_at) {
	if (!s_) {
		return Status::error(StatusCode::invalid_state, "Сессия не подготовлена");
	}
	if (command.time >= end_time()) {
		return Status::error(StatusCode::invalid_state, "Команда после конца сценария");
	}
	if (MeasuresSim::is_command(command.kind)) {
		if (!s_->measures.active()) {
			return Status::error(StatusCode::invalid_argument, "Указ: в сценарии нет мер");
		}
		const Status valid = s_->measures.check_command(command);
		return valid.ok() ? s_->clock.submit(command, applied_at) : valid;
	}
	if ((command.kind != kCommandJournalOn && command.kind != kCommandJournalOff) || command.target >= persons()) {
		return Status::error(StatusCode::invalid_argument, "Команда: неизвестный вид или житель");
	}
	const Status status = s_->clock.submit(command, applied_at);
	if (status.ok() && command.target == s_->patient) {
		if (command.kind == kCommandJournalOff) {
			s_->patient_asked = -1;
		} else if (s_->patient_asked < 0) {
			s_->patient_asked = applied_at;
		}
	}
	return status;
}

Status Session::advance_to(int64_t time) {
	if (!s_) {
		return Status::error(StatusCode::invalid_state, "Сессия не подготовлена");
	}
	if (time > end_time()) {
		return Status::error(StatusCode::invalid_argument, "Сессия: время после конца сценария");
	}
	return s_->clock.advance_to(time, *s_);
}

bool Session::conserved() const {
	if (!s_ || !s_->sim.conserved()) {
		return false;
	}
	uint64_t total = 0;
	for (uint64_t count : s_->disease.counts()) {
		total += count;
	}
	return (!s_->scenario.has_disease || total == persons()) && (!s_->has_medicine() || s_->medicine.conserved());
}

uint64_t Session::violation_count() const {
	return s_ ? s_->sim.violation_count() + s_->transmission.stats().violations : 0;
}

const MobilitySim &Session::mobility() const {
	static const MobilitySim empty;
	return s_ ? s_->sim : empty;
}

const DiseaseSim &Session::disease() const {
	static const DiseaseSim empty;
	return s_ ? s_->disease : empty;
}

const TransmissionSim &Session::transmission() const {
	static const TransmissionSim empty;
	return s_ ? s_->transmission : empty;
}

Role Session::person_role(uint32_t id) const {
	return Role(s_->population.role[id]);
}

const MedicineSim &Session::medicine() const {
	static const MedicineSim empty;
	return s_ ? s_->medicine : empty;
}

const MeasuresSim &Session::measures() const {
	static const MeasuresSim empty;
	return s_ ? s_->measures : empty;
}

const Cordons &Session::cordons() const {
	static const Cordons empty;
	return s_ ? s_->cordons : empty;
}

Status Session::propose_cordon(const Polygon &points, const std::vector<std::pair<uint32_t, uint32_t>> &streets, uint32_t &index) {
	return s_ ? s_->measures.propose_cordon(points, streets, index) : Status::error(StatusCode::invalid_state, "Сессия не подготовлена");
}

std::vector<PostSite> Session::cordon_streets(const Polygon &points) const {
	const Polygon zone = convex_hull(points);
	return s_ && zone.size() > 2 ? cordon_sites(s_->net, zone) : std::vector<PostSite>();
}

CordonPreview Session::preview_cordon(const Polygon &points, uint32_t decree) const {
	CordonPreview out;
	if (!s_ || !s_->measures.has_cordons()) {
		out.status = Status::error(StatusCode::invalid_state, "Кордонов в сценарии нет");
		return out;
	}
	const State &s = *s_;
	out.polygon = convex_hull(points);
	const auto refuse = [&](const char *why) {
		if (out.status.ok()) {
			out.status = Status::error(StatusCode::invalid_argument, why);
		}
	};
	if (out.polygon.size() < 3) {
		refuse("Нужны хотя бы три точки");
		return out;
	}
	const CordonSettings &rules = s.measures.cordon_rules();
	out.area_km2 = polygon_area(out.polygon) / 1.0e6;
	if (out.polygon.size() > kMaxCordonVertices) {
		refuse("Слишком много углов");
	}
	if (out.area_km2 > rules.area_max_km2) {
		refuse("Зона слишком большая");
		return out;
	}
	if (out.area_km2 < rules.area_min_km2) {
		refuse("Зона слишком маленькая");
	}
	uint32_t zones = 0;
	for (const CordonDecree &c : s.measures.cordons()) {
		if (c.state == CordonDecree::State::over || c.ending || c.index == decree) {
			continue;
		}
		++zones;
		if (polygons_overlap(c.polygon, out.polygon)) {
			refuse("Зона пересекает другую");
		}
	}
	if (zones >= rules.max_zones) {
		refuse("Больше зон ввести нельзя");
	}
	const WalkZone zone(out.polygon);
	std::vector<uint8_t> inside(s.net.buildings, 0);
	std::vector<uint8_t> near(out.polygon.size(), 0);  // у угла есть здание региона
	for (uint32_t b = 0; b < s.net.buildings; ++b) {
		const RoutePoint &p = s.net.endpoint_pos[b];
		inside[b] = zone.contains(p);
		for (size_t k = 0; k < near.size(); ++k) {
			near[k] = near[k] || route_distance(p, out.polygon[k]) <= kCordonReachM;
		}
	}
	if (std::find(near.begin(), near.end(), 0) != near.end()) {
		refuse("Угол зоны вне города");
	}
	for (size_t id = 0; id < s.population.persons(); ++id) {
		out.persons += inside[s.population.home[id]];
	}
	for (const RoutePoint &p : s.net.stop_pos) {
		out.stops += zone.contains(p);
	}
	out.streets = cordon_sites(s.net, out.polygon);
	if (out.streets.empty()) {
		refuse("На границе нет улиц для поста");
	}
	return out;
}

uint32_t Session::patient_zero() const {
	return s_ ? s_->patient : kNoSource;
}

uint64_t Session::state_hash() const {
	if (!s_) {
		return 0;
	}
	// Движение (места, события, рейсы, очереди), очередь событий и часы.
	uint64_t h = s_->sim.state_hash() ^ (s_->sim.event_hash() * 0x9E3779B97F4A7C15ull);
	if (s_->scenario.has_disease) {
		h ^= s_->disease.state_hash() * 0xD6E8FEB86659FD93ull;
	}
	if (s_->has_medicine()) {
		h ^= s_->medicine.state_hash() * 0xA0761D6478BD642Full;
	}
	h ^= s_->measures.state_hash() * 0xE7037ED1A0B428DBull;
	return h ^ (uint64_t(s_->clock.now()) * 0xC2B2AE3D27D4EB4Full);
}

uint64_t Session::memory_bytes() const {
	return memory_parts().total;
}

SessionMemory Session::memory_parts() const {
	SessionMemory m;
	if (!s_) {
		return m;
	}
	const State &s = *s_;
	m.population = s.population.memory_bytes();
	m.network = s.net.memory_bytes();
	m.car_ch = s.planner.car().memory_bytes();
	m.places = s.places.memory_bytes();
	m.visits = s.visits.memory_bytes();
	m.trips = s.trips.memory_bytes();
	m.residents = uint64_t(s.sim.persons()) * (4 * sizeof(uint8_t) + 3 * sizeof(uint32_t));  // как MobilitySim::memory_bytes
	m.event_queue = s.sim.event_bytes();
	m.runs_queues = s.sim.memory_bytes() - m.residents - m.event_queue;
	m.path_cache = s.cache ? s.cache->allocated_bytes() : 0;
	if (s.scenario.has_disease) {
		m.disease = s.disease.memory_bytes() + s.transmission.memory_bytes() + s.illness.memory_bytes() +
				s.medicine.memory_bytes() + s.measures.memory_bytes();
	}
	m.snapshot_index = (s.endpoint_xy.capacity() + s.stop_xy.capacity()) * sizeof(float) +
			(s.endpoint_tile.capacity() + s.stop_tile.capacity()) * sizeof(uint32_t) +
			(s.building_osm.capacity() + s.stop_osm.capacity() + s.route_osm.capacity()) * sizeof(uint64_t) +
			s.route_piece.capacity() * sizeof(uint16_t);
	m.cordons = s.cordons.memory_bytes();
	m.total = m.population + m.network + m.car_ch + m.places + m.visits + m.trips + m.residents + m.event_queue +
			m.runs_queues + m.path_cache + m.disease + m.cordons + m.snapshot_index;
	return m;
}

// ---------- Снимок ----------

void Session::fill_snapshot(const SnapshotRequest &request, Snapshot &out) const {
	const auto t0 = std::chrono::steady_clock::now();
	out.time = now();
	out.weekday = 0;
	out.persons = persons();
	std::fill(std::begin(out.counts), std::end(out.counts), 0);
	out.beyond = out.beyond_moving = 0;
	out.tile_present.clear();
	out.tile_moving.clear();
	out.point_xy.clear();
	out.point_id.clear();
	out.point_where.clear();
	out.point_stage.clear();
	out.points_total = 0;
	out.selected.clear();
	out.journals = 0;
	out.journal_refused = 0;
	out.has_disease = out.disease_shown = false;
	std::fill(std::begin(out.stages), std::end(out.stages), 0);
	std::fill(std::begin(out.infections), std::end(out.infections), 0);
	out.patient_zero = kNoSource;
	out.patient_x = out.patient_y = 0.0f;
	out.patient_stages.clear();
	out.patient_infected.clear();
	out.patient_care.clear();
	out.has_medicine = false;
	out.has_measures = false;
	out.money = out.income = out.daily_cost = 0;
	out.broke_at = kNeverBroke;
	out.bankrupt = false;
	out.prices = MayorPrices();
	out.decrees.clear();
	out.decree_log.clear();
	out.activity.clear();
	out.has_reports = false;
	out.report_days.clear();
	out.report_cases = out.report_deaths = 0;
	out.disease_days.clear();
	std::fill(std::begin(out.care), std::end(out.care), 0);
	out.detected = out.missed_visits = 0;
	out.patient_beds.clear();
	out.has_hospitals = false;
	out.beds = out.beds_busy = out.beds_waiting = 0;
	out.has_hash = false;
	out.state_hash = 0;
	if (!s_) {
		out.tile_x0 = out.tile_y0 = 0;
		out.tile_nx = out.tile_ny = 0;
		out.fill_usec = 0;
		return;
	}
	const State &s = *s_;
	const MobilitySim &sim = s.sim;
	out.weekday = weekday(s.clock.config(), out.time);
	for (int w = 0; w < kWhereabouts; ++w) {
		out.counts[w] = sim.counts()[w];
	}
	out.has_disease = s.scenario.has_disease;
	out.disease_shown = out.has_disease && request.with_disease;
	const CaseReports &reports = s.medicine.reports();
	out.has_reports = s.has_medicine() && reports.active();
	if (out.has_reports) {
		out.report_days = reports.days(uint32_t(out.time));
		out.report_cases = reports.cases();
		out.report_deaths = reports.deaths();
	}
	if (s.measures.active()) {
		s.fill_measures(out);
	}
	const HospitalSim &hospital = s.medicine.hospital();
	if (s.has_medicine() && hospital.active() && (out.has_reports || out.disease_shown)) {
		out.has_hospitals = true;
		out.beds = hospital.total_beds();
		out.beds_busy = hospital.busy_beds();
		out.beds_waiting = hospital.waiting();
	}
	if (out.disease_shown) {
		std::copy(s.disease.counts().begin(), s.disease.counts().end(), out.stages);
		out.disease_days = s.disease.days();
		const auto &infections = s.transmission.stats().infections;
		std::copy(infections.begin(), infections.end(), out.infections);
		out.patient_zero = s.patient;
		s.place(s.patient, out.patient_x, out.patient_y);
		out.patient_stages = s.disease.course(s.patient, 0, s.scenario.disease.patient.without_latent);
		out.patient_infected = s.transmission.log();
		out.has_medicine = s.has_medicine();
		if (out.has_medicine) {
			std::copy(s.medicine.counts().begin(), s.medicine.counts().end(), out.care);
			out.detected = s.medicine.detected();
			out.missed_visits = s.medicine.stats().events[size_t(CareEventKind::miss)];
			out.patient_care = s.medicine.log();
			out.patient_beds = hospital.log();
		}
	}
	out.tile_x0 = s.tile_x0;
	out.tile_y0 = s.tile_y0;
	out.tile_nx = s.tile_nx;
	out.tile_ny = s.tile_ny;
	const size_t tiles = size_t(s.tile_nx) * s.tile_ny;

	// Запрошенные участки; вне сетки — пропускаются.
	std::vector<uint8_t> wanted(tiles, 0);
	bool any = false;
	for (size_t i = 0; i + 1 < request.tiles.size(); i += 2) {
		const int64_t ix = int64_t(request.tiles[i]) - s.tile_x0, iy = int64_t(request.tiles[i + 1]) - s.tile_y0;
		if (ix >= 0 && iy >= 0 && ix < int64_t(s.tile_nx) && iy < int64_t(s.tile_ny)) {
			wanted[size_t(iy) * s.tile_nx + size_t(ix)] = 1;
			any = true;
		}
	}
	const uint32_t max_points = std::min(request.max_points, kSnapshotPointLimit);

	// Один проход по жителям порциями в нескольких потоках: счётчики участков по потокам (целые суммы
	// от порядка не зависят), точки — по порциям, затем склеиваются в порядке ID.
	const size_t n = sim.persons();
	const size_t chunks = (n + kSnapshotChunk - 1) / kSnapshotChunk;
	const unsigned threads = unsigned(std::max<size_t>(1, std::min<size_t>(s.threads, chunks)));
	// Последний элемент — «вне сетки».
	std::vector<std::vector<uint32_t>> present(threads, std::vector<uint32_t>(tiles + 1, 0));
	std::vector<std::vector<uint32_t>> moving(threads, std::vector<uint32_t>(tiles + 1, 0));
	std::vector<std::vector<uint32_t>> chunk_points(chunks);
	std::vector<uint64_t> chunk_total(chunks, 0);
	parallel_for(chunks, threads, 1, [&](size_t c, unsigned w) {
		uint32_t *pr = present[w].data();
		uint32_t *mv = moving[w].data();
		std::vector<uint32_t> &points = chunk_points[c];
		uint64_t total = 0;
		const size_t end = std::min(n, (c + 1) * kSnapshotChunk);
		for (size_t id = c * kSnapshotChunk; id < end; ++id) {
			float x, y;
			uint32_t tile = s.place(uint32_t(id), x, y);
			const bool inside = tile != kRouteNone;
			tile = inside ? tile : uint32_t(tiles);
			++pr[tile];
			mv[tile] += is_moving(sim.where(uint32_t(id)));
			if (any && inside && wanted[tile]) {
				++total;
				if (points.size() < max_points) {
					points.push_back(uint32_t(id));
				}
			}
		}
		chunk_total[c] = total;
	});
	out.tile_present.assign(tiles, 0);
	out.tile_moving.assign(tiles, 0);
	for (unsigned w = 0; w < threads; ++w) {
		for (size_t t = 0; t < tiles; ++t) {
			out.tile_present[t] += present[w][t];
			out.tile_moving[t] += moving[w][t];
		}
		out.beyond += present[w][tiles];
		out.beyond_moving += moving[w][tiles];
	}
	for (size_t c = 0; c < chunks; ++c) {
		out.points_total += chunk_total[c];
		for (uint32_t id : chunk_points[c]) {
			if (out.point_id.size() >= max_points) {
				break;
			}
			out.point_id.push_back(id);
		}
	}
	out.point_xy.resize(out.point_id.size() * 2);
	out.point_where.resize(out.point_id.size());
	for (size_t i = 0; i < out.point_id.size(); ++i) {
		const uint32_t id = out.point_id[i];
		s.place(id, out.point_xy[i * 2], out.point_xy[i * 2 + 1]);
		out.point_where[i] = uint8_t(sim.where(id));
	}
	if (out.disease_shown) {
		out.point_stage.resize(out.point_id.size());
		for (size_t i = 0; i < out.point_id.size(); ++i) {
			out.point_stage[i] = uint8_t(s.disease.stage(out.point_id[i]));
		}
	}

	// Выбранные жители (#47).
	out.journals = uint32_t(sim.journal_count());
	if (s.patient != kNoSource && !out.disease_shown && !s.patient_in_scenario && s.patient_asked < 0) {
		--out.journals;
	}
	out.journal_refused = sim.journal_refused();
	const std::vector<uint32_t> &journal_ids = s.scenario.journal_ids;
	for (size_t i = 0; i < request.selected.size() && out.selected.size() < kMaxJournalIds; ++i) {
		const uint32_t id = request.selected[i];
		if (id >= n) {
			continue;
		}
		SelectedPerson p;
		p.id = id;
		if (out.disease_shown) {
			s.fill_disease(id, p);
		}
		p.age = s.population.age[id];
		p.role = s.population.role[id];
		p.flags = s.population.flags[id];
		p.profile = s.population.profile[id];
		p.household = s.population.household[id];
		p.household_size = s.population.household_first[p.household + 1] - s.population.household_first[p.household];
		p.home = s.population.home[id];
		p.home_ref = s.endpoint_ref(p.home);
		p.place = s.trips.place[id];
		p.place_ref = s.endpoint_ref(p.place);
		p.place_index = s.population.place[id];
		if (p.place_index < s.places.count()) {
			p.place_kind = s.places.kind[p.place_index];
			p.place_capacity = s.places.capacity[p.place_index];
			p.group = s.places.person_group[id];
			if (p.group != kGroupNone) {
				p.group_size = s.places.group_first[p.group + 1] - s.places.group_first[p.group];
			}
		}
		const PersonalTimes times = s.schedule.personal(id);
		p.regular = times.regular;
		p.arrive_s = times.arrive_s;
		p.leave_s = times.leave_s;
		p.pattern = uint8_t(times.pattern);
		p.location = sim.location(id);
		const Anchor anchor = sim.anchor(id);
		p.location_ref = anchor.stop ? Session::State::osm_ref(s.stop_osm[anchor.index]) : s.endpoint_ref(anchor.index);
		p.route = sim.current_route(id);
		if (p.route != kRouteNone) {
			p.route_mode = s.net.route_mode[p.route];
			p.route_ref = s.route_ref(p.route);
		}
		s.place(id, p.x, p.y);
		p.trip_ok = sim.trip_route(id, *s_->ws, p.trip).ok();
		p.trip_from_ref = s.endpoint_ref(p.trip.from);
		p.trip_to_ref = s.endpoint_ref(p.trip.to);
		for (const TripLeg &leg : p.trip.geometry.legs) {
			const bool ride = leg.kind == LegKind::ride && leg.route != kRouteNone;
			p.leg_refs.push_back(ride ? s.route_ref(leg.route) : std::string());
			p.leg_modes.push_back(ride ? s.net.route_mode[leg.route] : 0);
		}
		// Нулевого пациента нельзя узнать по его журналу, пока болезнь не запрошена.
		const bool hidden = id == s.patient && !s.patient_in_scenario && !out.disease_shown;
		uint32_t since = sim.journal_since(id);
		if (hidden) {
			since = s.patient_asked >= 0 && s.patient_asked < out.time ? uint32_t(s.patient_asked) : kNoEvent;
		}
		p.journaled = since != kNoEvent;
		p.journal_pinned = (id == s.patient && !hidden) || std::find(journal_ids.begin(), journal_ids.end(), id) != journal_ids.end();
		if (p.journaled) {
			p.journal_since = since;
			p.journal = sim.journal(id);
			if (hidden) {
				p.journal.erase(std::remove_if(p.journal.begin(), p.journal.end(),
						[since](const LogRecord &rec) { return rec.time < since; }), p.journal.end());
			}
			for (const LogRecord &rec : p.journal) {
				if ((rec.event == LogEvent::queue || rec.event == LogEvent::cancel) && rec.a < s.net.route_count()) {
					p.journal_routes.push_back(rec.a);
				}
			}
			std::sort(p.journal_routes.begin(), p.journal_routes.end());
			p.journal_routes.erase(std::unique(p.journal_routes.begin(), p.journal_routes.end()), p.journal_routes.end());
			for (uint32_t route : p.journal_routes) {
				p.journal_route_refs.push_back(s.route_ref(route));
				p.journal_route_modes.push_back(s.net.route_mode[route]);
			}
		}
		out.selected.push_back(std::move(p));
	}
	if (request.with_hash) {
		out.has_hash = true;
		out.state_hash = state_hash();
	}
	out.fill_usec = uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
}

} // namespace mesim
