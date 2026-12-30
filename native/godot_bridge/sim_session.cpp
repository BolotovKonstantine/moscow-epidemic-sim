#include "sim_session.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <vector>

#include <godot_cpp/core/class_db.hpp>
#include <godot_cpp/variant/array.hpp>
#include <godot_cpp/variant/packed_byte_array.hpp>
#include <godot_cpp/variant/packed_float32_array.hpp>
#include <godot_cpp/variant/packed_int64_array.hpp>
#include <godot_cpp/variant/packed_vector2_array.hpp>
#include <godot_cpp/variant/vector2.hpp>
#include <godot_cpp/variant/vector2i.hpp>

#include "mesim/assignment.h"
#include "mesim/population.h"
#include "mesim/schedule.h"

namespace godot {

namespace {

using Clock = std::chrono::steady_clock;

const char *state_name(int state) {
	static const char *const kNames[] = { "idle", "preparing", "ready", "finished", "failed", "cancelled" };
	return state >= 0 && state < 6 ? kNames[state] : "?";
}

const char *log_event_name(mesim::LogEvent e) {
	static const char *const kNames[] = { "depart", "queue", "board", "alight", "arrive", "cancel", "returned", "reroute",
		"hospital", "discharged", "denied", "free_way", "post_queue", "post_pass", "post_cancel" };
	const size_t i = size_t(e);
	return i < sizeof(kNames) / sizeof(kNames[0]) ? kNames[i] : "?";
}

// Коды карточки (#47): как в ядре (population.h, schedule.h, mobility.h, trip_planner.h).
template <size_t N>
String code_name(const char *const (&names)[N], size_t i) {
	return String(i < N ? names[i] : "?");
}
const char *const kSocio[] = { "low", "middle", "upper_middle", "high" };
const char *const kTransport[] = { "accompanied", "transit_walk", "car" };
const char *const kContact[] = { "low", "medium", "high" };
const char *const kHealth[] = { "robust", "typical", "chronic", "fragile" };
const char *const kBehavior[] = { "careless", "average", "careful", "strict" };
const char *const kPatterns[] = { "weekdays", "shifts", "nights" };
const char *const kTripKinds[] = { "outbound", "back", "visit", "visit_back", "clinic", "clinic_back" };
const char *const kLegKinds[] = { "walk", "car", "ride" };

int64_t or_minus_one(uint32_t value, uint32_t none) {
	return value == none ? int64_t(-1) : int64_t(value);
}

Dictionary trip_dict(const mesim::SelectedPerson &p) {
	const mesim::TripRoute &r = p.trip;
	Dictionary d;
	d["ok"] = p.trip_ok;
	d["current"] = r.current;
	d["kind"] = code_name(kTripKinds, size_t(r.kind));
	d["mode"] = String(mesim::trip_mode_name(r.mode));
	d["rerouted"] = r.rerouted;
	d["returning"] = r.returning;
	d["depart"] = or_minus_one(r.depart, mesim::kNoEvent);
	d["from_ref"] = String::utf8(p.trip_from_ref.c_str());
	d["to_ref"] = String::utf8(p.trip_to_ref.c_str());
	d["time_s"] = int64_t(r.geometry.time_s);
	PackedVector2Array points;
	points.resize(int64_t(r.geometry.points.size()));
	for (size_t i = 0; i < r.geometry.points.size(); ++i) {
		points.set(int64_t(i), Vector2(float(r.geometry.points[i].x), float(r.geometry.points[i].y)));
	}
	d["points"] = points;
	Array legs;
	for (size_t i = 0; i < r.geometry.legs.size(); ++i) {
		const mesim::TripLeg &leg = r.geometry.legs[i];
		Dictionary l;
		l["kind"] = code_name(kLegKinds, size_t(leg.kind));
		l["first"] = int64_t(leg.first);
		l["count"] = int64_t(leg.count);
		l["duration_s"] = int64_t(leg.duration_s);
		if (leg.kind == mesim::LegKind::ride) {
			l["route_ref"] = String::utf8(p.leg_refs[i].c_str());
			l["mode"] = String(mesim::transit_mode_name(p.leg_modes[i]));
			l["stops"] = int64_t(leg.alight - leg.board);
		}
		legs.push_back(l);
	}
	d["legs"] = legs;
	return d;
}

// Болезнь выбранного (#119): стадия, переходы и заражение — истинные значения, источник — модельная атрибуция.
Dictionary disease_dict(const mesim::SelectedPerson &p) {
	Dictionary d;
	d["stage"] = String(mesim::stage_name(mesim::Stage(p.stage)));
	d["infected"] = p.infected;
	if (!p.infected) {
		return d;
	}
	const mesim::InfectionRecord &r = p.infection;
	const bool placed = r.place.a != mesim::kNoGroup;
	d["time"] = int64_t(r.time);
	d["source"] = or_minus_one(r.source, mesim::kNoSource);
	d["kind"] = placed ? String(mesim::presence_kind_name(r.place.kind)) : String();
	d["ref"] = String::utf8(p.infection_ref.c_str());
	if (placed && r.place.kind == mesim::PresenceKind::ride) {
		d["mode"] = String(mesim::transit_mode_name(p.infection_mode));
		d["day"] = int64_t(r.place.a);
		d["run"] = int64_t(r.place.b);
		d["wagon"] = int64_t(r.place.c);
	}
	PackedInt32Array chain;
	for (uint32_t id : p.infection_chain) {
		chain.push_back(int32_t(id));
	}
	d["chain"] = chain;
	Array stages;
	for (const mesim::StageRecord &s : p.stages) {
		Dictionary e;
		e["time"] = int64_t(s.time);
		e["stage"] = String(mesim::stage_name(s.to));
		stages.push_back(e);
	}
	d["stages"] = stages;
	if (p.has_care) {
		const mesim::CareRecord &c = p.care;
		Dictionary care;
		care["state"] = String(mesim::care_state_name(c.state));
		care["clinic_ref"] = String::utf8(p.clinic_ref.c_str());
		care["booked"] = or_minus_one(c.booked, mesim::kNoEvent);
		care["slot"] = or_minus_one(c.slot, mesim::kNoEvent);
		care["missed"] = int64_t(c.missed);
		care["result"] = or_minus_one(c.result, mesim::kNoEvent);
		care["positive"] = c.positive;
		care["isolated_until"] = int64_t(c.isolated_until);
		d["care"] = care;
	}
	if (p.has_bed) {
		const mesim::BedRecord &b = p.bed;
		Dictionary bed;
		bed["state"] = String(mesim::bed_state_name(b.state));
		bed["hospital_ref"] = String::utf8(p.hospital_ref.c_str());
		bed["need"] = int64_t(b.need);
		bed["assigned"] = or_minus_one(b.assigned, mesim::kNoEvent);
		bed["admitted"] = or_minus_one(b.admitted, mesim::kNoEvent);
		bed["closed"] = or_minus_one(b.closed, mesim::kNoEvent);
		bed["result"] = or_minus_one(b.result, mesim::kNoEvent);
		bed["positive"] = b.positive;
		bed["isolated_until"] = int64_t(b.isolated_until);
		d["bed"] = bed;
	}
	return d;
}

Dictionary selected_dict(const mesim::SelectedPerson &p, bool disease) {
	Dictionary d;
	d["id"] = int64_t(p.id);
	d["age"] = int64_t(p.age);
	d["role"] = String(mesim::role_name(mesim::Role(p.role)));
	d["flags"] = int64_t(p.flags);
	d["profile"] = int64_t(p.profile);
	const mesim::ProfileCodes codes = mesim::decode_profile(p.profile);
	d["socio"] = code_name(kSocio, codes.socio);
	d["transport"] = code_name(kTransport, codes.transport);
	d["contact"] = code_name(kContact, codes.contact);
	d["health"] = code_name(kHealth, codes.health);
	d["behavior"] = code_name(kBehavior, codes.behavior);
	d["household"] = int64_t(p.household);
	d["household_size"] = int64_t(p.household_size);
	d["home"] = int64_t(p.home);
	d["home_ref"] = String::utf8(p.home_ref.c_str());
	d["place"] = or_minus_one(p.place, mesim::kRouteNone);
	d["place_ref"] = String::utf8(p.place_ref.c_str());
	d["place_index"] = or_minus_one(p.place_index, mesim::kPlaceNone);
	const bool has_place = p.place_index != mesim::kPlaceNone && p.place_index != mesim::kPlaceUnknown;
	d["place_kind"] = has_place ? String(mesim::place_kind_name(mesim::PlaceKind(p.place_kind))) : String();
	d["place_capacity"] = int64_t(p.place_capacity);
	d["group"] = or_minus_one(p.group, mesim::kGroupNone);
	d["group_size"] = int64_t(p.group_size);
	d["regular"] = p.regular;
	d["arrive_s"] = int64_t(p.arrive_s);
	d["leave_s"] = int64_t(p.leave_s);
	d["pattern"] = code_name(kPatterns, p.pattern);
	d["where"] = String(mesim::whereabouts_name(p.location.where));
	d["a"] = int64_t(p.location.a);
	d["b"] = int64_t(p.location.b);
	d["c"] = int64_t(p.location.c);
	d["location_ref"] = String::utf8(p.location_ref.c_str());
	d["route"] = or_minus_one(p.route, mesim::kRouteNone);
	d["route_ref"] = String::utf8(p.route_ref.c_str());
	d["route_mode"] = p.route != mesim::kRouteNone ? String(mesim::transit_mode_name(p.route_mode)) : String();
	d["x"] = p.x;
	d["y"] = p.y;
	d["trip"] = trip_dict(p);
	d["journaled"] = p.journaled;
	d["journal_pinned"] = p.journal_pinned;
	d["journal_since"] = p.journal_since;
	Array journal;
	for (const mesim::LogRecord &r : p.journal) {
		Dictionary e;
		e["time"] = int64_t(r.time);
		e["event"] = String(log_event_name(r.event));
		e["a"] = int64_t(r.a);
		e["b"] = int64_t(r.b);
		e["c"] = int64_t(r.c);
		journal.push_back(e);
	}
	d["journal"] = journal;
	Dictionary routes;  // номер маршрута записи журнала → {ref, mode}
	for (size_t i = 0; i < p.journal_routes.size(); ++i) {
		Dictionary r;
		r["ref"] = String::utf8(p.journal_route_refs[i].c_str());
		r["mode"] = String(mesim::transit_mode_name(p.journal_route_modes[i]));
		routes[int64_t(p.journal_routes[i])] = r;
	}
	d["journal_routes"] = routes;
	if (p.route != mesim::kRouteNone) {
		Dictionary r;
		r["ref"] = String::utf8(p.route_ref.c_str());
		r["mode"] = String(mesim::transit_mode_name(p.route_mode));
		routes[int64_t(p.route)] = r;
	}
	if (disease) {
		d["disease"] = disease_dict(p);
	}
	return d;
}

double ms_since(Clock::time_point start) {
	return std::chrono::duration<double, std::milli>(Clock::now() - start).count();
}

String hex64(uint64_t value) {
	char text[17];
	std::snprintf(text, sizeof text, "%016llx", (unsigned long long)value);
	return String(text);
}

// Точки снимка по участкам 2 км (#46): {Vector2i(ix, iy): {vertices, uv, indices, ids}} — меш из квадратов
// по точке: четыре вершины в положении жителя, UV.x = угол (±1) + 4 × (вид местонахождения + 16 × стадия), UV.y = угол
// (шейдер game/shaders/map_person.gdshader раздвигает углы на радиус в пикселях и берёт цвет вида из
// палитры). ids — ID точек в порядке квадратов (по возрастанию); рисуются сначала восприимчивые, потом
// остальные стадии, иначе больного закрыли бы соседи по дому. Без болезни в снимке стадия — 0. Участок точки — по её положению, как в ядре.
// MultiMesh здесь не годится: в Compatibility-рендере 2D MultiMesh на сотнях тысяч экземпляров в 20 раз
// медленнее такого меша (замер #46).
Dictionary point_tiles(const mesim::Snapshot &s) {
	const size_t n = s.point_id.size();
	std::vector<uint64_t> key(n);
	std::vector<uint64_t> keys;
	for (size_t i = 0; i < n; ++i) {
		const int32_t ix = int32_t(std::floor(s.point_xy[i * 2] / float(mesim::kSnapshotTileM)));
		const int32_t iy = int32_t(std::floor(s.point_xy[i * 2 + 1] / float(mesim::kSnapshotTileM)));
		key[i] = uint64_t(uint32_t(iy)) << 32 | uint32_t(ix);
		keys.push_back(key[i]);
	}
	std::sort(keys.begin(), keys.end());
	keys.erase(std::unique(keys.begin(), keys.end()), keys.end());
	std::vector<uint32_t> count(keys.size(), 0), slot(n);
	for (size_t i = 0; i < n; ++i) {
		slot[i] = uint32_t(std::lower_bound(keys.begin(), keys.end(), key[i]) - keys.begin());
		++count[slot[i]];
	}
	struct Tile {
		PackedVector2Array vertices, uv;
		PackedInt32Array indices, ids;
		Vector2 *v = nullptr, *t = nullptr;
		int32_t *x = nullptr, *id = nullptr;
		int32_t next = 0, front = 0, back = 0;  // индексы: восприимчивые — с начала, остальные — с конца
	};
	std::vector<Tile> tiles(keys.size());
	for (size_t k = 0; k < keys.size(); ++k) {
		Tile &t = tiles[k];
		t.vertices.resize(int64_t(count[k]) * 4);
		t.uv.resize(int64_t(count[k]) * 4);
		t.indices.resize(int64_t(count[k]) * 6);
		t.ids.resize(int64_t(count[k]));
		t.v = t.vertices.ptrw();
		t.t = t.uv.ptrw();
		t.x = t.indices.ptrw();
		t.id = t.ids.ptrw();
		t.back = int32_t(count[k]);
	}
	const bool staged = !s.point_stage.empty();
	static const float kCorner[4][2] = { { -1, -1 }, { 1, -1 }, { 1, 1 }, { -1, 1 } };
	for (size_t i = 0; i < n; ++i) {
		Tile &t = tiles[slot[i]];
		const Vector2 p(s.point_xy[i * 2], s.point_xy[i * 2 + 1]);
		const int stage = staged ? s.point_stage[i] : 0;
		const float code = 4.0f * float(s.point_where[i] + 16 * stage);
		const int32_t base = t.next * 4;
		for (int c = 0; c < 4; ++c) {
			t.v[base + c] = p;
			t.t[base + c] = Vector2(kCorner[c][0] + code, kCorner[c][1]);
		}
		int32_t *x = t.x + (stage == 0 ? t.front++ : --t.back) * 6;
		x[0] = base;
		x[1] = base + 1;
		x[2] = base + 2;
		x[3] = base;
		x[4] = base + 2;
		x[5] = base + 3;
		t.id[t.next++] = int32_t(s.point_id[i]);
	}
	Dictionary out;
	for (size_t k = 0; k < keys.size(); ++k) {
		Dictionary tile;
		tile["vertices"] = tiles[k].vertices;
		tile["uv"] = tiles[k].uv;
		tile["indices"] = tiles[k].indices;
		tile["ids"] = tiles[k].ids;
		out[Vector2i(int32_t(uint32_t(keys[k])), int32_t(uint32_t(keys[k] >> 32)))] = tile;
	}
	return out;
}

} // namespace

void SimSession::_bind_methods() {
	ClassDB::bind_method(D_METHOD("start", "package_dir", "scenario_json", "store_dir", "threads"), &SimSession::start, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("stop"), &SimSession::stop);
	ClassDB::bind_method(D_METHOD("get_status"), &SimSession::get_status);
	ClassDB::bind_method(D_METHOD("set_speed", "intervals_per_second"), &SimSession::set_speed);
	ClassDB::bind_method(D_METHOD("run_until", "time"), &SimSession::run_until);
	ClassDB::bind_method(D_METHOD("request_snapshot", "tiles", "max_points", "selected", "with_hash", "with_disease"),
			&SimSession::request_snapshot, DEFVAL(false), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("set_snapshot_period_ms", "period_ms"), &SimSession::set_snapshot_period_ms);
	ClassDB::bind_method(D_METHOD("set_journal", "id", "on"), &SimSession::set_journal);
	ClassDB::bind_method(D_METHOD("issue_decree", "measure", "places"), &SimSession::issue_decree, DEFVAL(PackedStringArray()));
	ClassDB::bind_method(D_METHOD("repeal_decree", "measure", "index"), &SimSession::repeal_decree, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("request_cordon_preview", "points", "decree"), &SimSession::request_cordon_preview, DEFVAL(-1));
	ClassDB::bind_method(D_METHOD("get_cordon_preview"), &SimSession::get_cordon_preview);
	ClassDB::bind_method(D_METHOD("get_decrees_sent"), &SimSession::get_decrees_sent);
	ClassDB::bind_method(D_METHOD("issue_cordon", "points", "streets"), &SimSession::issue_cordon);
	ClassDB::bind_method(D_METHOD("add_cordon_post", "index", "inner", "outer"), &SimSession::add_cordon_post);
	ClassDB::bind_method(D_METHOD("remove_cordon_post", "index", "number"), &SimSession::remove_cordon_post);
	ClassDB::bind_static_method("SimSession", D_METHOD("points_near", "vertices", "center", "radius"), &SimSession::points_near);
	ClassDB::bind_method(D_METHOD("get_snapshot", "force"), &SimSession::get_snapshot, DEFVAL(false));
	BIND_CONSTANT(kSpeedMax);
}

SimSession::~SimSession() {
	stop();
}

Dictionary SimSession::start(const String &package_dir, const String &scenario_json, const String &store_dir, int threads) {
	stop();
	Dictionary result;
	mesim::ScenarioConfig scenario;
	const CharString text = scenario_json.utf8();
	const mesim::Status st = mesim::parse_scenario(std::string(text.get_data(), size_t(text.length())), scenario);
	result["ok"] = st.ok();
	result["code"] = String(mesim::status_code_name(st.code));
	result["message"] = String::utf8(st.message.c_str());
	if (!st.ok()) {
		std::lock_guard<std::mutex> lock(control_mutex_);
		state_ = State::failed;
		failure_ = st;
		return result;
	}
	mesim::SessionOptions options;
	options.store_dir = store_dir.utf8().get_data();
	options.threads = unsigned(std::max(0, threads));
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		state_ = State::preparing;
		failure_ = mesim::Status::success();
		scenario_ = scenario;
		speed_ = 0;
		run_until_ = -1;
		commands_.clear();
		cordon_drafts_.clear();
		decrees_sent_ = decrees_taken_ = decrees_done_ = 0;
		decree_error_.clear();
		preview_ = mesim::CordonPreview();
		preview_request_ = preview_done_ = 0;
		report_ = mesim::SessionReport();
		package_context_.clear();
		end_time_ = int64_t(scenario.days) * mesim::kSecondsPerDay;
		interval_s_ = scenario.clock.interval_s;
		persons_ = 0;
		memory_bytes_ = 0;
		prepare_s_ = 0.0;
		last_advance_ms_ = 0.0;
		intervals_per_s_ = 0.0;
		skipped_snapshots_ = 0;
	}
	cancel_.store(false);
	stage_.store(uint8_t(mesim::SessionStage::idle));
	now_.store(0);
	result["scenario"] = String::utf8(scenario.name.c_str());
	worker_ = std::thread(&SimSession::run, this, std::string(package_dir.utf8().get_data()), scenario, options);
	return result;
}

