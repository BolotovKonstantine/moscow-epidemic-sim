// Тесты сессии ядра (#45): разбор сценария и отказы, подготовка мини-города пакета, хранилище мест и
// планов, продвижение по интервалам и порциями с одинаковым состоянием, снимок не меняет состояние,
// итоги снимка равны населению, предел точек, выбранные жители и журнал, команды на границах,
// конец сценария, отмена подготовки и повторный старт; интервалы 5, 10 и 15 минут дают одно состояние (#48).
// Болезнь (#115): отказы разбора, один нулевой пациент, его журнал, независимость от потоков и порций.
// Аргументы: каталог tests/fixtures/sim_mini, временный каталог и game/scenarios.

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "mesim/session.h"

using namespace mesim;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(condition)                                                                   \
	do {                                                                                   \
		++g_checks;                                                                        \
		if (!(condition)) {                                                                \
			++g_failures;                                                                  \
			std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition);      \
		}                                                                                  \
	} while (0)

constexpr int64_t kDay = kSecondsPerDay;

std::string scenario_text(const std::string &extra = "", const std::string &package = "\"id\": \"synthetic-mini-city\"") {
	return "{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"name\": \"мини-город\", \"package\": {" + package +
			"}, \"seed\": 20261013, \"start_weekday\": 0, \"interval_s\": 300, \"days\": 3, \"journal_ids\": [0, 5]" + extra +
			"}";
}

ScenarioConfig mini_scenario() {
	ScenarioConfig sc;
	const Status st = parse_scenario(scenario_text(), sc);
	CHECK(st.ok());
	return sc;
}

void test_parse() {
	ScenarioConfig sc;
	CHECK(parse_scenario(scenario_text(), sc).ok());
	CHECK(sc.package_id == "synthetic-mini-city" && sc.package_version.empty());
	CHECK(sc.seed == 20261013 && sc.days == 3 && sc.clock.interval_s == 300 && sc.clock.start_weekday == 0);
	CHECK(sc.journal_ids.size() == 2 && sc.journal_ids[1] == 5);
	CHECK(parse_scenario(scenario_text("", "\"id\": \"x\", \"version\": \"0.8.0\""), sc).ok() && sc.package_version == "0.8.0");

	auto code = [](const std::string &text) {
		ScenarioConfig c;
		const Status st = parse_scenario(text, c);
		CHECK(!st.ok() && !st.message.empty());
		return st.code;
	};
	CHECK(code("{") == StatusCode::format_error);
	CHECK(code("[]") == StatusCode::format_error);
	CHECK(code(scenario_text(", \"extra\": 1")) == StatusCode::format_error);
	CHECK(code(scenario_text("", "\"id\": \"x\", \"hash\": \"y\"")) == StatusCode::format_error);
	CHECK(code(scenario_text("", "\"id\": \"\"")) == StatusCode::format_error);
	CHECK(code("{\"format\": \"other\", \"schema_version\": 1}") == StatusCode::format_error);
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 9}") == StatusCode::version_mismatch);
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"package\": {\"id\": \"x\"}, \"seed\": -1, \"days\": 1}") ==
			StatusCode::format_error);
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"package\": {\"id\": \"x\"}, \"seed\": 1, \"days\": 0}") ==
			StatusCode::format_error);
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"package\": {\"id\": \"x\"}, \"seed\": 1, \"days\": 1, "
			   "\"interval_s\": 7}") == StatusCode::format_error);
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"package\": {\"id\": \"x\"}, \"seed\": 1, \"days\": 1, "
			   "\"interval_s\": 420}") == StatusCode::format_error);  // не делит сутки
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"package\": {\"id\": \"x\"}, \"seed\": 1, \"days\": 1, "
			   "\"start_weekday\": 7}") == StatusCode::format_error);
	std::string many = "[0";
	for (int i = 1; i <= 64; ++i) {
		many += "," + std::to_string(i);
	}
	CHECK(code("{\"format\": \"mesim-scenario\", \"schema_version\": 1, \"package\": {\"id\": \"x\"}, \"seed\": 1, \"days\": 1, "
			   "\"journal_ids\": " + many + "]}") == StatusCode::format_error);
	CHECK(read_scenario("/nonexistent/scenario.json", sc).code == StatusCode::io_error);
}

// Инварианты снимка: итоги равны населению, участки сходятся с итогами, точки в пределе и по ID.
void check_snapshot(const Session &session, const Snapshot &snap, const SnapshotRequest &request) {
	uint64_t total = 0, moving = 0;
	for (int w = 0; w < kWhereabouts; ++w) {
		total += snap.counts[w];
	}
	for (Whereabouts w : { Whereabouts::walk, Whereabouts::car, Whereabouts::wait, Whereabouts::ride, Whereabouts::back }) {
		moving += snap.counts[size_t(w)];
	}
	CHECK(total == session.persons() && snap.persons == session.persons());
	uint64_t present = 0, tile_moving = 0;
	CHECK(snap.tile_present.size() == size_t(snap.tile_nx) * snap.tile_ny && snap.tile_moving.size() == snap.tile_present.size());
	for (size_t t = 0; t < snap.tile_present.size(); ++t) {
		present += snap.tile_present[t];
		tile_moving += snap.tile_moving[t];
		CHECK(snap.tile_moving[t] <= snap.tile_present[t]);
	}
	CHECK(present + snap.beyond == session.persons() && tile_moving + snap.beyond_moving == moving);
	CHECK(snap.beyond_moving == snap.beyond);  // вне сетки — только в пути (остановки за границей)
	CHECK(snap.point_id.size() <= request.max_points && snap.point_id.size() <= snap.points_total);
	CHECK(snap.point_xy.size() == snap.point_id.size() * 2 && snap.point_where.size() == snap.point_id.size());
	for (size_t i = 1; i < snap.point_id.size(); ++i) {
		CHECK(snap.point_id[i - 1] < snap.point_id[i]);
	}
	uint64_t requested = 0;
	std::vector<uint8_t> seen(snap.tile_present.size(), 0);
	for (size_t i = 0; i + 1 < request.tiles.size(); i += 2) {
		const int64_t ix = request.tiles[i] - snap.tile_x0, iy = request.tiles[i + 1] - snap.tile_y0;
		if (ix >= 0 && iy >= 0 && ix < int64_t(snap.tile_nx) && iy < int64_t(snap.tile_ny) && !seen[iy * snap.tile_nx + ix]) {
			seen[iy * snap.tile_nx + ix] = 1;
			requested += snap.tile_present[iy * snap.tile_nx + ix];
		}
	}
	CHECK(snap.points_total == requested);
	// Точка — положение жителя (#46) в одном из запрошенных участков; у выбранного то же положение.
	for (size_t i = 0; i < snap.point_id.size(); ++i) {
		const int64_t ix = int64_t(std::floor(snap.point_xy[i * 2] / kSnapshotTileM)) - snap.tile_x0;
		const int64_t iy = int64_t(std::floor(snap.point_xy[i * 2 + 1] / kSnapshotTileM)) - snap.tile_y0;
		const bool inside = ix >= 0 && iy >= 0 && ix < int64_t(snap.tile_nx) && iy < int64_t(snap.tile_ny);
		CHECK(inside && seen[size_t(iy) * snap.tile_nx + size_t(ix)]);
		for (const SelectedPerson &p : snap.selected) {
			if (p.id == snap.point_id[i]) {
				CHECK(p.x == snap.point_xy[i * 2] && p.y == snap.point_xy[i * 2 + 1]);
			}
		}
	}
}

// Карточка выбранного (#47): семья, внешние ID дома и места, маршрут — у участков свой маршрут;
// в пути положение — на маршруте (кроме машины: точка на прямой от начала к цели, #46).
void check_selected(const SelectedPerson &p) {
	CHECK(p.household_size >= 1);
	CHECK(!p.home_ref.empty() && std::string("nwr").find(p.home_ref[0]) != std::string::npos);
	CHECK(p.place_ref.empty() == (p.place == kRouteNone));
	CHECK(!p.location_ref.empty());
	CHECK((p.route != kRouteNone) == (p.location.where == Whereabouts::wait || p.location.where == Whereabouts::ride));
	CHECK(p.route == kRouteNone || p.route_ref.rfind("r", 0) == 0);
	CHECK(p.trip_ok && p.leg_refs.size() == p.trip.geometry.legs.size() && p.leg_modes.size() == p.leg_refs.size());
	for (size_t i = 0; i < p.leg_refs.size(); ++i) {
		CHECK(p.leg_refs[i].empty() == (p.trip.geometry.legs[i].kind != LegKind::ride));
	}
	if (!p.trip.current || p.trip.mode == TripMode::car) {
		return;
	}
	double best = 1e18;
	const std::vector<RoutePoint> &pts = p.trip.geometry.points;
	for (const TripLeg &leg : p.trip.geometry.legs) {
		for (uint32_t k = leg.first; k + 1 < leg.first + leg.count; ++k) {
			const double ax = pts[k].x, ay = pts[k].y, bx = pts[k + 1].x - ax, by = pts[k + 1].y - ay;
			const double len = bx * bx + by * by;
			const double u = len > 0 ? std::clamp(((p.x - ax) * bx + (p.y - ay) * by) / len, 0.0, 1.0) : 0.0;
			best = std::min(best, std::hypot(p.x - (ax + u * bx), p.y - (ay + u * by)));
		}
		if (leg.count == 1) {
			best = std::min(best, std::hypot(p.x - pts[leg.first].x, p.y - pts[leg.first].y));
		}
	}
	CHECK(best < 1.0);
}

