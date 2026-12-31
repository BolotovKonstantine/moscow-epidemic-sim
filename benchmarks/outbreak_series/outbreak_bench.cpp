// Серия вспышек на полном регионе (#120): в одном прогоне N нулевых пациентов, каждый со своей вспышкой.
// Источник каждого заражения известен, поэтому заражённые раскладываются по вспышкам, а пока больных
// намного меньше жителей, вспышки почти не мешают друг другу. Город (жители, места, рейсы) — по seed
// сценария, болезнь — по своему seed.
// Выводит JSON: заражения по суткам и время удвоения, долю затухших, размер вспышек, вклад семьи, работы,
// учёбы, посещений и транспорта, число заражённых одним больным, время до первого выявленного.
// Запуск: mesim_outbreak_bench <пакет> <сценарий.json> <хранилище> <потоки> <суток> <пациентов> <seed болезни>
//         [частоты контактов 1/ч: семья,коллектив,посещение,рейс | -] [указы: сутки:мера[:места],… | -]

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "mesim/session.h"
#include "mesim/version.h"

using namespace mesim;

namespace {

constexpr uint32_t kDay = 86400;
enum Context { kHousehold, kWork, kStudy, kVisit, kRide, kContexts };
const char *const kContextNames[kContexts] = { "household", "work", "study", "visit", "ride" };

double seconds_since(std::chrono::steady_clock::time_point start) {
	return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
}

int fail(const Status &s) {
	std::fprintf(stderr, "ошибка %s: %s\n", status_code_name(s.code), s.message.c_str());
	return 1;
}

Context context_of(const Session &session, const InfectionRecord &r) {
	switch (r.place.kind) {
		case PresenceKind::household: return kHousehold;
		case PresenceKind::visit: return kVisit;
		case PresenceKind::ride: return kRide;
		default: return session.person_role(r.id) == Role::worker ? kWork : kStudy;
	}
}

template <typename T>
void print_quantiles(const char *name, std::vector<T> v) {
	std::sort(v.begin(), v.end());
	auto at = [&](double q) { return v.empty() ? 0.0 : double(v[size_t(q * double(v.size() - 1) + 0.5)]); };
	std::printf("  \"%s\": {\"n\": %zu, \"p10\": %.1f, \"median\": %.1f, \"p90\": %.1f, \"max\": %.1f},\n", name, v.size(), at(0.1),
			at(0.5), at(0.9), at(1.0));
}

// «10:masks:cvr,20:remote,40:-masks»: в начале суток 10 ввести маски (c — коллективы, v — посещения, r — транспорт),
// 20 — удалённую работу, 40 — отменить маски. «10:cordon:2500:8» — кордон-квадрат с половиной стороны 2500 м вокруг
// участка 2 км с наибольшим числом домов жителей и восемью постами по кругу; «10:cordon:2500:8:1» — вокруг следующего по числу жителей участка, не ближе двух сторон к
// центрам предыдущих (нумерация с нуля), чтобы ввести несколько зон; размер у таких зон один; «40:-cordon:0» — снять указ 0.
// Сутки могут быть дробными: «39.5:-cordon:0» — отмена в полдень, зона снимается в полночь, и ядро успевает подготовиться.
struct CordonSizes {
	double half = 0.0;    // у прошлого указа
	bool ranked = false;  // был номер зоны
};

bool parse_cordon(Session &session, const std::string &args, CordonSizes &sizes, Command &c) {
	if (c.kind == kCommandRepeal) {
		c.kind = kCommandCordonRepeal;
		c.target = uint32_t(std::strtoul(args.c_str(), nullptr, 10));
		return !args.empty();
	}
	double half = 0.0;
	unsigned posts = 0, rank = 0;
	if (std::sscanf(args.c_str(), "%lf:%u:%u", &half, &posts, &rank) < 2) {
		return false;
	}
	sizes.ranked |= rank > 0;
	if (sizes.ranked && sizes.half > 0.0 && sizes.half != half) {
		std::fprintf(stderr, "зоны с номерами должны быть одного размера, иначе они могут пересечься\n");
		return false;
	}
	sizes.half = half;
	Snapshot snap;
	session.fill_snapshot(SnapshotRequest(), snap);  // в полночь начала почти все дома
	std::vector<uint32_t> present(snap.tile_present.begin(), snap.tile_present.end());
	double x = 0.0, y = 0.0;
	for (unsigned k = 0;; ++k) {
		const size_t best = size_t(std::max_element(present.begin(), present.end()) - present.begin());
		if (best == present.size() || present[best] == 0) {
			return false;
		}
		const auto center = [&](size_t tile, double &cx, double &cy) {
			cx = (double(snap.tile_x0) + double(tile % snap.tile_nx) + 0.5) * kSnapshotTileM;
			cy = (double(snap.tile_y0) + double(tile / snap.tile_nx) + 0.5) * kSnapshotTileM;
		};
		center(best, x, y);
		if (k == rank) {
			break;
		}
		for (size_t i = 0; i < present.size(); ++i) {
			double cx, cy;
			center(i, cx, cy);
			if (std::max(std::fabs(cx - x), std::fabs(cy - y)) < 4.0 * half) {
				present[i] = 0;
			}
		}
	}
	const Polygon zone = { { x - half, y - half }, { x + half, y - half }, { x + half, y + half }, { x - half, y + half } };
	std::vector<PostSite> sites = session.cordon_streets(zone);
	std::sort(sites.begin(), sites.end(), [&](const PostSite &a, const PostSite &b) {
		return std::atan2(a.pos.y - y, a.pos.x - x) < std::atan2(b.pos.y - y, b.pos.x - x);
	});
	std::vector<std::pair<uint32_t, uint32_t>> streets;
	for (unsigned i = 0; i < posts && posts <= sites.size(); ++i) {
		const PostSite &s = sites[i * sites.size() / posts];
		streets.push_back({ s.inner, s.outer });
	}
	uint32_t index = 0;
	const Status st = session.propose_cordon(zone, streets, index);
	std::fprintf(stderr, "кордон вокруг (%.0f, %.0f): улиц через границу %zu, постов %zu. %s\n", x, y, sites.size(), streets.size(), st.message.c_str());
	c.kind = kCommandCordon;
	c.target = 0;
	c.value = index;
	return st.ok();
}

bool parse_decrees(Session &session, const std::string &text, std::vector<Command> &out) {
	CordonSizes sizes;
	for (size_t at = 0; at < text.size();) {
		const size_t end = std::min(text.find(',', at), text.size());
		const std::string item = text.substr(at, end - at);
		at = end + 1;
		char *rest = nullptr;
		Command c;
		c.time = std::llround(std::strtod(item.c_str(), &rest) * double(kDay) / 300.0) * 300;
		if (rest == item.c_str() || *rest != ':') {
			return false;
		}
		++rest;
		c.kind = *rest == '-' ? kCommandRepeal : kCommandDecree;
		rest += *rest == '-';
		const std::string name = rest;
		const size_t colon = name.find(':');
		const std::string measure = name.substr(0, colon);
		if (measure == "cordon") {
			if (colon == std::string::npos || !parse_cordon(session, name.substr(colon + 1), sizes, c)) {
				return false;
			}
			out.push_back(c);
			continue;
		}
		if (measure != "masks" && measure != "remote") {
			return false;
		}
		c.target = uint32_t(measure == "masks" ? Measure::masks : Measure::remote);
		for (size_t i = colon; colon != std::string::npos && ++i < name.size();) {
			const int64_t place = name[i] == 'c' ? kMaskCollective : name[i] == 'v' ? kMaskVisit : name[i] == 'r' ? kMaskRide : 0;
			if (place == 0) {
				return false;
			}
			c.value |= place;
		}
		if (!MeasuresSim().check_command(c).ok()) {
			return false;
		}
		out.push_back(c);
	}
	return true;
}

struct Outbreak {
	uint32_t infected = 0;  // без нулевого пациента
	uint32_t active = 0;    // ещё болеют или в латентном периоде
	uint32_t detected = kNoEvent;  // секунда первого положительного результата
};

} // namespace