void SimSession::stop() {
	cancel_.store(true);
	wake_.notify_all();
	if (worker_.joinable()) {
		worker_.join();
	}
	session_.clear();
	cancel_.store(false);
	stage_.store(uint8_t(mesim::SessionStage::idle));
	now_.store(0);
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		state_ = State::idle;
		failure_ = mesim::Status::success();
		speed_ = 0;
		run_until_ = -1;
		commands_.clear();
		cordon_drafts_.clear();
		decrees_sent_ = decrees_taken_ = decrees_done_ = 0;
		decree_error_.clear();
		preview_ = mesim::CordonPreview();
		preview_request_ = preview_done_ = 0;
	}
	std::lock_guard<std::mutex> lock(snapshot_mutex_);
	for (int i = 0; i < kBuffers; ++i) {
		buffers_[i] = mesim::Snapshot();
		buffer_version_[i] = 0;
		readers_[i] = 0;
	}
	published_ = -1;
	read_version_ = published_version_;
}

void SimSession::set_failure(State state, const mesim::Status &status) {
	std::lock_guard<std::mutex> lock(control_mutex_);
	state_ = state;
	failure_ = status;
}

void SimSession::run(std::string package_dir, mesim::ScenarioConfig scenario, mesim::SessionOptions options) {
	options.cancel = &cancel_;
	options.stage = &stage_;
	const auto t0 = Clock::now();
	mesim::SessionReport report;
	const mesim::Status st = session_.create(package_dir, scenario, options, &report);
	if (!st.ok()) {
		session_.clear();
		set_failure(st.code == mesim::StatusCode::cancelled ? State::cancelled : State::failed, st);
		return;
	}
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		state_ = State::ready;
		report_ = report;
		package_context_ = session_.package_context();
		end_time_ = session_.end_time();
		interval_s_ = session_.interval_s();
		persons_ = session_.persons();
		memory_bytes_ = report.memory_bytes;
		prepare_s_ = ms_since(t0) / 1000.0;
	}
	loop();
	session_.clear();
}