SnapshotRequest all_tiles(const Snapshot &shape, uint32_t max_points) {
	SnapshotRequest r;
	for (uint32_t iy = 0; iy < shape.tile_ny; ++iy) {
		for (uint32_t ix = 0; ix < shape.tile_nx; ++ix) {
			r.tiles.push_back(shape.tile_x0 + int32_t(ix));
			r.tiles.push_back(shape.tile_y0 + int32_t(iy));
		}
	}
	r.tiles.push_back(-100000);  // вне сетки — пропускается
	r.tiles.push_back(-100000);
	r.max_points = max_points;
	return r;
}

void test_failures(const std::string &fixture, const std::string &tmp) {
	Session session;
	SessionOptions opt;
	opt.store_dir = tmp + "/store-failures";
	ScenarioConfig sc = mini_scenario();
	ScenarioConfig other = sc;
	other.package_id = "moscow-2021";
	Status st = session.create(fixture, other, opt);
	CHECK(st.code == StatusCode::version_mismatch && !session.ready());
	other = sc;
	other.package_version = "9.9.9";
	CHECK(session.create(fixture, other, opt).code == StatusCode::version_mismatch);
	CHECK(session.create(fixture + "/missing", sc, opt).code == StatusCode::io_error && !session.ready());
	other = sc;
	other.journal_ids = { 0x7FFFFFF0u };
	CHECK(session.create(fixture, other, opt).code == StatusCode::format_error && !session.ready());

	// Отмена: поднятый заранее флаг прерывает подготовку, этап возвращается к «ожиданию».
	std::atomic<bool> cancel(true);
	std::atomic<uint8_t> stage(0);
	opt.cancel = &cancel;
	opt.stage = &stage;
	st = session.create(fixture, sc, opt);
	CHECK(st.code == StatusCode::cancelled && !session.ready() && stage.load() == uint8_t(SessionStage::idle));
	CHECK(session.advance_to(300).code == StatusCode::invalid_state);
	Snapshot snap;
	session.fill_snapshot(SnapshotRequest(), snap);
	CHECK(snap.persons == 0 && snap.tile_present.empty());
	CHECK(std::string(session_stage_name(SessionStage::plans)) == "регулярные поездки");
}

void test_session(const std::string &fixture, const std::string &tmp) {
	const std::string store = tmp + "/store";
	std::error_code ec;
	std::filesystem::remove_all(store, ec);
	const ScenarioConfig sc = mini_scenario();
	SessionOptions opt;
	opt.store_dir = store;
	std::atomic<uint8_t> stage(0);
	opt.stage = &stage;

	Session a;
	SessionReport rep;
	Status st = a.create(fixture, sc, opt, &rep);
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
	}
	CHECK(st.ok() && a.ready() && stage.load() == uint8_t(SessionStage::ready));
	if (!st.ok()) {
		return;
	}
	CHECK(!rep.places_from_store && !rep.plans_from_store && rep.memory_bytes > 0);
	CHECK(a.persons() > 0 && a.now() == 0 && a.end_time() == 3 * kDay && a.interval_s() == 300 && a.conserved());
	CHECK(a.package_context().rfind("synthetic-mini-city@", 0) == 0);

	// Команды: на границе не раньше now(); не на границе или после конца — отказ.
	int64_t at = -1;
	CHECK(a.submit(Command{ 0, 1, 0, 0 }, at).ok() && at == 0);
	CHECK(a.submit(Command{ 150, 1, 0, 0 }, at).code == StatusCode::invalid_state);
	CHECK(a.submit(Command{ 3 * kDay, 1, 0, 0 }, at).code == StatusCode::invalid_state);
	CHECK(a.submit(Command{ 300, 99, 3, 0 }, at).code == StatusCode::invalid_argument);
	CHECK(a.submit(Command{ 300, kCommandJournalOn, uint32_t(a.persons()), 0 }, at).code == StatusCode::invalid_argument);
	// Журнал жителя 3 по команде (#47): с 6:00 первых суток до полудня вторых; журнал сценария (0) не выключается.
	const int64_t on_at = 6 * 3600, off_at = kDay + 12 * 3600;
	CHECK(a.submit(Command{ on_at, kCommandJournalOn, 3, 0 }, at).ok() && at == on_at);
	CHECK(a.submit(Command{ off_at, kCommandJournalOff, 3, 0 }, at).ok());
	CHECK(a.submit(Command{ off_at, kCommandJournalOff, 0, 0 }, at).ok());
	CHECK(a.advance_to(450).code == StatusCode::invalid_argument);
	CHECK(a.advance_to(4 * kDay).code == StatusCode::invalid_argument);

	// Сессия a — по интервалу со снимком всех участков после каждого; b — из хранилища, неровными порциями.
	Snapshot snap;
	a.fill_snapshot(SnapshotRequest(), snap);
	check_snapshot(a, snap, SnapshotRequest());
	const SnapshotRequest every = all_tiles(snap, kSnapshotPointLimit);
	const SnapshotRequest few = all_tiles(snap, 7);
	SnapshotRequest half = every;  // каждый второй участок: точки только из них
	half.tiles.clear();
	for (size_t i = 0; i + 1 < every.tiles.size(); i += 4) {
		half.tiles.push_back(every.tiles[i]);
		half.tiles.push_back(every.tiles[i + 1]);
	}
	uint64_t max_moving = 0, max_fill = 0, current_trips = 0, next_trips = 0;
	size_t third_records = 0;
	bool hash_kept = true;
	for (int64_t t = 300; t <= 2 * kDay; t += 300) {
		CHECK(a.advance_to(t).ok());
		const uint64_t before = a.state_hash();
		SnapshotRequest r = (t / 300) % 3 == 0 ? half : (t / 300) % 2 ? every : few;
		r.selected = { 0, 5, 3, uint32_t(a.persons()), 0x7FFFFFFFu };
		r.with_hash = (t % 3600) == 0;
		a.fill_snapshot(r, snap);
		hash_kept = hash_kept && before == a.state_hash() && (!r.with_hash || snap.state_hash == before);
		check_snapshot(a, snap, r);
		CHECK(snap.time == t && snap.weekday == uint32_t(t / kDay) % 7);
		CHECK(snap.has_hash == r.with_hash);
		CHECK(snap.selected.size() == 3 && snap.selected[0].id == 0 && snap.selected[2].id == 3);
		CHECK(snap.selected[0].journaled && snap.selected[1].journaled && snap.selected[0].journal_pinned);
		CHECK(snap.selected[0].journal_since == 0 && !snap.selected[2].journal_pinned);
		const SelectedPerson &third = snap.selected[2];
		// Команда применяется в начале интервала со своей границы: на границе on_at она ещё ждёт.
		if (t > on_at && t <= off_at) {
			CHECK(third.journaled && third.journal_since == on_at && snap.journals == 3);
			for (const LogRecord &rec : third.journal) {
				CHECK(rec.id == 3 && rec.time >= on_at);
			}
			third_records = std::max(third_records, third.journal.size());
		} else {
			CHECK(!third.journaled && third.journal.empty() && third.journal_since == -1);
		}
		for (const SelectedPerson &sp : snap.selected) {
			check_selected(sp);
			current_trips += sp.trip.current;
			next_trips += !sp.trip.current && sp.trip.mode != TripMode::none;
		}
		if (r.tiles.size() == half.tiles.size()) {
			CHECK(snap.point_id.size() == snap.points_total);
		} else if (r.max_points == kSnapshotPointLimit) {
			CHECK(snap.points_total + snap.beyond == a.persons() && snap.point_id.size() == snap.points_total);
		} else {
			CHECK(snap.point_id.size() == 7);
		}
		const uint64_t moving = snap.counts[size_t(Whereabouts::walk)] + snap.counts[size_t(Whereabouts::car)];
		max_moving = std::max(max_moving, moving);
		max_fill = std::max(max_fill, snap.fill_usec);
	}
	CHECK(hash_kept);
	CHECK(max_moving > 0);  // в будний день кто-то в пути
	CHECK(third_records > 0 && current_trips > 0 && next_trips > 0);
	CHECK(!snap.selected[0].journal.empty());
	CHECK(a.conserved() && a.violation_count() == 0);
	std::printf("session: %llu жителей, участков %u×%u, в пути до %llu, снимок до %llu мкс\n",
			(unsigned long long)a.persons(), snap.tile_nx, snap.tile_ny, (unsigned long long)max_moving,
			(unsigned long long)max_fill);

	Session b;
	SessionReport rep_b;
	st = b.create(fixture, sc, opt, &rep_b);
	CHECK(st.ok() && rep_b.places_from_store && rep_b.plans_from_store);
	for (int64_t t : { int64_t(0), int64_t(300), int64_t(3600), int64_t(3900), int64_t(kDay + 7200), int64_t(2 * kDay) }) {
		CHECK(b.advance_to(t).ok());
	}
	CHECK(b.state_hash() == a.state_hash());

	// Без хранилища и в один поток — тот же результат; повторный create освобождает прежнее состояние.
	SessionOptions plain;
	plain.threads = 1;
	CHECK(b.create(fixture, sc, plain).ok() && b.now() == 0);
	CHECK(b.advance_to(2 * kDay).ok() && b.state_hash() == a.state_hash());
	CHECK(b.advance_to(3 * kDay).ok() && b.now() == 3 * kDay && b.conserved());
	CHECK(b.advance_to(3 * kDay + 300).code == StatusCode::invalid_argument);
	ScenarioConfig other_seed = sc;
	other_seed.seed = 7;
	CHECK(b.create(fixture, other_seed, plain).ok() && b.advance_to(2 * kDay).ok() && b.state_hash() != a.state_hash());
	b.clear();
	CHECK(!b.ready() && b.persons() == 0);
}