int main(int argc, char **argv) {
	if (argc < 8) {
		std::fprintf(stderr, "использование: mesim_outbreak_bench <пакет> <сценарий.json> <хранилище> <потоки> <суток> "
							 "<пациентов> <seed болезни> [семья,коллектив,посещение,рейс | -] [сутки:мера[:места],…]\n");
		return 2;
	}
	std::setvbuf(stdout, nullptr, _IOLBF, 0);
	ScenarioConfig scenario;
	Status st = read_scenario(argv[2], scenario);
	if (!st.ok()) {
		return fail(st);
	}
	if (!scenario.has_disease) {
		std::fprintf(stderr, "в сценарии нет болезни\n");
		return 2;
	}
	SessionOptions options;
	options.store_dir = argv[3];
	options.threads = unsigned(std::strtoul(argv[4], nullptr, 10));
	const uint32_t days = uint32_t(std::strtoul(argv[5], nullptr, 10));
	scenario.days = days;
	options.patients = uint32_t(std::strtoul(argv[6], nullptr, 10));
	options.own_disease_seed = true;
	options.disease_seed = std::strtoull(argv[7], nullptr, 10);
	auto &rate = scenario.disease.contact_rate_per_h;
	if (argc > 8 && std::string(argv[8]) != "-" && std::sscanf(argv[8], "%lf,%lf,%lf,%lf", &rate[0], &rate[1], &rate[2], &rate[3]) != 4) {
		std::fprintf(stderr, "частоты контактов: четыре числа через запятую\n");
		return 2;
	}
	std::vector<Command> decrees;
	const std::string policy = argc > 9 && std::string(argv[9]) != "-" ? argv[9] : "";
	Session session;
	SessionReport report;
	auto t0 = std::chrono::steady_clock::now();
	st = session.create(argv[1], scenario, options, &report);
	if (!st.ok()) {
		return fail(st);
	}
	std::printf("{\n  \"core\": \"%s\", \"package\": \"%s\", \"scenario\": \"%s\", \"city_seed\": %llu, \"disease_seed\": %llu,\n",
			core_version_string(), session.package_context().c_str(), argv[2], (unsigned long long)scenario.seed,
			(unsigned long long)options.disease_seed);
	std::printf("  \"persons\": %llu, \"patients\": %u, \"days\": %u, \"threads\": %u, \"prepare_s\": %.1f, \"plans_from_store\": %s,\n",
			(unsigned long long)session.persons(), options.patients, days, options.threads, seconds_since(t0),
			report.plans_from_store ? "true" : "false");
	std::printf("  \"contact_rate_per_h\": [%g, %g, %g, %g],\n", rate[0], rate[1], rate[2], rate[3]);
	std::printf("  \"decrees\": \"%s\",\n", policy.c_str());
	if (!parse_decrees(session, policy, decrees)) {
		std::fprintf(stderr, "указы через запятую: сутки:masks:cvr, сутки:remote, сутки:cordon:полсторона:постов[:номер зоны], сутки:-masks, сутки:-cordon:номер\n");
		return 2;
	}
	for (const Command &c : decrees) {
		int64_t applied = 0;
		st = session.submit(c, applied);
		if (!st.ok()) {
			return fail(st);
		}
	}

	t0 = std::chrono::steady_clock::now();
	for (uint32_t d = 1; d <= days; ++d) {
		const auto day_start = std::chrono::steady_clock::now();
		// Первый интервал суток отдельно: в полночь вступают указы.
		st = session.advance_to(int64_t(d - 1) * kDay + session.interval_s());
		const double midnight_s = seconds_since(day_start);
		if (st.ok()) {
			st = session.advance_to(int64_t(d) * kDay);
		}
		if (!st.ok()) {
			return fail(st);
		}
		std::fprintf(stderr, "сутки %u: %.1f с (первые 5 мин — %.2f с), заражены %llu\n", d, seconds_since(day_start), midnight_s,
				(unsigned long long)(session.persons() - session.disease().counts()[int(Stage::S)]));
	}
	const double run_s = seconds_since(t0);
	const MeasuresSim &measures = session.measures();
	std::printf("  \"decree_log\": [");
	for (size_t i = 0; i < measures.log().size(); ++i) {
		const DecreeRecord &r = measures.log()[i];
		std::printf("%s[%.2f, \"%s\", \"%s\", %.1f]", i ? ", " : "", double(r.time) / kDay, decree_event_name(r.event),
				r.measure == Measure::masks ? "masks" : r.measure == Measure::remote ? "remote" : "cordon", double(r.money) / 1000.0);
	}
	std::printf("],\n  \"complying_now\": [%u, %u], \"skipped_trips\": %llu,\n", measures.complying(Measure::masks),
			measures.complying(Measure::remote), (unsigned long long)session.mobility().stats().skipped);

	Snapshot report_now;
	session.fill_snapshot(SnapshotRequest(), report_now);
	const auto lost = [&](const char *name, uint64_t ActivityDay::*part) {
		std::printf("%s\"%s\": [", part == &ActivityDay::illness_s ? "" : ", ", name);
		for (size_t d = 0; d < report_now.activity.size(); ++d) {
			std::printf("%s%llu", d ? ", " : "", (unsigned long long)(report_now.activity[d].*part / 3600));
		}
		std::printf("]");
	};
	std::printf("  \"money\": %.1f, \"lost_work_h\": {", double(measures.money()) / 1000.0);
	lost("illness", &ActivityDay::illness_s);
	lost("remote", &ActivityDay::remote_s);
	lost("cordon", &ActivityDay::cordon_s);
	std::printf("},\n");

	const MobilityStats &moves = session.mobility().stats();
	const Cordons::Stats &zones = session.cordons().stats();
	std::printf("  \"cordon\": {\"network_s\": %.2f, \"networks\": %u, \"plan_s\": %.2f, \"change_s\": %.2f, \"prepared\": %u, \"crossing_plans\": %llu, \"no_pass_plans\": %llu, \"replanned\": %llu, "
				"\"denied\": %llu, \"denied_work\": %llu, \"free_ways\": %llu, \"post_passed\": %llu, \"post_cancelled\": %llu, \"post_wait_min\": %.1f, "
				"\"max_post_queue\": %llu, \"memory_mb\": %.1f, \"total_memory_mb\": %.1f},\n",
			zones.network_s, zones.networks, zones.plan_s, zones.change_s, zones.prepared, (unsigned long long)zones.crossing, (unsigned long long)zones.denied,
			(unsigned long long)zones.replanned, (unsigned long long)moves.denied, (unsigned long long)moves.denied_work,
			(unsigned long long)moves.free_ways, (unsigned long long)moves.post_passed, (unsigned long long)moves.post_cancelled,
			double(moves.post_wait_s) / 60.0 / double(std::max<uint64_t>(moves.post_passed, 1)), (unsigned long long)moves.max_post_queue,
			double(session.memory_parts().cordons) / 1e6, double(session.memory_bytes()) / 1e6);

	// Заражённые по времени: источник всегда записан раньше того, кого он заразил, или в ту же секунду.
	const TransmissionSim &transmission = session.transmission();
	const DiseaseSim &disease = session.disease();
	const uint32_t n = uint32_t(session.persons());
	constexpr uint32_t kNone = 0xFFFFFFFFu;
	std::vector<InfectionRecord> records;
	std::vector<uint32_t> outbreak(n, kNone), infected_by(n, 0);
	for (uint32_t id = 0; id < n; ++id) {
		InfectionRecord r;
		if (disease.stage(id) != Stage::S && transmission.origin(id, r)) {
			records.push_back(r);
		}
	}
	std::sort(records.begin(), records.end(), [](const InfectionRecord &a, const InfectionRecord &b) {
		return a.time != b.time ? a.time < b.time : a.id < b.id;
	});
	std::vector<Outbreak> outbreaks;
	std::vector<std::array<uint64_t, kContexts>> daily(days);
	std::array<uint64_t, kContexts> by_context{};
	std::vector<double> generation_days;
	std::vector<uint32_t> infected_at(n, 0);
	uint64_t unknown_source = 0, detected = 0;
	for (const InfectionRecord &r : records) {
		infected_at[r.id] = r.time;
		if (r.source == kNoSource) {
			outbreak[r.id] = uint32_t(outbreaks.size());
			outbreaks.emplace_back();
		}
	}
	for (const InfectionRecord &r : records) {
		if (r.source == kNoSource) {
			continue;
		}
		const Context c = context_of(session, r);
		++by_context[c];
		++daily[std::min(r.time / kDay, days - 1)][c];
		++infected_by[r.source];
		generation_days.push_back(double(r.time - infected_at[r.source]) / kDay);
		outbreak[r.id] = outbreak[r.source];
		unknown_source += outbreak[r.id] == kNone;
		if (outbreak[r.id] != kNone) {
			++outbreaks[outbreak[r.id]].infected;
		}
	}
	for (const InfectionRecord &r : records) {
		if (outbreak[r.id] == kNone) {
			continue;
		}
		Outbreak &o = outbreaks[outbreak[r.id]];
		const Stage s = disease.stage(r.id);
		o.active += s != Stage::R && s != Stage::D;
		if (!scenario.has_medicine) {
			continue;
		}
		// Только пришедшие результаты: исход анализа записан заранее. Анализ делают и в поликлинике, и в больнице.
		const CareRecord *care = session.medicine().record(r.id);
		const BedRecord *bed = session.medicine().hospital().record(r.id);
		if (care != nullptr && care->positive && care->state == CareState::done) {
			o.detected = std::min(o.detected, care->result);
			++detected;
		} else if (bed != nullptr && bed->positive && bed->result < uint32_t(session.now())) {
			o.detected = std::min(o.detected, bed->result);
			++detected;
		}
	}

	std::printf("  \"new_infections\": [");
	std::vector<uint64_t> total(days, 0);
	for (uint32_t d = 0; d < days; ++d) {
		for (uint64_t x : daily[d]) {
			total[d] += x;
		}
		std::printf("%s%llu", d ? ", " : "", (unsigned long long)total[d]);
	}
	std::printf("],\n");
	// Удвоение — по отношению заражений последней недели к предыдущей: недельный ритм сокращается.
	if (days >= 14) {
		double last = 0.0, before = 0.0;
		for (uint32_t d = 0; d < 7; ++d) {
			last += double(total[days - 1 - d]);
			before += double(total[days - 8 - d]);
		}
		const double growth = before > 0.0 ? last / before : 0.0;
		std::printf("  \"weekly_growth\": %.3f, \"doubling_days\": ", growth);
		if (growth > 1.0) {
			std::printf("%.2f,\n", 7.0 * std::log(2.0) / std::log(growth));
		} else {
			std::printf("null,\n");
		}
	}
	const double infections = double(records.size() - outbreaks.size());
	std::printf("  \"infections\": %.0f, \"by_context\": {", infections);
	for (int c = 0; c < kContexts; ++c) {
		std::printf("%s\"%s\": %.3f", c ? ", " : "", kContextNames[c], infections > 0 ? double(by_context[c]) / infections : 0.0);
	}
	std::printf("},\n");
	// Сколько заразил один больной: только заражённые, чьё течение (кроме тяжёлого) уже закончилось бы.
	constexpr uint32_t kCourse = 21 * kDay;
	uint64_t sources = 0, caused = 0, none = 0;
	for (const InfectionRecord &r : records) {
		if (uint64_t(r.time) + kCourse <= uint64_t(days) * kDay) {
			++sources;
			caused += infected_by[r.id];
			none += infected_by[r.id] == 0;
		}
	}
	std::printf("  \"infected_by_one\": {\"sources\": %llu, \"mean\": %.3f, \"none_share\": %.3f},\n", (unsigned long long)sources,
			sources ? double(caused) / double(sources) : 0.0, sources ? double(none) / double(sources) : 0.0);
	print_quantiles("generation_days", generation_days);
	std::vector<uint32_t> sizes;
	std::vector<double> detected_day;
	uint64_t extinct = 0, first_none = 0;
	for (const Outbreak &o : outbreaks) {
		extinct += o.active == 0;
		first_none += o.infected == 0;
		if (o.active != 0) {
			sizes.push_back(o.infected);
		}
		if (o.detected != kNoEvent) {
			detected_day.push_back(double(o.detected) / kDay);
		}
	}
	const double count = double(std::max<size_t>(outbreaks.size(), 1));
	std::printf("  \"outbreaks\": %zu, \"extinct_share\": %.3f, \"nobody_infected_share\": %.3f, \"detected_share\": %.3f,\n",
			outbreaks.size(), double(extinct) / count, double(first_none) / count, double(detected_day.size()) / count);
	print_quantiles("alive_outbreak_infected", sizes);
	print_quantiles("first_detected_day", detected_day);
	const auto &stages = disease.counts();
	std::printf("  \"severe_now\": %llu, \"in_hospital_now\": %llu, \"dead\": %llu,\n", (unsigned long long)stages[int(Stage::V)],
			(unsigned long long)stages[int(Stage::H)], (unsigned long long)stages[int(Stage::D)]);
	const bool detected_match = !scenario.has_medicine || detected == session.medicine().detected();
	std::printf("  \"detected\": %llu, \"detected_match\": %s,\n", (unsigned long long)detected, detected_match ? "true" : "false");
	const bool ok = session.conserved() && session.violation_count() == 0 && unknown_source == 0 && detected_match;
	std::printf("  \"run_s\": %.1f, \"day_s\": %.2f, \"conserved\": %s, \"violations\": %llu, \"unknown_source\": %llu, \"state_hash\": \"%016llx\"\n}\n",
			run_s, run_s / days, session.conserved() ? "true" : "false", (unsigned long long)session.violation_count(),
			(unsigned long long)unknown_source, (unsigned long long)session.state_hash());
	return ok ? 0 : 1;
}