// Темп: при скорости v за время dt копится v·dt интервалов (не больше 1 + v/10, чтобы отставание не
// догонялось рывком); интервал исполняется, когда накоплен целый. Расчёт не ждёт интерфейс: снимок
// публикуется не чаще периода, а без свободного буфера пропускается.
void SimSession::loop() {
	double budget = 0.0;
	auto last = Clock::now();
	auto last_publish = Clock::time_point();
	auto rate_start = Clock::now();
	uint64_t rate_count = 0;
	uint64_t published_request = 0;
	int64_t published_time = -1;
	while (true) {
		std::unique_lock<std::mutex> lock(control_mutex_);
		if (cancel_.load()) {
			break;
		}
		// Команды — на текущую границу: применятся в начале следующего исполненного интервала.
		for (mesim::Command &command : commands_) {
			int64_t applied_at = 0;
			command.time = session_.now();
			session_.submit(command, applied_at);  // после конца сценария — отказ, команда не нужна
		}
		commands_.clear();
		for (const CordonDraft &draft : cordon_drafts_) {
			uint32_t proposal = 0;
			int64_t applied_at = 0;
			mesim::Status st = session_.propose_cordon(draft.points, draft.streets, proposal);
			if (st.ok()) {
				st = session_.submit({ session_.now(), mesim::kCommandCordon, 0, int64_t(proposal) }, applied_at);
			}
			decree_error_ = st.message;
		}
		cordon_drafts_.clear();
		decrees_taken_ = decrees_sent_;
		if (preview_done_ != preview_request_) {
			const int64_t wanted = preview_request_;
			const mesim::Polygon points = preview_points_;
			const uint32_t decree = preview_decree_;
			lock.unlock();
			mesim::CordonPreview made = session_.preview_cordon(points, decree);
			lock.lock();
			preview_ = std::move(made);
			preview_done_ = wanted;
			continue;
		}
		const auto now = Clock::now();
		const double dt = std::chrono::duration<double>(now - last).count();
		last = now;
		const int64_t t = session_.now();
		const bool at_end = t >= session_.end_time() || session_.measures().bankrupt();
		if (run_until_ >= 0 && run_until_ <= t) {
			run_until_ = -1;
		}
		bool advance = false;
		if (at_end) {
			budget = 0.0;
			run_until_ = -1;
			if (state_ == State::ready) {
				state_ = State::finished;
			}
		} else if (run_until_ > t || speed_ == kSpeedMax) {
			advance = true;
		} else if (speed_ > 0) {
			budget = std::min(budget + dt * speed_, 1.0 + speed_ * 0.1);
			advance = budget >= 1.0;
		} else {
			budget = 0.0;
		}
		// Настоящая остановка (пауза или конец сценария), а не ожидание следующего интервала по темпу.
		const bool stopped = at_end || (speed_ == 0 && run_until_ <= t);
		const bool request_changed = request_version_ != published_request;
		const bool time_changed = t != published_time;
		const bool period_passed = ms_since(last_publish) >= snapshot_period_ms_;
		// Период снимков соблюдается и в ожидании темпа; сразу — только смена запроса и настоящая остановка.
		const bool publish_due = request_changed || (time_changed && (stopped || period_passed));
		if (!advance && !publish_due) {
			const double wait_s = speed_ > 0 && !at_end ? std::max(0.001, (1.0 - budget) / speed_) : 1.0;
			wake_.wait_for(lock, std::chrono::duration<double>(wait_s));
			continue;
		}
		mesim::SnapshotRequest request;
		if (publish_due) {
			request = request_;
		}
		const uint64_t request_version = request_version_;
		lock.unlock();

		if (advance) {
			const auto a0 = Clock::now();
			const mesim::Status st = session_.advance_to(t + session_.interval_s());
			if (!st.ok()) {
				set_failure(State::failed, st);
				break;
			}
			budget = std::max(0.0, budget - 1.0);
			now_.store(session_.now());
			++rate_count;
			const double rate_s = std::chrono::duration<double>(Clock::now() - rate_start).count();
			std::lock_guard<std::mutex> guard(control_mutex_);
			last_advance_ms_ = ms_since(a0);
			decrees_done_ = decrees_taken_;
			if (rate_s >= 1.0) {
				intervals_per_s_ = double(rate_count) / rate_s;
				rate_count = 0;
				rate_start = Clock::now();
			}
		} else if (stopped) {
			std::lock_guard<std::mutex> guard(control_mutex_);
			intervals_per_s_ = 0.0;
			rate_count = 0;
			rate_start = Clock::now();
		}
		if (publish_due) {
			if (publish(request)) {
				published_request = request_version;
				published_time = session_.now();
				last_publish = Clock::now();
			} else {
				std::unique_lock<std::mutex> guard(control_mutex_);
				++skipped_snapshots_;
				if (!advance) {
					wake_.wait_for(guard, std::chrono::milliseconds(5));
				}
			}
		}
	}
}