// Порции продвижения 5, 10 и 15 минут (#48): интервал сессии меняет только границы, на которых можно
// остановиться и подать команду, а не события. На общих границах (каждые 30 мин) за трое суток —
// одинаковые хеш, итоги и журнал жителей сценария; численность сходится, нарушений нет.
void test_interval_portions(const std::string &fixture, const std::string &tmp) {
	SessionOptions opt;
	opt.store_dir = tmp + "/store";
	Session s[3];
	const uint32_t intervals[3] = { 300, 600, 900 };
	for (int i = 0; i < 3; ++i) {
		ScenarioConfig sc = mini_scenario();
		sc.clock.interval_s = intervals[i];
		const Status st = s[i].create(fixture, sc, opt);
		CHECK(st.ok() && s[i].interval_s() == intervals[i]);
		if (!st.ok()) {
			return;
		}
	}
	bool same = true, conserved = true;
	uint64_t moving = 0;
	for (int64_t t = 1800; t <= 3 * kDay; t += 1800) {
		Snapshot snap[3];
		for (int i = 0; i < 3; ++i) {
			CHECK(s[i].advance_to(t).ok() && s[i].now() == t);
			SnapshotRequest r;
			r.selected = { 0, 5 };
			r.with_hash = true;
			s[i].fill_snapshot(r, snap[i]);
			conserved = conserved && s[i].conserved() && s[i].violation_count() == 0;
		}
		for (int i = 1; i < 3; ++i) {
			same = same && snap[i].state_hash == snap[0].state_hash &&
					std::equal(std::begin(snap[i].counts), std::end(snap[i].counts), std::begin(snap[0].counts)) &&
					snap[i].selected.size() == 2;
			for (size_t k = 0; same && k < snap[i].selected.size(); ++k) {
				const std::vector<LogRecord> &x = snap[i].selected[k].journal, &y = snap[0].selected[k].journal;
				same = x.size() == y.size() &&
						std::equal(x.begin(), x.end(), y.begin(), [](const LogRecord &p, const LogRecord &q) {
							return p.time == q.time && p.id == q.id && p.event == q.event && p.a == q.a && p.b == q.b &&
									p.c == q.c;
						});
			}
		}
		moving = std::max(moving, snap[0].counts[size_t(Whereabouts::walk)] + snap[0].counts[size_t(Whereabouts::car)] +
						snap[0].counts[size_t(Whereabouts::ride)]);
	}
	CHECK(same);
	CHECK(conserved);
	CHECK(moving > 0);
}

// ---------- Болезнь (#115) ----------

std::string replaced(std::string text, const std::string &from, const std::string &to) {
	const size_t at = text.rfind(from);
	CHECK(!text.empty() && at != std::string::npos);
	return at == std::string::npos ? text : text.replace(at, from.size(), to);
}

// Сценарий вспышки как есть, с мерами.
std::string measures_text(const std::string &scenarios, const std::string &from = "", const std::string &to = "") {
	std::ifstream in(scenarios + "/test_epidemic.json");
	const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
	return replaced(text, from, to);
}

// Он же без мер — сценарий версии 5.
std::string epidemic_text(const std::string &scenarios, const std::string &from = "", const std::string &to = "") {
	std::string text = measures_text(scenarios, "\"schema_version\": 8", "\"schema_version\": 5");
	const size_t cut = text.find(",\n  \"measures\"");
	CHECK(cut != std::string::npos);
	text = text.substr(0, cut) + "\n}\n";
	const size_t at = text.find(from);
	CHECK(at != std::string::npos);
	return at == std::string::npos ? text : text.replace(at, from.size(), to);
}