bool SimSession::publish(const mesim::SnapshotRequest &request) {
	int target = -1;
	{
		std::lock_guard<std::mutex> lock(snapshot_mutex_);
		for (int i = 0; i < kBuffers; ++i) {
			if (i != published_ && readers_[i] == 0) {
				target = i;
				break;
			}
		}
	}
	if (target < 0) {
		return false;
	}
	session_.fill_snapshot(request, buffers_[target]);
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		buffer_decrees_[target] = decrees_done_;
	}
	std::lock_guard<std::mutex> lock(snapshot_mutex_);
	buffer_version_[target] = ++published_version_;
	published_ = target;
	return true;
}

Dictionary SimSession::get_status() const {
	Dictionary status;
	const uint8_t stage = stage_.load();
	std::lock_guard<std::mutex> lock(control_mutex_);
	status["state"] = String(state_name(int(state_)));
	status["stage"] = int64_t(stage);
	status["stages"] = int64_t(mesim::kSessionStages);
	status["stage_name"] = String::utf8(mesim::session_stage_name(mesim::SessionStage(stage)));
	status["code"] = String(mesim::status_code_name(failure_.code));
	status["message"] = String::utf8(failure_.message.c_str());
	const int64_t time = now_.load();
	status["time"] = time;
	status["weekday"] = int64_t(mesim::weekday(scenario_.clock, time));
	status["end_time"] = end_time_;
	status["interval_s"] = int64_t(interval_s_);
	status["speed"] = int64_t(speed_);
	status["run_until"] = run_until_;
	status["persons"] = int64_t(persons_);
	status["scenario"] = String::utf8(scenario_.name.c_str());
	status["package"] = String::utf8(package_context_.c_str());
	status["memory_bytes"] = int64_t(memory_bytes_);
	status["prepare_s"] = prepare_s_;
	status["places_from_store"] = report_.places_from_store;
	status["plans_from_store"] = report_.plans_from_store;
	status["last_advance_ms"] = last_advance_ms_;
	status["intervals_per_s"] = intervals_per_s_;
	status["decree_error"] = String::utf8(decree_error_.c_str());
	status["skipped_snapshots"] = int64_t(skipped_snapshots_);
	return status;
}

void SimSession::set_speed(int intervals_per_second) {
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		speed_ = intervals_per_second < 0 ? kSpeedMax : intervals_per_second;
	}
	wake_.notify_all();
}

void SimSession::run_until(int64_t time) {
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		run_until_ = std::max<int64_t>(-1, time);
	}
	wake_.notify_all();
}

void SimSession::request_snapshot(const PackedInt32Array &tiles, int max_points, const PackedInt32Array &selected,
		bool with_hash, bool with_disease) {
	mesim::SnapshotRequest request;
	request.tiles.assign(tiles.ptr(), tiles.ptr() + tiles.size());
	request.max_points = uint32_t(std::clamp<int64_t>(max_points, 0, mesim::kSnapshotPointLimit));
	for (int64_t i = 0; i < selected.size() && request.selected.size() < mesim::kMaxJournalIds; ++i) {
		if (selected[i] >= 0) {
			request.selected.push_back(uint32_t(selected[i]));
		}
	}
	request.with_hash = with_hash;
	request.with_disease = with_disease;
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		request_ = std::move(request);
		++request_version_;
	}
	wake_.notify_all();
}

void SimSession::set_journal(int64_t id, bool on) {
	if (id < 0 || id >= (int64_t(1) << 31)) {
		return;
	}
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		commands_.push_back(mesim::Command{ 0, on ? mesim::kCommandJournalOn : mesim::kCommandJournalOff, uint32_t(id), 0 });
	}
	wake_.notify_all();
}

void SimSession::push_command(uint32_t kind, uint32_t target, int64_t value) {
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		commands_.push_back(mesim::Command{ 0, kind, target, value });
		++decrees_sent_;
	}
	wake_.notify_all();
}

int64_t SimSession::get_decrees_sent() const {
	std::lock_guard<std::mutex> lock(control_mutex_);
	return decrees_sent_;
}