void test_parse_disease(const std::string &scenarios) {
	ScenarioConfig sc;
	CHECK(parse_scenario(scenario_text(), sc).ok() && !sc.has_disease);
	const Status st = parse_scenario(epidemic_text(scenarios), sc);
	CHECK(st.ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const DiseaseScenario &d = sc.disease;
	CHECK(sc.has_disease && !d.patient.by_id && !d.patient.without_latent && d.patient.regular_trips);
	CHECK(d.patient.min_age == 25 && d.patient.max_age == 60);
	CHECK(d.settings.health.size() == 4 && d.settings.health[3].p_death == 0.35 && d.settings.infectiousness[int(Stage::Ia)] == 0.5);
	CHECK(d.contact_rate_per_h[int(PresenceKind::ride)] == 0.2 && d.stay_home.behavior[3] == 0.95 && d.stay_home.resources[0] == 0.6);
	CHECK(d.settings.durations_h[int(CourseDuration::severe)][10] == 480.0);
	const MedicineSettings &m = sc.medicine;
	CHECK(sc.has_medicine && m.seek_care.behavior[0] == 0.4 && m.seek_care.resources[1] == 0.9 && m.isolation.behavior[2] == 0.95);
	CHECK(m.seek_delay_h[10] == 120.0 && m.result_delay_h[0] == 6.0 && m.clinic_visits_per_1000 == 3.0 && m.isolation_days == 7);
	CHECK(m.clinic_open_h == 8 && m.clinic_close_h == 20 && m.visit_min == 30 && m.arrive_early_min == 15 && m.booking_lead_h == 2);
	CHECK(m.has_hospitals && m.hospital.beds_per_1000 == 2.0 && m.hospital.transfer_h == 2.0 && m.hospital.death_factor == 0.4);
	CHECK(m.has_reports && m.report_delay_h == 24.0);
	// Без отчётов и больниц — сценарии версий 4 и 3, читаются по-прежнему.
	std::string beds_only = epidemic_text(scenarios, "\"schema_version\": 5", "\"schema_version\": 4");
	const std::string delay = ",\n    \"report_delay_h\": 24";
	const size_t delay_at = beds_only.find(delay);
	CHECK(delay_at != std::string::npos);
	CHECK(parse_scenario(beds_only.erase(delay_at, delay.size()), sc).ok() && sc.medicine.has_hospitals && !sc.medicine.has_reports);
	std::string old = epidemic_text(scenarios, "\"schema_version\": 5", "\"schema_version\": 3");
	const size_t cut = old.find(",\n    \"beds_per_1000\""), cut_end = old.find("24", old.find("report_delay_h")) + 2;
	CHECK(cut != std::string::npos && parse_scenario(old.erase(cut, cut_end - cut), sc).ok() && sc.has_medicine && !sc.medicine.has_hospitals);
	// Каждая порча — отказ с путём поля.
	struct Case {
		const char *from, *to, *field;
	};
	const Case cases[] = {
		{ "\"schema_version\": 5", "\"schema_version\": 1", "disease" },
		{ "\"schema_version\": 5", "\"schema_version\": 2", "medicine" },
		{ "\"schema_version\": 5", "\"schema_version\": 3", "beds_per_1000" },
		{ "\"schema_version\": 5", "\"schema_version\": 4", "report_delay_h" },
		{ "\"report_delay_h\": 24", "\"report_delay_h\": -1", "medicine.report_delay_h" },
		{ "\"beds_per_1000\": 2", "\"beds_per_1000\": -2", "medicine.beds_per_1000" },
		{ "\"beds_per_1000\": 2,", "", "medicine.beds_per_1000" },
		{ "\"transfer_h\": 2", "\"transfer_h\": 200", "medicine.transfer_h" },
		{ "\"hospital_death_factor\": 0.4", "\"hospital_death_factor\": 1.4", "medicine.hospital_death_factor" },
		{ "\"clinic_visits_per_1000\": 3", "\"clinic_visits_per_1000\": -1", "medicine.clinic_visits_per_1000" },
		{ "\"clinic_hours\": [8, 20]", "\"clinic_hours\": [20, 8]", "часы приёма" },
		{ "\"clinic_hours\": [8, 20]", "\"clinic_hours\": [8]", "medicine.clinic_hours" },
		{ "\"visit_min\": 30", "\"visit_min\": 0", "medicine.visit_min" },
		{ "\"arrive_early_min\": 15,", "", "medicine.arrive_early_min" },
		{ "\"seek_delay_h\": [0, 4", "\"seek_delay_h\": [5, 4", "medicine.seek_delay_h" },
		{ "\"test_sensitivity\": 0.8", "\"test_sensitivity\": 80", "medicine.test_sensitivity" },
		{ "\"careless\": 0.5", "\"careless\": 0.2", "isolation" },
		{ "\"isolation_days\": 7", "\"isolation_days\": 7, \"beds\": 1", "beds" },
		{ "\"value_kind\": \"game_setting\"", "\"value_kind\": \"observed\"", "value_kind" },
		{ "\"value_kind\": \"game_setting\",", "", "value_kind" },
		{ "\"ride\": 0.2", "\"ride\": 11", "contact_rate_per_h.ride" },
		{ "\"ride\": 0.2", "\"ride\": 0.2, \"walk\": 1", "walk" },
		{ "\"ride\": 0.2", "\"ride\": \"0.2\"", "contact_rate_per_h.ride" },
		{ "\"Ia\": 0.5", "\"Ia\": -0.5", "infectiousness.Ia" },
		{ "\"latent\": [24", "\"latent\": [0.5", "латентный" },
		{ "\"latent\": [24", "\"latent\": [2400", "durations_h.latent" },
		{ "\"latent\": [24,", "\"latent\": [", "durations_h.latent" },
		{ "\"p_symptomatic\": 0.6", "\"p_symptomatic\": 1.6", "health.typical.p_symptomatic" },
		{ "\"robust\"", "\"strong\"", "strong" },
		{ "\"strict\": 0.95", "\"strict\": 2", "stay_home.behavior.strict" },
		{ "\"stage\": \"E\"", "\"stage\": \"Is\"", "patient_zero.stage" },
		{ "[25, 60]", "[60, 25]", "patient_zero.draw.age" },
		{ "[25, 60]", "[25, 200]", "patient_zero.draw.age" },
		{ "\"regular_trips\": true", "\"regular_trips\": 1", "regular_trips" },
		{ "\"draw\": {", "\"id\": 1, \"draw\": {", "draw" },
		{ "\"draw\": {\"age\": [25, 60], \"regular_trips\": true}", "\"id\": -1", "patient_zero.id" },
	};
	for (const Case &c : cases) {
		const Status bad = parse_scenario(epidemic_text(scenarios, c.from, c.to), sc);
		CHECK(bad.code == StatusCode::format_error && bad.message.find(c.field) != std::string::npos);
		if (bad.message.find(c.field) == std::string::npos) {
			std::fprintf(stderr, "  %s → %s\n", c.to, bad.message.c_str());
		}
	}
}

// Карточка каждого заражённого (#119): переходы, источник и место сходятся с ядром, цепочка ведёт к
// нулевому пациенту. Без with_disease снимок не выдаёт ни больных, ни нулевого пациента.
void check_origins(Session &a, uint32_t zero) {
	SnapshotRequest r;
	r.with_disease = true;
	Snapshot snap;
	uint64_t infected = 0, by_zero = 0, kinds[kPresenceKinds] = {};
	size_t longest = 0;
	bool ok = true;
	for (uint32_t first = 0; first < a.persons(); first += uint32_t(kMaxJournalIds)) {
		r.selected.clear();
		for (uint32_t id = first; id < std::min<uint64_t>(a.persons(), first + kMaxJournalIds); ++id) {
			r.selected.push_back(id);
		}
		a.fill_snapshot(r, snap);
		for (const SelectedPerson &p : snap.selected) {
			const Stage now = a.disease().stage(p.id);
			ok = ok && p.stage == uint8_t(now) && p.infected == (now != Stage::S);
			if (!p.infected) {
				ok = ok && p.stages.empty() && p.infection_chain.empty() && p.infection_ref.empty();
				continue;
			}
			++infected;
			ok = ok && !p.stages.empty() && p.stages.front().time == p.infection.time && p.stages.back().to == now;
			if (p.id == zero) {
				ok = ok && p.infection.source == kNoSource && p.infection_chain.empty() && p.infection_ref.empty();
				continue;
			}
			const PresencePlace &place = p.infection.place;
			++kinds[int(place.kind)];
			by_zero += p.infection.source == zero;
			longest = std::max(longest, p.infection_chain.size());
			ok = ok && p.infection_chain.front() == p.infection.source && p.infection_chain.back() == zero;
			ok = ok && !p.infection_ref.empty();
			if (place.kind == PresenceKind::household) {
				ok = ok && place.a == p.household && p.infection_ref == p.home_ref;
			} else if (place.kind == PresenceKind::collective) {
				ok = ok && place.a == p.group && p.infection_ref == p.place_ref;
			} else if (place.kind == PresenceKind::ride) {
				ok = ok && p.infection_ref[0] == 'r' && place.a <= p.infection.time / uint32_t(kDay);
			}
		}
	}
	CHECK(ok && longest > 1);
	r.selected = { zero };
	a.fill_snapshot(r, snap);
	CHECK(infected == a.persons() - snap.stages[int(Stage::S)] && by_zero + 1 == snap.patient_infected.size());
	for (int k = 0; k < kPresenceKinds; ++k) {
		CHECK(kinds[k] == snap.infections[k]);
	}
	CHECK(snap.patient_x == snap.selected[0].x && snap.patient_y == snap.selected[0].y);
	const uint32_t journals = snap.journals;

	r.tiles.clear();
	for (int32_t y = 0; y < int32_t(snap.tile_ny); ++y) {
		for (int32_t x = 0; x < int32_t(snap.tile_nx); ++x) {
			r.tiles.push_back(snap.tile_x0 + x);
			r.tiles.push_back(snap.tile_y0 + y);
		}
	}
	r.max_points = kSnapshotPointLimit;
	a.fill_snapshot(r, snap);
	bool same = snap.point_stage.size() == snap.point_id.size() && !snap.point_id.empty();
	for (size_t i = 0; same && i < snap.point_id.size(); ++i) {
		same = snap.point_stage[i] == uint8_t(a.disease().stage(snap.point_id[i]));
	}
	CHECK(same);

	r.with_disease = false;
	a.fill_snapshot(r, snap);
	const SelectedPerson &p = snap.selected[0];
	CHECK(snap.has_disease && !snap.disease_shown && snap.point_stage.empty() && !snap.point_id.empty());
	CHECK(snap.patient_zero == kNoSource && snap.patient_stages.empty() && snap.patient_infected.empty());
	CHECK(snap.patient_x == 0.0f && snap.patient_y == 0.0f && snap.stages[int(Stage::S)] == 0 && snap.infections[0] == 0);
	CHECK(p.id == zero && p.stage == 0 && !p.infected && p.stages.empty() && p.infection.source == kNoSource);
	CHECK(!p.journaled && !p.journal_pinned && p.journal.empty() && snap.journals + 1 == journals);
}

void test_disease(const std::string &fixture, const std::string &tmp, const std::string &scenarios) {
	ScenarioConfig sc;
	CHECK(parse_scenario(epidemic_text(scenarios, "\"moscow-2021\"", "\"synthetic-mini-city\""), sc).ok());
	sc.days = 12;
	sc.journal_ids = { 0 };
	for (double &x : sc.disease.contact_rate_per_h) {
		x *= 4.0;  // мини-город мал: иначе вспышка гаснет
	}
	SessionOptions opt;
	opt.store_dir = tmp + "/store";
	Session a;
	Status st = a.create(fixture, sc, opt);
	CHECK(st.ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const uint32_t zero = a.patient_zero();
	SnapshotRequest r;
	r.selected = { zero, 0 };
	r.with_disease = true;
	Snapshot snap;
	a.fill_snapshot(r, snap);
	// Ровно один существующий житель в начальной стадии, население прежнее.
	CHECK(snap.has_disease && zero < a.persons() && snap.patient_zero == zero);
	CHECK(snap.stages[int(Stage::E)] == 1 && snap.stages[int(Stage::S)] == a.persons() - 1 && snap.persons == a.persons());
	CHECK(snap.selected.size() == 2 && snap.selected[0].stage == uint8_t(Stage::E) && snap.selected[0].journal_pinned);
	CHECK(snap.selected[0].age >= 25 && snap.selected[0].age <= 60 && snap.selected[0].regular);
	CHECK(snap.patient_stages.size() == 1 && snap.patient_stages[0].to == Stage::E && snap.patient_infected.size() == 1);

	std::vector<uint64_t> hashes;
	bool conserved = true;
	Stage before = Stage::E;
	bool followed = true;
	for (int64_t t = 3600; t <= 12 * kDay; t += 3600) {
		CHECK(a.advance_to(t).ok());
		conserved = conserved && a.conserved() && a.violation_count() == 0 && a.disease().conserved();
		const std::vector<StageRecord> course = a.disease().course(zero, 0, false);
		const Stage now = a.disease().stage(zero);
		followed = followed && course.back().to == now && (now == before || course[course.size() - 2].to == before);
		before = now;
		if (t % kDay == 0) {
			hashes.push_back(a.state_hash());
		}
	}
	CHECK(conserved && followed);
	a.fill_snapshot(r, snap);
	uint64_t total = 0, infections = 0;
	for (uint64_t x : snap.stages) {
		total += x;
	}
	for (uint64_t x : snap.infections) {
		infections += x;
	}
	CHECK(total == a.persons() && infections == a.persons() - snap.stages[int(Stage::S)] - 1);
	CHECK(infections > 0 && snap.patient_infected.size() > 1);
	CHECK(snap.patient_infected[0].id == zero && snap.patient_infected[0].source == kNoSource);
	for (size_t i = 1; i < snap.patient_infected.size(); ++i) {
		CHECK(snap.patient_infected[i].source == zero && a.disease().stage(snap.patient_infected[i].id) != Stage::S);
	}
	CHECK(!snap.selected[0].journal.empty() && snap.selected[0].journal_since == 0);
	check_origins(a, zero);
	std::printf("болезнь: нулевой пациент %u, заражений %llu, из них им %zu\n", zero, (unsigned long long)infections,
			snap.patient_infected.size() - 1);

	// Серия вспышек (#120): своя болезнь на том же городе. Тот же seed, что у сценария, ничего не меняет,
	// другой меняет болезнь, а места и планы по-прежнему берутся из хранилища; первый пациент из
	// нескольких — тот же, что единственный.
	SessionOptions series = opt;
	series.own_disease_seed = true;
	series.disease_seed = sc.seed;
	SessionReport stored;
	Session e;
	CHECK(e.create(fixture, sc, series, &stored).ok() && stored.places_from_store && stored.plans_from_store);
	CHECK(e.patient_zero() == zero && e.advance_to(kDay).ok() && e.state_hash() == hashes[0]);
	series.disease_seed = sc.seed + 1;
	series.patients = 5;
	CHECK(e.create(fixture, sc, series, &stored).ok() && stored.places_from_store && stored.plans_from_store);
	CHECK(e.transmission().stats().seeds == 5 && e.disease().counts()[int(Stage::E)] == 5);
	CHECK(e.advance_to(kDay).ok() && e.state_hash() != hashes[0] && e.conserved() && e.violation_count() == 0);
	series.disease_seed = sc.seed;
	CHECK(e.create(fixture, sc, series, &stored).ok() && e.patient_zero() == zero);
	// Без латентного периода все пациенты начинают с Ip, и восстановленное течение это учитывает.
	ScenarioConfig ready = sc;
	ready.disease.patient.without_latent = true;
	CHECK(e.create(fixture, ready, series).ok() && e.disease().counts()[int(Stage::Ip)] == 5);
	SnapshotRequest patients;
	patients.with_disease = true;
	for (uint32_t id = 0; id < e.persons(); ++id) {
		if (e.disease().stage(id) == Stage::Ip) {
			patients.selected.push_back(id);
		}
	}
	e.fill_snapshot(patients, snap);
	CHECK(snap.selected.size() == 5);
	for (const SelectedPerson &p : snap.selected) {
		CHECK(!p.stages.empty() && p.stages.back().to == Stage::Ip);
	}
	series.patients = 0;
	CHECK(!e.create(fixture, sc, series).ok());
	// Единственный подходящий житель: один пациент возможен, двое — нет. Возраст, который встречается один
	// раз, есть не в каждом мини-городе.
	ScenarioConfig rare = sc;
	rare.disease.patient.regular_trips = false;
	int age = 256;
	std::array<uint32_t, 256> ages{};
	for (rare.seed = sc.seed; age == 256 && rare.seed < sc.seed + 20;) {
		++rare.seed;
		CHECK(e.create(fixture, rare, opt).ok());
		SnapshotRequest ask;
		for (uint32_t id = 0; id < e.persons(); ++id) {
			ask.selected.push_back(id);
			if (ask.selected.size() == kMaxJournalIds || id + 1 == e.persons()) {
				e.fill_snapshot(ask, snap);
				for (const SelectedPerson &p : snap.selected) {
					++ages[p.age];
				}
				ask.selected.clear();
			}
		}
		age = int(std::find(ages.begin(), ages.end(), 1u) - ages.begin());
		ages.fill(0);
	}
	CHECK(age < 256);
	rare.disease.patient.min_age = rare.disease.patient.max_age = uint8_t(age);
	series.patients = 1;
	CHECK(e.create(fixture, rare, series).ok() && e.patient_zero() < e.persons());
	series.patients = 2;
	CHECK(!e.create(fixture, rare, series).ok());

	// Без показа болезни журнал нулевого пациента — как у обычного выбранного: с границы команды.
	Session c;
	CHECK(c.create(fixture, sc, opt).ok() && c.advance_to(kDay).ok());
	int64_t applied = 0;
	CHECK(c.submit({ kDay, kCommandJournalOn, zero, 0 }, applied).ok() && applied == kDay);
	r.with_disease = false;
	c.fill_snapshot(r, snap);
	CHECK(!snap.selected[0].journaled);
	CHECK(c.advance_to(3 * kDay).ok());
	c.fill_snapshot(r, snap);
	CHECK(snap.selected[0].journaled && !snap.selected[0].journal_pinned && snap.selected[0].journal_since == kDay);
	CHECK(!snap.selected[0].journal.empty() && snap.selected[0].journal.front().time >= kDay && snap.journals == 2);
	CHECK(snap.selected[1].journal_pinned && snap.selected[1].journal_since == 0);
	r.with_disease = true;
	c.fill_snapshot(r, snap);
	CHECK(snap.selected[0].journal_pinned && snap.selected[0].journal_since == 0 && snap.journals == 2);

	// Другие потоки и порции — то же состояние и тот же пациент.
	SessionOptions plain = opt;
	plain.threads = 1;
	Session b;
	CHECK(b.create(fixture, sc, plain).ok() && b.patient_zero() == zero);
	for (size_t d = 0; d < hashes.size(); ++d) {
		CHECK(b.advance_to(int64_t(d + 1) * kDay).ok() && b.state_hash() == hashes[d]);
	}

	// По ID: сразу заразный. Нет такого жителя или подходящих — отказ.
	ScenarioConfig by_id = sc;
	by_id.disease.patient = PatientZero();
	by_id.disease.patient.id = 7;
	by_id.disease.patient.without_latent = true;
	CHECK(b.create(fixture, by_id, opt).ok() && b.patient_zero() == 7 && b.disease().stage(7) == Stage::Ip);
	b.fill_snapshot(r, snap);
	CHECK(snap.stages[int(Stage::Ip)] == 1 && snap.patient_stages.size() == 2 && snap.patient_stages[1].to == Stage::Ip);
	by_id.disease.patient.id = uint32_t(b.persons());
	CHECK(b.create(fixture, by_id, opt).code == StatusCode::format_error && !b.ready());
	ScenarioConfig nobody = sc;
	nobody.disease.patient.min_age = nobody.disease.patient.max_age = uint8_t(kMaxAge);
	CHECK(b.create(fixture, nobody, opt).code == StatusCode::format_error);

	// Нулевой риск: болен только нулевой пациент; без болезни снимок её не показывает.
	ScenarioConfig safe = sc;
	safe.disease.contact_rate_per_h.fill(0.0);
	CHECK(b.create(fixture, safe, opt).ok() && b.advance_to(12 * kDay).ok());
	CHECK(b.disease().counts()[int(Stage::S)] == b.persons() - 1);
	ScenarioConfig healthy = sc;
	healthy.has_disease = false;
	CHECK(b.create(fixture, healthy, opt).ok() && b.advance_to(kDay).ok() && b.conserved() && b.patient_zero() == kNoSource);
	b.fill_snapshot(r, snap);
	CHECK(!snap.has_disease && !snap.disease_shown && snap.stages[0] == 0 && snap.patient_stages.empty());
}

// Один пациент от симптомов до выявления (#116): журнал медицины, поездки, карточка и изоляция сходятся.
void test_medicine(const std::string &fixture, const std::string &tmp, const std::string &scenarios) {
	ScenarioConfig sc;
	CHECK(parse_scenario(epidemic_text(scenarios, "\"moscow-2021\"", "\"synthetic-mini-city\""), sc).ok());
	sc.days = 14;
	sc.disease.contact_rate_per_h.fill(0.0);
	sc.disease.patient.without_latent = true;
	for (DiseaseSettings::Health &h : sc.disease.settings.health) {
		h.p_symptomatic = 1.0;
		h.p_severe = 0.0;
	}
	sc.medicine.seek_care.behavior.fill(1.0);
	sc.medicine.seek_care.resources.fill(1.0);
	sc.medicine.isolation.behavior.fill(1.0);
	sc.medicine.isolation.resources.fill(1.0);
	sc.medicine.seek_delay_h.fill(5.0);
	sc.medicine.result_delay_h.fill(20.0);
	sc.medicine.test_sensitivity = 1.0;
	SessionOptions opt;
	opt.store_dir = tmp + "/store";
	Session a;
	const Status st = a.create(fixture, sc, opt);
	CHECK(st.ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const uint32_t zero = a.patient_zero();
	CHECK(a.advance_to(14 * kDay).ok() && a.conserved() && a.violation_count() == 0);
	SnapshotRequest r;
	r.selected = { zero };
	r.with_disease = true;
	Snapshot snap;
	a.fill_snapshot(r, snap);
	const SelectedPerson &p = snap.selected[0];
	CHECK(snap.has_medicine && snap.detected == 1 && snap.care[int(CareState::done)] == 1 && p.has_care && p.care.positive);
	CHECK(!p.clinic_ref.empty() && p.stage == uint8_t(Stage::R));  // выявление и изоляция стадий не меняют
	uint32_t ill = 0;
	for (const StageRecord &s : snap.patient_stages) {
		ill = s.to == Stage::Is ? s.time : ill;
	}
	const std::vector<CareEvent> &log = snap.patient_care;
	CHECK(log.size() >= 3 && log.front().kind == CareEventKind::book && log.front().time == ill + 5 * 3600);
	const CareEvent &visit = log[log.size() - 2], &result = log.back();
	CHECK(visit.kind == CareEventKind::visit && visit.time == p.care.slot);
	CHECK(result.kind == CareEventKind::positive && result.time == visit.time + 20 * 3600 && p.care.result == result.time);
	CHECK(p.care.isolated_until == result.time + 7 * kDay);
	bool there = false, back = false, quiet = true;
	for (size_t i = 0; i < p.journal.size(); ++i) {
		const LogRecord &e = p.journal[i];
		if (e.event != LogEvent::depart) {
			there = there || (e.event == LogEvent::arrive && e.a == uint32_t(Whereabouts::visit) && e.time < visit.time &&
							e.time + kDay > visit.time);
			continue;
		}
		back = back || (e.b == uint32_t(TripKind::clinic_back) && e.time == visit.time + 30 * 60);
		quiet = quiet && !(e.time >= result.time && e.time < p.care.isolated_until);
		quiet = quiet && (e.b == uint32_t(TripKind::clinic) || e.b == uint32_t(TripKind::clinic_back) || e.time / kDay != visit.time / kDay);
	}
	CHECK(there && back && quiet);
	r.with_disease = false;
	a.fill_snapshot(r, snap);
	CHECK(!snap.has_medicine && snap.detected == 0 && snap.patient_care.empty() && !snap.selected[0].has_care);
	std::printf("медицина: житель %u заболел на %.1f ч, приём на %.1f ч, выявлен на %.1f ч\n", zero, ill / 3600.0, visit.time / 3600.0,
			result.time / 3600.0);
}

// Один тяжёлый пациент и больница (#117): журналы, место на карте, карточка и исход сходятся.
void test_hospital(const std::string &fixture, const std::string &tmp, const std::string &scenarios) {
	ScenarioConfig sc;
	CHECK(parse_scenario(epidemic_text(scenarios, "\"moscow-2021\"", "\"synthetic-mini-city\""), sc).ok());
	sc.days = 20;
	sc.disease.contact_rate_per_h.fill(0.0);
	sc.disease.patient.without_latent = true;
	for (DiseaseSettings::Health &h : sc.disease.settings.health) {
		h.p_symptomatic = h.p_severe = h.p_death = 1.0;
	}
	sc.disease.settings.durations_h[int(CourseDuration::severe)].fill(72.0);
	sc.medicine.seek_care.behavior.fill(0.0);
	sc.medicine.test_sensitivity = 1.0;
	sc.medicine.result_delay_h.fill(20.0);
	sc.medicine.report_delay_h = 30.0;
	sc.medicine.hospital = { 1.0, 0.5, 0.0 };  // одна койка; в больнице не умирают
	sc.disease.stay_home.behavior.fill(0.0);
	SessionOptions opt;
	opt.store_dir = tmp + "/store";
	Session a;
	const Status st = a.create(fixture, sc, opt);
	CHECK(st.ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const uint32_t zero = a.patient_zero();
	SnapshotRequest r;
	r.selected = { zero };
	r.with_disease = true;
	Snapshot snap;
	bool seen = false, right = true;
	uint32_t reported = kNoEvent;  // когда мэр впервые увидел случай
	for (uint32_t t = 3600; t <= 20 * kDay; t += 3600) {
		CHECK(a.advance_to(t).ok());
		// Мэру — отчёт и койки, но не истинный ряд; чтение снимка состояние не меняет.
		SnapshotRequest plain;
		plain.with_hash = true;
		a.fill_snapshot(plain, snap);
		const uint64_t hash = snap.state_hash;
		right = right && snap.has_reports && snap.has_hospitals && snap.beds == 1 && snap.disease_days.empty() && snap.detected == 0;
		reported = snap.report_cases > 0 && reported == kNoEvent ? t : reported;
		a.fill_snapshot(plain, snap);
		right = right && snap.state_hash == hash;
		a.fill_snapshot(r, snap);
		const SelectedPerson &p = snap.selected[0];
		if (p.location.where != Whereabouts::hospital) {
			continue;
		}
		seen = true;
		right = right && snap.counts[int(Whereabouts::hospital)] == 1 && snap.stages[int(Stage::H)] + snap.stages[int(Stage::R)] == 1 && snap.beds == 1;
		right = right && !p.trip.current && p.trip.mode == TripMode::none && p.location_ref == p.hospital_ref && !p.hospital_ref.empty();
		right = right && (p.bed.state != BedState::admitted || snap.beds_busy == 1);
	}
	CHECK(seen && right && a.conserved() && a.violation_count() == 0);
	const SelectedPerson &p = snap.selected[0];
	CHECK(snap.has_hospitals && snap.detected == 1 && !p.has_care && p.has_bed && p.bed.positive && p.stage == uint8_t(Stage::R));
	CHECK(snap.beds_busy == 0 && snap.beds_waiting == 0 && p.bed.closed == p.bed.need + 72 * 3600);
	const uint32_t report = p.bed.result + 30 * 3600;  // виден на первой границе часа не раньше отчёта
	CHECK(p.bed.result == p.bed.admitted + 20 * 3600 && reported == (report + 3599) / 3600 * 3600);
	CHECK(snap.report_cases == 1 && snap.report_deaths == 0 && snap.report_days.size() == 21 && snap.report_days[report / kDay].cases == 1);
	CHECK(snap.disease_days.size() == 21 && snap.disease_days[0].entered[int(Stage::E)] == 1);
	CHECK(snap.disease_days[p.bed.closed / kDay].entered[int(Stage::R)] == 1);
	std::vector<HospitalEventKind> kinds;
	for (const HospitalEvent &e : snap.patient_beds) {
		kinds.push_back(e.kind);
	}
	const std::vector<HospitalEventKind> want = { HospitalEventKind::need, HospitalEventKind::bed, HospitalEventKind::admit,
		HospitalEventKind::positive, HospitalEventKind::discharge };
	CHECK(kinds == want);
	uint32_t in = kNoEvent, out = kNoEvent;
	bool after = false;
	for (const LogRecord &e : p.journal) {
		in = e.event == LogEvent::hospital ? e.time : in;
		out = e.event == LogEvent::discharged ? e.time : out;
		after = after || (out != kNoEvent && e.event == LogEvent::depart);
		CHECK(in == kNoEvent || out != kNoEvent || e.event == LogEvent::hospital);
	}
	CHECK(in == p.bed.admitted && out == (p.bed.closed / 60 + 1) * 60 && after);
	bool stages = false;
	for (const StageRecord &s : p.stages) {
		stages = stages || (s.from == Stage::V && s.to == Stage::H && s.time == in);
	}
	CHECK(stages && p.stages.back().from == Stage::H && p.stages.back().to == Stage::R);
	std::printf("больница: житель %u тяжело заболел на %.1f ч, поступил на %.1f ч, выписан на %.1f ч\n", zero, p.bed.need / 3600.0,
			in / 3600.0, out / 3600.0);
}

// Сквозная проверка этапа 4 (#122): вспышка с врачами, больницами и отчётами от одного пациента. Интервалы
// 5, 10 и 15 минут и снимки с болезнью ничего не меняют; каждый выявленный прослеживается от отчёта до
// нулевого пациента, а отчёт равен положительным результатам, пришедшим не позже чем за задержку.
void test_outbreak(const std::string &fixture, const std::string &tmp, const std::string &scenarios) {
	constexpr int kDays = 28;
	SessionOptions opt;
	opt.store_dir = tmp + "/store";
	Session s[3];
	ScenarioConfig sc;
	CHECK(parse_scenario(epidemic_text(scenarios, "\"moscow-2021\"", "\"synthetic-mini-city\""), sc).ok());
	sc.days = kDays;
	for (double &x : sc.disease.contact_rate_per_h) {
		x *= 4.0;  // мини-город мал: иначе вспышка гаснет
	}
	const uint32_t intervals[3] = { 300, 600, 900 };
	for (int i = 0; i < 3; ++i) {
		sc.clock.interval_s = intervals[i];
		const Status st = s[i].create(fixture, sc, opt);
		CHECK(st.ok());
		if (!st.ok()) {
			std::fprintf(stderr, "%s\n", st.message.c_str());
			return;
		}
	}
	const uint32_t n = uint32_t(s[0].persons());
	SnapshotRequest shown;  // точки всего города и болезнь — только у первой сессии
	shown.with_disease = true;
	shown.max_points = kSnapshotPointLimit;
	Snapshot snap;
	s[0].fill_snapshot(shown, snap);
	for (uint32_t y = 0; y < snap.tile_ny; ++y) {
		for (uint32_t x = 0; x < snap.tile_nx; ++x) {
			shown.tiles.push_back(snap.tile_x0 + int32_t(x));
			shown.tiles.push_back(snap.tile_y0 + int32_t(y));
		}
	}
	bool same = true, conserved = true;
	for (int64_t t = 6 * 3600; t <= kDays * kDay; t += 6 * 3600) {
		uint64_t hash[3];
		for (int i = 0; i < 3; ++i) {
			CHECK(s[i].advance_to(t).ok());
			conserved = conserved && s[i].conserved() && s[i].violation_count() == 0;
			hash[i] = s[i].state_hash();
		}
		same = same && hash[1] == hash[0] && hash[2] == hash[0];
		s[0].fill_snapshot(shown, snap);
		uint64_t total = 0;
		for (uint64_t x : snap.stages) {
			total += x;
		}
		conserved = conserved && total == n && s[0].state_hash() == hash[0];
	}
	CHECK(same);
	CHECK(conserved);

	const uint32_t now = uint32_t(s[0].now());
	const uint32_t delay = uint32_t(sc.medicine.report_delay_h * 3600.0);
	uint64_t infected = 0, detected = 0, reported = 0, dead_detected = 0;
	bool traced = true, allowed = true, after_symptoms = true;
	for (uint32_t id = 0; id < n; ++id) {
		InfectionRecord r;
		const bool ill = s[0].transmission().origin(id, r);
		traced = traced && ill == (s[0].disease().stage(id) != Stage::S);
		const CareRecord *care = s[0].medicine().record(id);
		const BedRecord *bed = s[0].medicine().hospital().record(id);
		if (!ill) {
			traced = traced && care == nullptr && bed == nullptr;
			continue;
		}
		++infected;
		// Цепочка источников: времена убывают, конец — нулевой пациент, единственный без источника.
		InfectionRecord link = r;
		uint32_t length = 0;
		while (link.source != kNoSource && length < n) {
			InfectionRecord up;
			traced = traced && s[0].transmission().origin(link.source, up) && up.time < link.time;
			link = up;
			++length;
		}
		traced = traced && link.id == s[0].patient_zero() && length < n;
		const std::vector<StageRecord> course = s[0].disease().course(id, r.time, false);
		uint32_t symptoms = kNoEvent;
		for (size_t k = 0; k < course.size(); ++k) {
			const Stage from = k == 0 ? Stage::S : course[k - 1].to;
			allowed = allowed && stage_transition_allowed(from, course[k].to) && (k == 0 || course[k].time > course[k - 1].time);
			symptoms = course[k].to == Stage::Is ? course[k].time : symptoms;
		}
		uint32_t result = kNoEvent;
		if (care != nullptr && care->positive && care->state == CareState::done) {
			result = care->result;
		} else if (bed != nullptr && bed->positive && bed->result < now) {
			result = bed->result;
		}
		if (result != kNoEvent) {
			++detected;
			after_symptoms = after_symptoms && symptoms != kNoEvent && symptoms < result;
			reported += result + delay <= now;
			dead_detected += s[0].disease().stage(id) == Stage::D;
		}
	}
	CHECK(traced);
	CHECK(allowed);
	CHECK(after_symptoms);
	CHECK(infected > 100 && detected > 10 && detected == snap.detected);
	CHECK(snap.has_reports && snap.report_cases == reported && reported <= detected && snap.report_deaths <= dead_detected);
	std::printf("вспышка за %d суток: заражены %llu, выявлены %llu, в отчёте %llu, умерли среди выявленных %llu\n", kDays,
			(unsigned long long)infected, (unsigned long long)detected, (unsigned long long)reported,
			(unsigned long long)dead_detected);
}

void test_parse_measures(const std::string &scenarios) {
	ScenarioConfig sc;
	const Status st = parse_scenario(measures_text(scenarios), sc);
	CHECK(st.ok() && sc.has_measures && sc.has_medicine);
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const MeasureSettings &m = sc.measures;
	CHECK(m.compliance[2] == 0.95 && m.mask_capability[0] == 0.8 && m.remote_eligible[3] == 0.8 && m.grace_days == 21);
	CHECK(m.fatigue_per_day == 0.005 && m.fatigue_floor == 0.7 && m.mask_source == 0.25 && m.mask_receiver == 0.4);
	CHECK(m.prepare_h[0] == 24 && m.prepare_h[1] == 48 && m.budget_start == 50.0 && m.budget_income == 1.0 && m.loss_factor == 5.0);
	CHECK(sc.has_cordon && sc.cordon.pass == 0.15 && sc.cordon.service_s == 9 && sc.cordon.post.daily == 0.1 && sc.cordon.max_posts == 8);
	CHECK(m.price[0].intro == 2.0 && m.price[1].daily == 0.5 && m.estimate_sample == 1000);
	struct Case {
		const char *from, *to, *field;
	};
	const Case cases[] = {
		{ "\"schema_version\": 8", "\"schema_version\": 5", "measures" },
		{ "\"schema_version\": 8", "\"schema_version\": 6", "measures.cordon" },
		{ "\"max\": 25", "\"max\": 0.1", "Кордон" },
		{ "\"service_s\": 9", "\"service_s\": 0", "measures.cordon.service_s" },
		{ "\"new_post\": 0.5", "\"new_posts\": 0.5", "new_posts" },
		{ "\"value_kind\": \"game_setting\"", "\"value_kind\": \"observed\"", "measures.value_kind" },
		{ "\"average\": 0.8, \"careful\": 0.95, \"strict\": 1.0}", "\"average\": 0.8, \"careful\": 1.85, \"strict\": 1.0}", "measures.compliance.careful" },
		{ "\"floor\": 0.7", "\"floor\": -1", "measures.fatigue.floor" },
		{ "\"source_factor\": 0.25,", "", "measures.masks.source_factor" },
		{ "\"prepare_h\": 48", "\"prepare_h\": 0.5", "measures.remote.prepare_h" },
		{ "\"income\": 1.0", "\"income\": -0.2", "measures.budget.income" },
		{ "\"daily\": 0.5", "\"daily\": 0.5, \"hourly\": 1", "hourly" },
		{ "\"estimate_sample\": 1000", "\"estimate_sample\": 0", "measures.estimate_sample" },
	};
	for (const Case &c : cases) {
		const Status bad = parse_scenario(measures_text(scenarios, c.from, c.to), sc);
		CHECK(bad.code == StatusCode::format_error && bad.message.find(c.field) != std::string::npos);
	}
}

// Указы в сессии (#141): без указов партия прежняя до хеша; журнал и состав не зависят от потоков, порций и снимков.
// Запас и доходы минус уплаченное по каждому указу — остаток; уплаченное сходится с бюджетом и остатками журнала.
void check_money(const Session &s, const ScenarioConfig &sc) {
	const MeasuresSim &m = s.measures();
	const int64_t start = int64_t(std::floor(sc.measures.budget_start * 1000.0 + 0.5));
	int64_t left = start, income = 0, daily = 0, paid = 0;
	size_t day = 0;
	int64_t intro = 0;
	const auto close_days = [&](uint32_t before) {
		for (; day < m.budget().size() && m.budget()[day].time < before; ++day) {
			const BudgetDay &b = m.budget()[day];
			left += b.income - b.spent;
			income += b.income;
			daily += b.spent;
			CHECK(left == b.left);
		}
	};
	uint32_t issued = 0;
	for (const DecreeRecord &r : m.log()) {
		close_days(r.time);
		issued = std::max(issued, r.index + 1);
		if (r.event == DecreeEvent::issued || r.event == DecreeEvent::post_added) {
			intro += left - r.money;
			CHECK(left > r.money);
			left = r.money;
		}
	}
	close_days(UINT32_MAX);
	for (uint32_t i = 0; i < issued; ++i) {
		paid += m.spent(i);
	}
	CHECK(paid == intro + daily && start + income - paid == m.money() && left == m.money());
}

void test_measures(const std::string &fixture, const std::string &tmp, const std::string &scenarios) {
	ScenarioConfig sc;
	CHECK(parse_scenario(measures_text(scenarios, "\"moscow-2021\"", "\"synthetic-mini-city\""), sc).ok());
	sc.days = 6;
	ScenarioConfig plain = sc;
	plain.has_measures = false;
	SessionOptions one, many;
	one.store_dir = many.store_dir = tmp + "/store";
	one.threads = 1;
	many.threads = 4;
	Session quiet, without, a, b;
	const Status st = quiet.create(fixture, sc, one);
	CHECK(st.ok() && without.create(fixture, plain, one).ok() && a.create(fixture, sc, one).ok() && b.create(fixture, sc, many).ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const int64_t end = 6 * kDay;
	int64_t applied = -1;
	const Command masks{ 9 * 3600, kCommandDecree, uint32_t(Measure::masks), kMaskRide };
	const Command remote{ 9 * 3600, kCommandDecree, uint32_t(Measure::remote), 0 };
	const Command repeal{ 4 * kDay + 3600, kCommandRepeal, uint32_t(Measure::masks), 0 };
	CHECK(without.submit(masks, applied).code == StatusCode::invalid_argument);
	CHECK(a.submit({ 0, kCommandDecree, uint32_t(Measure::masks), 0 }, applied).code == StatusCode::invalid_argument);
	CHECK(a.submit({ 1, kCommandDecree, uint32_t(Measure::remote), 0 }, applied).code == StatusCode::invalid_state);
	CHECK(quiet.advance_to(end).ok() && without.advance_to(end).ok() && quiet.state_hash() == without.state_hash());
	for (const Command &c : { masks, remote, repeal }) {
		CHECK(a.submit(c, applied).ok() && applied == c.time && b.submit(c, applied).ok());
	}
	CHECK(a.advance_to(end).ok());
	SnapshotRequest r;
	r.with_disease = true;
	Snapshot snap;
	while (b.now() < end) {
		CHECK(b.advance_to(std::min<int64_t>(end, b.now() + 7 * 300)).ok());
		b.fill_snapshot(r, snap);
		if (b.now() > 33 * 3600 && b.now() <= 4 * kDay) {
			CHECK(b.measures().in_force(Measure::masks) != nullptr);
		}
	}
	const MeasuresSim &ma = a.measures(), &mb = b.measures();
	CHECK(a.state_hash() == b.state_hash() && a.state_hash() != quiet.state_hash());
	CHECK(ma.log().size() == 5 && mb.log().size() == 5 && ma.log()[2].time == 33 * 3600 && ma.log()[3].time == 3 * kDay);
	CHECK(ma.log()[4].event == DecreeEvent::repealed && ma.log()[4].time == 5 * kDay);
	CHECK(ma.in_force(Measure::masks) == nullptr && ma.in_force(Measure::remote) != nullptr && ma.complying(Measure::masks) == 0);
	bool same = true, workers = true;
	for (uint32_t id = 0; id < a.persons(); ++id) {
		same = same && ma.complies(Measure::remote, id) == mb.complies(Measure::remote, id);
		workers = workers && (!ma.complies(Measure::remote, id) || a.person_role(id) == Role::worker);
	}
	CHECK(same && workers && ma.complying(Measure::remote) > 0 && a.conserved() && b.conserved());
	// Деньги сходятся с журналом указов и бюджетом, снимок отдаёт то же; потерянные часы не зависят от потоков.
	Snapshot sa, plain_snap;
	a.fill_snapshot(SnapshotRequest(), sa);
	without.fill_snapshot(SnapshotRequest(), plain_snap);
	CHECK(sa.has_measures && !plain_snap.has_measures && plain_snap.activity.empty() && sa.money == ma.money());
	CHECK(sa.decrees.size() == 1 && sa.decrees[0].measure == Measure::remote && sa.decrees[0].active && sa.decrees[0].asked > 0);
	CHECK(sa.decree_log.size() == 5 && sa.daily_cost == sa.decrees[0].daily && sa.decrees[0].spent == ma.spent(1));
	check_money(a, sc);
	CHECK(sa.activity.size() == 6 && snap.activity.size() == 6);
	uint64_t remote_s = 0;
	for (size_t d = 0; d < sa.activity.size() && d < snap.activity.size(); ++d) {
		const ActivityDay &x = sa.activity[d], &y = snap.activity[d];
		CHECK(x.illness_s == y.illness_s && x.remote_s == y.remote_s && x.cordon_s == 0);
		CHECK((x.remote_s > 0) == (d >= 3));
		remote_s += x.remote_s;
	}
	std::printf("потеряно из-за удалённой работы: %.0f ч\n", double(remote_s) / 3600.0);
	std::printf("указы: жителей %llu, удалённо работают %u, остаток %lld\n", (unsigned long long)a.persons(),
			ma.complying(Measure::remote), (long long)ma.money());
}

// Кордон в сессии (#144): зона и посты вступают по командам, снимок не меняет расчёта, точки постов есть на карте.
void test_cordon(const std::string &fixture, const std::string &tmp, const std::string &scenarios) {
	ScenarioConfig sc;
	CHECK(parse_scenario(measures_text(scenarios, "\"moscow-2021\"", "\"synthetic-mini-city\""), sc).ok());
	sc.days = 6;
	sc.cordon.area_min_km2 = 0.1;
	sc.cordon.service_s = 120;
	sc.cordon.patience_h = 0.25;
	SessionOptions one, many;
	one.store_dir = many.store_dir = tmp + "/store";
	one.threads = 1;
	many.threads = 4;
	Session a, b;
	const Status st = a.create(fixture, sc, one);
	CHECK(st.ok() && b.create(fixture, sc, many).ok());
	if (!st.ok()) {
		std::fprintf(stderr, "%s\n", st.message.c_str());
		return;
	}
	const int64_t end = 6 * kDay;
	const Polygon zone = { { 35950, 36500 }, { 36300, 36500 }, { 36300, 36900 }, { 35950, 36900 } };
	const std::vector<PostSite> streets = a.cordon_streets(zone);
	CHECK(streets.size() == 2);
	if (streets.size() != 2) {
		return;
	}
	const std::pair<uint32_t, uint32_t> first{ streets[0].inner, streets[0].outer }, second{ streets[1].inner, streets[1].outer };
	uint32_t index = 99;
	int64_t applied = -1;
	CHECK(a.propose_cordon(zone, {}, index).code == StatusCode::invalid_argument);
	CHECK(a.propose_cordon(zone, { first, first }, index).code == StatusCode::invalid_argument);
	CHECK(a.propose_cordon({ { 0, 0 }, { 1, 0 }, { 0, 1 } }, { first }, index).code == StatusCode::invalid_argument);
	CHECK(a.submit({ 0, kCommandCordon, 0, 0 }, applied).code == StatusCode::invalid_argument);
	for (Session *s : { &a, &b }) {
		CHECK(s->propose_cordon(zone, { first }, index).ok() && index == 0);
		CHECK(s->submit({ 3600, kCommandCordon, 0, 0 }, applied).ok());
		CHECK(s->submit({ 7200, kCommandCordon, 0, 0 }, applied).ok());  // пересекается сама с собой
		CHECK(s->submit({ 2 * kDay + 3600, kCommandCordonPost, 0, int64_t(uint64_t(second.first) << 32 | second.second) }, applied).ok());
		CHECK(s->submit({ 3 * kDay + 3600, kCommandCordonPostOff, 0, 0 }, applied).ok());
		CHECK(s->submit({ 4 * kDay + 3600, kCommandCordonRepeal, 0, 0 }, applied).ok());
	}
	CHECK(a.advance_to(end).ok());
	SnapshotRequest r;
	r.with_disease = true;
	Snapshot snap;
	Snapshot during;  // пятые сутки, кордон ещё действует
	uint32_t at_post = 0;
	while (b.now() < end) {
		CHECK(b.advance_to(std::min<int64_t>(end, b.now() + 5 * 300)).ok());
		r.selected.clear();
		for (uint32_t id = 0; id < b.persons() && r.selected.size() < 8; ++id) {
			if (b.mobility().where(id) == Whereabouts::post) {
				r.selected.push_back(id);
			}
		}
		b.fill_snapshot(r, snap);
		if (b.now() > 4 * kDay && b.now() < 5 * kDay) {
			during = snap;
		}
		uint64_t total = 0;
		for (uint64_t c : snap.counts) {
			total += c;
		}
		CHECK(total == b.persons());
		for (const SelectedPerson &p : snap.selected) {
			CHECK(p.location_ref.rfind("post:", 0) == 0 && p.trip_ok && p.x > 35900 && p.x < 36350 && p.y > 36450 && p.y < 36950);
			++at_post;
		}
	}
	CHECK(at_post > 0 && a.state_hash() == b.state_hash() && a.conserved() && b.conserved());
	CHECK(a.violation_count() == 0 && b.violation_count() == 0);
	const std::vector<DecreeRecord> &log = a.measures().log();
	const DecreeEvent want[] = { DecreeEvent::issued, DecreeEvent::refused, DecreeEvent::in_force, DecreeEvent::post_added,
		DecreeEvent::post_removed, DecreeEvent::repealed };
	CHECK(log.size() == 6);
	for (size_t i = 0; i < std::min<size_t>(6, log.size()); ++i) {
		CHECK(log[i].event == want[i] && log[i].measure == Measure::cordon);
	}
	CHECK(log.size() == 6 && log[2].time == 2 * kDay && log[5].time == 5 * kDay);
	CHECK(a.cordons().posts().size() == 2 && a.cordons().current() == 0 && a.mobility().stats().post_passed > 0);
	CHECK(a.memory_parts().cordons > 0);
	check_money(a, sc);
	uint64_t lost = 0, in_zone = 0, cancelled = 0;
	CHECK(during.decrees.size() == 1 && during.decrees[0].posts.size() == 2 && during.decrees[0].posts[0].removed);
	if (during.decrees.size() == 1) {
		in_zone = during.decrees[0].total.lost_s;
		cancelled = during.decrees[0].total.cancelled;
	}
	for (const ActivityDay &d : during.activity) {
		lost += d.cordon_s;
	}
	CHECK(cancelled > 0 && in_zone > 0 && in_zone <= lost && snap.decrees.empty() && snap.activity.size() == 6);
	CHECK(snap.activity[5].cordon_s == 0 && snap.activity[1].cordon_s == 0);
	std::printf("кордон: отменено поездок %llu, потеряно %.0f ч\n", (unsigned long long)cancelled, double(lost) / 3600.0);
}

} // namespace

int main(int argc, char **argv) {
	if (argc < 4) {
		std::fprintf(stderr, "usage: session_tests <tests/fixtures/sim_mini> <tmp> <game/scenarios>\n");
		return 2;
	}
	test_parse();
	test_failures(argv[1], argv[2]);
	test_session(argv[1], argv[2]);
	test_interval_portions(argv[1], argv[2]);
	test_parse_disease(argv[3]);
	test_disease(argv[1], argv[2], argv[3]);
	test_medicine(argv[1], argv[2], argv[3]);
	test_hospital(argv[1], argv[2], argv[3]);
	test_outbreak(argv[1], argv[2], argv[3]);
	test_parse_measures(argv[3]);
	test_measures(argv[1], argv[2], argv[3]);
	test_cordon(argv[1], argv[2], argv[3]);
	std::printf("session_tests: %d checks, %d failures\n", g_checks, g_failures);
	return g_failures == 0 ? 0 : 1;
}