void SimSession::issue_decree(const String &measure, const PackedStringArray &places) {
	int64_t value = 0;
	for (int k = 0; k < mesim::kPresenceKinds; ++k) {
		if (places.has(String(mesim::presence_kind_name(mesim::PresenceKind(k))))) {
			value |= int64_t(1) << k;
		}
	}
	for (int m = 0; m < mesim::kMeasures; ++m) {
		if (measure == String(mesim::measure_name(mesim::Measure(m)))) {
			push_command(mesim::kCommandDecree, uint32_t(m), value);
		}
	}
}

void SimSession::repeal_decree(const String &measure, int64_t index) {
	if (index < 0 || index >= int64_t(UINT32_MAX)) {
		return;
	}
	if (measure == String(mesim::measure_name(mesim::Measure::cordon))) {
		push_command(mesim::kCommandCordonRepeal, uint32_t(index), 0);
	}
	for (int m = 0; m < mesim::kMeasures; ++m) {
		if (measure == String(mesim::measure_name(mesim::Measure(m)))) {
			push_command(mesim::kCommandRepeal, uint32_t(m), index + 1);
		}
	}
}

namespace {

mesim::Polygon polygon_of(const PackedVector2Array &points) {
	mesim::Polygon out;
	for (const Vector2 &p : points) {
		if (std::isfinite(p.x) && std::isfinite(p.y)) {
			out.push_back({ p.x, p.y });
		}
	}
	return out;
}

PackedVector2Array points_of(const mesim::Polygon &polygon) {
	PackedVector2Array out;
	for (const mesim::RoutePoint &p : polygon) {
		out.push_back(Vector2(float(p.x), float(p.y)));
	}
	return out;
}

} // namespace

int64_t SimSession::request_cordon_preview(const PackedVector2Array &points, int64_t decree) {
	int64_t request = 0;
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		preview_points_ = polygon_of(points);
		preview_decree_ = decree >= 0 ? uint32_t(decree) : mesim::kRouteNone;
		request = ++preview_request_;
	}
	wake_.notify_all();
	return request;
}

Dictionary SimSession::get_cordon_preview() const {
	Dictionary out;
	std::lock_guard<std::mutex> lock(control_mutex_);
	if (preview_done_ == 0 || preview_done_ != preview_request_) {
		return out;
	}
	out["request"] = preview_done_;
	out["ok"] = preview_.status.ok();
	out["message"] = String::utf8(preview_.status.message.c_str());
	out["polygon"] = points_of(preview_.polygon);
	out["area_km2"] = preview_.area_km2;
	out["persons"] = int64_t(preview_.persons);
	out["stops"] = int64_t(preview_.stops);
	Array streets;
	for (const mesim::PostSite &site : preview_.streets) {
		Dictionary x;
		x["inner"] = int64_t(site.inner);
		x["outer"] = int64_t(site.outer);
		x["position"] = Vector2(float(site.pos.x), float(site.pos.y));
		x["edge_s"] = int64_t(site.edge_s);
		streets.push_back(x);
	}
	out["streets"] = streets;
	return out;
}

void SimSession::issue_cordon(const PackedVector2Array &points, const PackedInt32Array &streets) {
	CordonDraft draft;
	draft.points = polygon_of(points);
	for (int64_t i = 0; i + 1 < streets.size(); i += 2) {
		draft.streets.emplace_back(uint32_t(streets[i]), uint32_t(streets[i + 1]));
	}
	{
		std::lock_guard<std::mutex> lock(control_mutex_);
		cordon_drafts_.push_back(std::move(draft));
		++decrees_sent_;
	}
	wake_.notify_all();
}

void SimSession::add_cordon_post(int64_t index, int inner, int outer) {
	if (index >= 0 && index < int64_t(UINT32_MAX) && inner >= 0 && outer >= 0) {
		push_command(mesim::kCommandCordonPost, uint32_t(index), int64_t(uint64_t(inner) << 32 | uint32_t(outer)));
	}
}

void SimSession::remove_cordon_post(int64_t index, int number) {
	if (index >= 0 && index < int64_t(UINT32_MAX) && number >= 0) {
		push_command(mesim::kCommandCordonPostOff, uint32_t(index), number);
	}
}

PackedInt32Array SimSession::points_near(const PackedVector2Array &vertices, const Vector2 &center, double radius) {
	std::vector<std::pair<double, int32_t>> hits;
	const Vector2 *v = vertices.ptr();
	const double r2 = radius * radius;
	for (int64_t i = 0; i + 3 < vertices.size(); i += 4) {
		const double dx = double(v[i].x) - center.x, dy = double(v[i].y) - center.y;
		const double d2 = dx * dx + dy * dy;
		if (d2 <= r2) {
			hits.emplace_back(d2, int32_t(i / 4));
		}
	}
	std::sort(hits.begin(), hits.end());
	PackedInt32Array out;
	out.resize(int64_t(hits.size()));
	for (size_t i = 0; i < hits.size(); ++i) {
		out.set(int64_t(i), hits[i].second);
	}
	return out;
}

void SimSession::set_snapshot_period_ms(int period_ms) {
	std::lock_guard<std::mutex> lock(control_mutex_);
	snapshot_period_ms_ = uint32_t(std::clamp(period_ms, 0, 60000));
}

namespace {

template <typename T, typename Get>
PackedInt64Array by_day(const std::vector<T> &days, Get get) {
	PackedInt64Array out;
	out.resize(int64_t(days.size()));
	for (size_t d = 0; d < days.size(); ++d) {
		out.set(int64_t(d), int64_t(get(days[d])));
	}
	return out;
}

Dictionary beds_dict(const mesim::Snapshot &s) {
	Dictionary beds;
	beds["total"] = int64_t(s.beds);
	beds["busy"] = int64_t(s.beds_busy);
	beds["waiting"] = int64_t(s.beds_waiting);
	return beds;
}

// Что видит мэр (#118): есть в каждом снимке, истинных чисел не содержит.
Dictionary mayor_dict(const mesim::Snapshot &s) {
	Dictionary mayor;
	mayor["cases"] = int64_t(s.report_cases);
	mayor["deaths"] = int64_t(s.report_deaths);
	mayor["cases_by_day"] = by_day(s.report_days, [](const mesim::ReportDay &d) { return d.cases; });
	mayor["deaths_by_day"] = by_day(s.report_days, [](const mesim::ReportDay &d) { return d.deaths; });
	if (s.has_hospitals) {
		mayor["beds"] = beds_dict(s);
	}
	return mayor;
}

// Меры мэра (#146): деньги и часы — в единицах игры; истинного соблюдения нет, только оценка по выборке.
Dictionary measures_dict(const mesim::Snapshot &s) {
	// Ядро считает деньги в 1/1000 суточной единицы, а она — 1 на 1000 жителей.
	const double unit = double(s.persons) / 1.0e6;
	const auto hours = [](uint64_t seconds) { return int64_t((seconds + 1800) / 3600); };
	Dictionary out;
	out["money"] = int64_t(std::llround(double(s.money) * unit));
	out["income"] = int64_t(std::llround(double(s.income) * unit));
	out["daily_cost"] = int64_t(std::llround(double(s.daily_cost) * unit));
	out["broke_at"] = s.broke_at == mesim::kNeverBroke ? int64_t(-1) : int64_t(s.broke_at);
	out["bankrupt"] = s.bankrupt;
	Array decrees;
	for (const mesim::MayorDecree &d : s.decrees) {
		Dictionary x;
		x["index"] = int64_t(d.index);
		x["measure"] = String(mesim::measure_name(d.measure));
		x["from"] = int64_t(d.from);
		x["active"] = d.active;
		x["ending"] = d.ending;
		x["daily_cost"] = int64_t(std::llround(double(d.daily) * unit));
		x["spent"] = int64_t(std::llround(double(d.spent) * unit));
		if (d.measure == mesim::Measure::masks) {
			Array places;
			for (int k = 0; k < mesim::kPresenceKinds; ++k) {
				if ((d.places >> k) & 1) {
					places.push_back(String(mesim::presence_kind_name(mesim::PresenceKind(k))));
				}
			}
			x["places"] = places;
		}
		if (d.asked > 0) {
			x["compliance"] = double(d.yes) / d.asked;
		}
		if (d.measure == mesim::Measure::cordon) {
			Array posts;
			for (const mesim::MayorPost &p : d.posts) {
				Dictionary post;
				post["number"] = int64_t(p.number);
				post["position"] = Vector2(p.x, p.y);
				post["inner"] = int64_t(p.inner);
				post["outer"] = int64_t(p.outer);
				post["working"] = p.working;
				post["removed"] = p.removed;
				post["waiting"] = int64_t(p.status.waiting);
				post["passed"] = int64_t(p.status.passed);
				post["max_wait_s"] = int64_t(p.status.max_wait_s);
				posts.push_back(post);
			}
			x["posts"] = posts;
			x["polygon"] = points_of(d.polygon);
			x["cancelled_day"] = int64_t(d.day.cancelled);
			x["cancelled"] = int64_t(d.total.cancelled);
			x["lost_h_day"] = hours(d.day.lost_s);
			x["lost_h"] = hours(d.total.lost_s);
		}
		decrees.push_back(x);
	}
	out["decrees"] = decrees;
	const auto money = [unit](int64_t milli) { return int64_t(std::llround(double(milli) * unit)); };
	const auto price = [&](const mesim::DecreePrice &p) {
		Dictionary x;
		x["from"] = int64_t(p.from);
		x["intro"] = money(p.intro);
		x["daily"] = money(p.daily);
		return x;
	};
	Dictionary prices;  // указ, изданный сейчас: у масок — за каждый вид мест, у кордона — без постов
	prices["masks"] = price(s.prices.masks);
	prices["remote"] = price(s.prices.remote);
	if (s.prices.has_cordon) {
		Dictionary cordon = price(s.prices.cordon);
		cordon["post_intro"] = money(s.prices.post_intro);
		cordon["post_daily"] = money(s.prices.post_daily);
		cordon["new_post"] = money(s.prices.new_post);
		cordon["new_post_from"] = int64_t(s.prices.new_post_from);
		cordon["max_posts"] = int64_t(s.prices.max_posts);
		cordon["max_zones"] = int64_t(s.prices.max_zones);
		prices["cordon"] = cordon;
	}
	out["prices"] = prices;
	Array log;
	for (const mesim::DecreeRecord &r : s.decree_log) {
		Dictionary x;
		x["time"] = int64_t(r.time);
		x["event"] = String(mesim::decree_event_name(r.event));
		x["index"] = int64_t(r.index);
		x["measure"] = String(mesim::measure_name(r.measure));
		x["money"] = int64_t(std::llround(double(r.money) * unit));
		log.push_back(x);
	}
	out["log"] = log;
	Dictionary lost;  // по закончившимся суткам
	lost["illness"] = by_day(s.activity, [&](const mesim::ActivityDay &d) { return hours(d.illness_s); });
	lost["remote"] = by_day(s.activity, [&](const mesim::ActivityDay &d) { return hours(d.remote_s); });
	lost["cordon"] = by_day(s.activity, [&](const mesim::ActivityDay &d) { return hours(d.cordon_s); });
	out["lost_h_by_day"] = lost;
	return out;
}

// Истинные ряды по суткам (#118): заражения и число жителей в каждой стадии к концу суток (последние — сейчас).
Dictionary truth_dict(const mesim::Snapshot &s) {
	Dictionary stages;
	for (int k = 0; k < mesim::kStages; ++k) {
		int64_t n = k == int(mesim::Stage::S) ? int64_t(s.persons) : 0;
		stages[String(mesim::stage_name(mesim::Stage(k)))] = by_day(s.disease_days, [&n, k](const mesim::DiseaseDay &d) {
			n += int64_t(d.entered[size_t(k)]) - int64_t(d.left[size_t(k)]);
			return n;
		});
	}
	Dictionary truth;
	truth["infections"] = by_day(s.disease_days, [](const mesim::DiseaseDay &d) { return d.entered[size_t(mesim::Stage::E)]; });
	truth["stages"] = stages;
	return truth;
}

// Болезнь в снимке (#115): истинные числа и журнал нулевого пациента.
void add_disease(const mesim::Snapshot &s, Dictionary &out) {
	Dictionary stages, infections;
	for (int k = 0; k < mesim::kStages; ++k) {
		stages[String(mesim::stage_name(mesim::Stage(k)))] = int64_t(s.stages[k]);
	}
	for (int k = 0; k < mesim::kPresenceKinds; ++k) {
		infections[String(mesim::presence_kind_name(mesim::PresenceKind(k)))] = int64_t(s.infections[k]);
	}
	out["stages"] = stages;
	out["infections"] = infections;
	out["truth"] = truth_dict(s);
	out["patient_zero"] = int64_t(s.patient_zero);
	out["patient_position"] = Vector2(s.patient_x, s.patient_y);
	Array course, infected;
	for (const mesim::StageRecord &r : s.patient_stages) {
		Dictionary d;
		d["time"] = int64_t(r.time);
		d["stage"] = String(mesim::stage_name(r.to));
		course.push_back(d);
	}
	for (const mesim::InfectionRecord &r : s.patient_infected) {
		if (r.source != s.patient_zero) {
			continue;  // запись о нём самом: источника нет
		}
		Dictionary d;
		d["time"] = int64_t(r.time);
		d["id"] = int64_t(r.id);
		d["kind"] = String(mesim::presence_kind_name(r.place.kind));
		infected.push_back(d);
	}
	out["patient_stages"] = course;
	out["patient_infected"] = infected;
	if (s.has_medicine) {  // обращение к врачу (#116)
		Dictionary care;
		for (int k = 0; k < mesim::kCareStates; ++k) {
			care[String(mesim::care_state_name(mesim::CareState(k)))] = int64_t(s.care[k]);
		}
		out["care"] = care;
		out["detected"] = int64_t(s.detected);
		out["missed_visits"] = int64_t(s.missed_visits);
		Array events;
		for (const mesim::CareEvent &e : s.patient_care) {
			Dictionary d;
			d["time"] = int64_t(e.time);
			d["event"] = String(mesim::care_event_name(e.kind));
			d["slot"] = or_minus_one(e.slot, mesim::kNoEvent);
			events.push_back(d);
		}
		out["patient_care"] = events;
		if (s.has_hospitals) {  // больница (#117)
			out["beds"] = beds_dict(s);
			Array stays;
			for (const mesim::HospitalEvent &e : s.patient_beds) {
				Dictionary d;
				d["time"] = int64_t(e.time);
				d["event"] = String(mesim::hospital_event_name(e.kind));
				stays.push_back(d);
			}
			out["patient_beds"] = stays;
		}
	}
}

} // namespace

Dictionary SimSession::get_snapshot(bool force) {
	Dictionary out;
	int index = -1;
	uint64_t version = 0;
	{
		std::lock_guard<std::mutex> lock(snapshot_mutex_);
		if (published_ < 0 || (!force && buffer_version_[published_] <= read_version_)) {
			return out;
		}
		index = published_;
		version = buffer_version_[index];
		++readers_[index];
	}
	const auto t0 = Clock::now();
	const mesim::Snapshot &s = buffers_[index];
	out["version"] = int64_t(version);
	out["time"] = s.time;
	out["decrees_done"] = buffer_decrees_[index];
	out["weekday"] = int64_t(s.weekday);
	out["persons"] = int64_t(s.persons);
	Dictionary counts;
	for (int w = 0; w < mesim::kWhereabouts; ++w) {
		counts[String(mesim::whereabouts_name(mesim::Whereabouts(w)))] = int64_t(s.counts[w]);
	}
	out["counts"] = counts;
	out["tile_x0"] = int64_t(s.tile_x0);
	out["tile_y0"] = int64_t(s.tile_y0);
	out["tile_nx"] = int64_t(s.tile_nx);
	out["tile_ny"] = int64_t(s.tile_ny);
	out["tile_size_m"] = int64_t(mesim::kSnapshotTileM);
	PackedInt32Array present, moving;
	present.resize(int64_t(s.tile_present.size()));
	moving.resize(int64_t(s.tile_moving.size()));
	for (size_t i = 0; i < s.tile_present.size(); ++i) {
		present.set(int64_t(i), int32_t(s.tile_present[i]));
		moving.set(int64_t(i), int32_t(s.tile_moving[i]));
	}
	out["tile_present"] = present;
	out["tile_moving"] = moving;
	out["beyond"] = int64_t(s.beyond);
	PackedFloat32Array xy;
	PackedInt32Array ids;
	PackedByteArray where;
	xy.resize(int64_t(s.point_xy.size()));
	ids.resize(int64_t(s.point_id.size()));
	where.resize(int64_t(s.point_where.size()));
	if (!s.point_xy.empty()) {
		std::copy(s.point_xy.begin(), s.point_xy.end(), xy.ptrw());
		std::copy(s.point_id.begin(), s.point_id.end(), ids.ptrw());
		std::copy(s.point_where.begin(), s.point_where.end(), where.ptrw());
	}
	out["point_xy"] = xy;
	out["point_id"] = ids;
	out["point_where"] = where;
	out["points_total"] = int64_t(s.points_total);
	out["point_tiles"] = point_tiles(s);
	Array selected;
	for (const mesim::SelectedPerson &p : s.selected) {
		selected.push_back(selected_dict(p, s.disease_shown));
	}
	out["selected"] = selected;
	out["journals"] = int64_t(s.journals);
	out["journal_refused"] = int64_t(s.journal_refused);
	out["journal_limit"] = int64_t(mesim::kMaxJournalIds);
	out["has_disease"] = s.has_disease;
	out["disease_shown"] = s.disease_shown;
	if (s.has_reports) {
		out["mayor"] = mayor_dict(s);
	}
	if (s.has_measures) {
		out["measures"] = measures_dict(s);
	}
	if (s.disease_shown) {
		add_disease(s, out);
	}
	if (s.has_hash) {
		out["state_hash"] = hex64(s.state_hash);
	}
	out["fill_usec"] = int64_t(s.fill_usec);
	out["memory_bytes"] = int64_t(s.memory_bytes());
	out["convert_usec"] = int64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - t0).count());
	{
		std::lock_guard<std::mutex> lock(snapshot_mutex_);
		--readers_[index];
	}
	read_version_ = version;
	return out;
}

} // namespace godot
