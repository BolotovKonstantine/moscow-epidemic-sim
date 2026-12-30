#include "scenario_disease.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace mesim {

namespace {

Status bad(const std::string &message) {
	return Status::error(StatusCode::format_error, "Сценарий: " + message);
}

// Обход полей с первой ошибкой: остальные чтения после неё ничего не меняют.
class Reader {
public:
	bool ok() const { return status_.ok(); }
	const Status &status() const { return status_; }
	void fail(const std::string &message) {
		if (ok()) {
			status_ = bad(message);
		}
	}

	// Объект ровно с этими полями.
	// group — поля, которых может не быть; если есть одно, нужны все. single — просто необязательное.
	bool object(const json::Value &v, const std::string &where, std::initializer_list<const char *> keys,
			std::initializer_list<const char *> group = {}, const char *single = nullptr) {
		if (!v.is_object()) {
			fail(where + " — объект");
			return false;
		}
		for (const auto &member : v.members) {
			if (std::find(keys.begin(), keys.end(), member.first) == keys.end() &&
					std::find(group.begin(), group.end(), member.first) == group.end() &&
					(single == nullptr || member.first != single)) {
				fail("неизвестное поле " + where + " «" + member.first + "»");
				return false;
			}
		}
		for (const char *key : keys) {
			if (v.get(key) == nullptr) {
				fail("нет поля " + where + "." + key);
				return false;
			}
		}
		const bool any = std::any_of(group.begin(), group.end(), [&v](const char *key) { return v.get(key) != nullptr; });
		for (const char *key : group) {
			if (any && v.get(key) == nullptr) {
				fail("нет поля " + where + "." + key + " (нужно вместе с соседними)");
				return false;
			}
		}
		return ok();
	}

	double number(const json::Value &v, const std::string &where, double low, double high) {
		if (!v.is_number() || !(v.real >= low && v.real <= high)) {
			fail(where + " — число от " + text(low) + " до " + text(high));
			return low;
		}
		return v.real;
	}

	// Числа по именам уровней; порядок имён — порядок кодов.
	template <size_t N>
	void levels(const json::Value &v, const std::string &where, std::initializer_list<const char *> names,
			std::array<double, N> &out, double high) {
		static_assert(N > 0, "уровни не заданы");
		if (names.size() != N || !object(v, where, names)) {
			return;
		}
		size_t i = 0;
		for (const char *name : names) {
			out[i++] = number(*v.get(name), where + "." + name, 0.0, high);
		}
	}

	// 11 квантилей в часах; без zero — положительные.
	void quantiles(const json::Value &v, const std::string &where, bool zero, std::array<double, kDurationQuantiles> &out) {
		if (!v.is_array() || v.items.size() != out.size()) {
			fail(where + " — 11 квантилей в часах (0, 10, …, 100 %)");
			return;
		}
		for (size_t i = 0; i < out.size(); ++i) {
			out[i] = number(v.items[i], where, 0.0, 8784.0);
			if ((!zero && out[i] <= 0.0) || (i > 0 && out[i] < out[i - 1])) {
				fail(where + (zero ? ": квантили не убывают" : ": квантили положительны и не убывают"));
			}
		}
	}

	// Вероятность из двух множителей: по поведению и по ресурсам семьи.
	void compliance(const json::Value &v, const std::string &where, StayHomeSettings &out) {
		if (object(v, where, { "behavior", "resources" })) {
			levels(*v.get("behavior"), where + ".behavior", { "careless", "average", "careful", "strict" }, out.behavior, 1.0);
			levels(*v.get("resources"), where + ".resources", { "low", "middle", "upper_middle", "high" }, out.resources, 1.0);
		}
	}

	uint32_t whole(const json::Value &v, const std::string &where, uint32_t low, uint32_t high) {
		if (!v.unsigned_in(low, high)) {
			fail(where + " — целое от " + std::to_string(low) + " до " + std::to_string(high));
			return low;
		}
		return uint32_t(v.magnitude);
	}

private:
	Status status_ = Status::success();
	static std::string text(double x) { return std::to_string(int64_t(x)); }
};

void parse_patient(Reader &r, const json::Value &v, PatientZero &out) {
	const std::string where = "disease.patient_zero";
	const bool by_id = v.is_object() && v.get("id") != nullptr;
	if (!r.object(v, where, by_id ? std::initializer_list<const char *>{ "stage", "id" }
								  : std::initializer_list<const char *>{ "stage", "draw" })) {
		return;
	}
	const json::Value &stage = *v.get("stage");
	if (!stage.is_string() || (stage.string != "E" && stage.string != "Ip")) {
		r.fail(where + ".stage — «E» или «Ip»");
		return;
	}
	out.without_latent = stage.string == "Ip";
	out.by_id = by_id;
	if (by_id) {
		if (!v.get("id")->unsigned_in(0, 0x7FFFFFFFu)) {
			r.fail(where + ".id — ID жителя от 0 до 2³¹ − 1");
			return;
		}
		out.id = uint32_t(v.get("id")->magnitude);
		return;
	}
	const json::Value &draw = *v.get("draw");
	if (!r.object(draw, where + ".draw", { "age", "regular_trips" })) {
		return;
	}
	const json::Value &age = *draw.get("age");
	if (!age.is_array() || age.items.size() != 2 || !age.items[0].unsigned_in(0, uint64_t(kMaxAge)) ||
			!age.items[1].unsigned_in(age.items[0].magnitude, uint64_t(kMaxAge))) {
		r.fail(where + ".draw.age — [от, до] лет, не больше " + std::to_string(kMaxAge));
		return;
	}
	out.min_age = uint8_t(age.items[0].magnitude);
	out.max_age = uint8_t(age.items[1].magnitude);
	if (draw.get("regular_trips")->kind != json::Kind::boolean) {
		r.fail(where + ".draw.regular_trips — true или false");
		return;
	}
	out.regular_trips = draw.get("regular_trips")->boolean;
}

} // namespace

Status parse_disease(const json::Value &v, DiseaseScenario &out) {
	Reader r;
	DiseaseScenario d;
	if (!r.object(v, "disease", { "value_kind", "contact_rate_per_h", "infectiousness", "durations_h", "health", "stay_home",
										"patient_zero" })) {
		return r.status();
	}
	const json::Value &kind = *v.get("value_kind");
	if (!kind.is_string() || kind.string != "game_setting") {
		r.fail("disease.value_kind должен быть «game_setting»: числа болезни вымышленные");
	}
	r.levels(*v.get("contact_rate_per_h"), "disease.contact_rate_per_h", { "household", "collective", "visit", "ride" },
			d.contact_rate_per_h, kMaxContactRate);

	std::array<double, 4> sources{};
	r.levels(*v.get("infectiousness"), "disease.infectiousness", { "Ip", "Ia", "Is", "V" }, sources, 4.0);
	d.settings.infectiousness[int(Stage::Ip)] = sources[0];
	d.settings.infectiousness[int(Stage::Ia)] = sources[1];
	d.settings.infectiousness[int(Stage::Is)] = sources[2];
	d.settings.infectiousness[int(Stage::V)] = sources[3];

	static const char *const kDurations[kCourseDurations] = { "latent", "presymptomatic", "asymptomatic", "symptomatic",
		"to_severe", "severe" };
	const json::Value &durations = *v.get("durations_h");
	if (r.object(durations, "disease.durations_h",
				{ "latent", "presymptomatic", "asymptomatic", "symptomatic", "to_severe", "severe" })) {
		for (int k = 0; k < kCourseDurations; ++k) {
			r.quantiles(*durations.get(kDurations[k]), std::string("disease.durations_h.") + kDurations[k], false,
					d.settings.durations_h[size_t(k)]);
		}
	}

	static const char *const kHealth[kHealthLevels] = { "robust", "typical", "chronic", "fragile" };
	const json::Value &health = *v.get("health");
	if (r.object(health, "disease.health", { "robust", "typical", "chronic", "fragile" })) {
		for (const char *name : kHealth) {
			const std::string where = std::string("disease.health.") + name;
			const json::Value &h = *health.get(name);
			if (!r.object(h, where, { "susceptibility", "p_symptomatic", "p_severe", "p_death" })) {
				break;
			}
			DiseaseSettings::Health o;
			o.susceptibility = r.number(*h.get("susceptibility"), where + ".susceptibility", 0.0, 4.0);
			o.p_symptomatic = r.number(*h.get("p_symptomatic"), where + ".p_symptomatic", 0.0, 1.0);
			o.p_severe = r.number(*h.get("p_severe"), where + ".p_severe", 0.0, 1.0);
			o.p_death = r.number(*h.get("p_death"), where + ".p_death", 0.0, 1.0);
			d.settings.health.push_back(o);
		}
	}

	r.compliance(*v.get("stay_home"), "disease.stay_home", d.stay_home);
	parse_patient(r, *v.get("patient_zero"), d.patient);
	if (!r.ok()) {
		return r.status();
	}
	// Остальное (латентный период не короче проверки порога) — правила самого расчёта.
	DiseaseParams params;
	const Status st = make_disease_params(d.settings, TransmissionOptions().sweep_s, params);
	if (!st.ok()) {
		return bad("disease: " + st.message);
	}
	out = d;
	return Status::success();
}

Status parse_medicine(const json::Value &v, const StayHomeSettings &stay_home, MedicineSettings &out) {
	Reader r;
	MedicineSettings m;
	if (!r.object(v, "medicine", { "value_kind", "seek_care", "seek_delay_h", "clinic_visits_per_1000", "clinic_hours", "visit_min",
										 "arrive_early_min", "booking_lead_h", "test_sensitivity", "result_delay_h", "isolation_days",
										 "isolation" },
				{ "beds_per_1000", "transfer_h", "hospital_death_factor" }, "report_delay_h")) {
		return r.status();
	}
	const json::Value &kind = *v.get("value_kind");
	if (!kind.is_string() || kind.string != "game_setting") {
		r.fail("medicine.value_kind должен быть «game_setting»: числа медицины вымышленные");
	}
	r.compliance(*v.get("seek_care"), "medicine.seek_care", m.seek_care);
	r.compliance(*v.get("isolation"), "medicine.isolation", m.isolation);
	r.quantiles(*v.get("seek_delay_h"), "medicine.seek_delay_h", true, m.seek_delay_h);
	r.quantiles(*v.get("result_delay_h"), "medicine.result_delay_h", true, m.result_delay_h);
	m.clinic_visits_per_1000 = r.number(*v.get("clinic_visits_per_1000"), "medicine.clinic_visits_per_1000", 0.0, 1000.0);
	const json::Value &hours = *v.get("clinic_hours");
	if (!hours.is_array() || hours.items.size() != 2) {
		r.fail("medicine.clinic_hours — [открытие, закрытие]");
	} else {
		m.clinic_open_h = r.whole(hours.items[0], "medicine.clinic_hours", 0, 23);
		m.clinic_close_h = r.whole(hours.items[1], "medicine.clinic_hours", 1, 24);
	}
	m.visit_min = r.whole(*v.get("visit_min"), "medicine.visit_min", 1, 480);
	m.arrive_early_min = r.whole(*v.get("arrive_early_min"), "medicine.arrive_early_min", 1, 480);
	m.booking_lead_h = r.whole(*v.get("booking_lead_h"), "medicine.booking_lead_h", 0, 168);
	m.test_sensitivity = r.number(*v.get("test_sensitivity"), "medicine.test_sensitivity", 0.0, 1.0);
	m.isolation_days = r.whole(*v.get("isolation_days"), "medicine.isolation_days", 0, 366);
	m.has_hospitals = v.get("beds_per_1000") != nullptr;
	if (m.has_hospitals) {
		m.hospital.beds_per_1000 = r.number(*v.get("beds_per_1000"), "medicine.beds_per_1000", 0.0, 1000.0);
		m.hospital.transfer_h = r.number(*v.get("transfer_h"), "medicine.transfer_h", 0.0, 168.0);
		m.hospital.death_factor = r.number(*v.get("hospital_death_factor"), "medicine.hospital_death_factor", 0.0, 1.0);
	}
	m.has_reports = v.get("report_delay_h") != nullptr;
	if (m.has_reports) {
		m.report_delay_h = r.number(*v.get("report_delay_h"), "medicine.report_delay_h", 0.0, 720.0);
	}
	if (!r.ok()) {
		return r.status();
	}
	const Status st = check_medicine_settings(m, stay_home);
	if (!st.ok()) {
		return bad("medicine: " + st.message);
	}
	out = m;
	return Status::success();
}

Status parse_measures(const json::Value &v, MeasureSettings &out, bool &has_cordon, CordonSettings &cordon) {
	Reader r;
	MeasureSettings m;
	const json::Value *zones = v.get("cordon");
	if (!r.object(v, "measures", { "value_kind", "compliance", "fatigue", "masks", "remote", "budget", "estimate_sample" }, {}, "cordon")) {
		return r.status();
	}
	const json::Value &kind = *v.get("value_kind");
	if (!kind.is_string() || kind.string != "game_setting") {
		r.fail("measures.value_kind должен быть «game_setting»: числа мер вымышленные");
	}
	r.levels(*v.get("compliance"), "measures.compliance", { "careless", "average", "careful", "strict" }, m.compliance, 1.0);
	const json::Value &fatigue = *v.get("fatigue");
	if (r.object(fatigue, "measures.fatigue", { "grace_days", "per_day", "floor" })) {
		m.grace_days = r.whole(*fatigue.get("grace_days"), "measures.fatigue.grace_days", 0, 36600);
		m.fatigue_per_day = r.number(*fatigue.get("per_day"), "measures.fatigue.per_day", 0.0, 1.0);
		m.fatigue_floor = r.number(*fatigue.get("floor"), "measures.fatigue.floor", 0.0, 1.0);
	}
	const json::Value &masks = *v.get("masks");
	if (r.object(masks, "measures.masks", { "capability", "source_factor", "receiver_factor", "prepare_h" })) {
		r.levels(*masks.get("capability"), "measures.masks.capability", { "low", "middle", "upper_middle", "high" }, m.mask_capability, 1.0);
		m.mask_source = r.number(*masks.get("source_factor"), "measures.masks.source_factor", 0.0, 1.0);
		m.mask_receiver = r.number(*masks.get("receiver_factor"), "measures.masks.receiver_factor", 0.0, 1.0);
		m.prepare_h[size_t(Measure::masks)] = r.whole(*masks.get("prepare_h"), "measures.masks.prepare_h", 0, 720);
	}
	const json::Value &remote = *v.get("remote");
	if (r.object(remote, "measures.remote", { "eligible", "prepare_h" })) {
		r.levels(*remote.get("eligible"), "measures.remote.eligible", { "low", "middle", "upper_middle", "high" }, m.remote_eligible, 1.0);
		m.prepare_h[size_t(Measure::remote)] = r.whole(*remote.get("prepare_h"), "measures.remote.prepare_h", 0, 720);
	}
	const json::Value &budget = *v.get("budget");
	if (r.object(budget, "measures.budget", { "start", "income", "masks", "remote" }, {}, "loss_factor")) {
		m.budget_start = r.number(*budget.get("start"), "measures.budget.start", 0.0, kMaxMoneyDays);
		m.budget_income = r.number(*budget.get("income"), "measures.budget.income", 0.0, kMaxMoneyDays);
		if (const json::Value *factor = budget.get("loss_factor")) {
			m.loss_factor = r.number(*factor, "measures.budget.loss_factor", 0.0, kMaxLossFactor);
		}
		for (const Measure measure : { Measure::masks, Measure::remote }) {
			const char *const name = measure == Measure::masks ? "masks" : "remote";
			const std::string where = std::string("measures.budget.") + name;
			const json::Value &price = *budget.get(name);
			if (r.object(price, where, { "intro", "daily" })) {
				m.price[size_t(measure)].intro = r.number(*price.get("intro"), where + ".intro", 0.0, kMaxMoneyDays);
				m.price[size_t(measure)].daily = r.number(*price.get("daily"), where + ".daily", 0.0, kMaxMoneyDays);
			}
		}
	}
	m.estimate_sample = r.whole(*v.get("estimate_sample"), "measures.estimate_sample", 1, kMaxEstimateSample);
	CordonSettings c;
	if (zones != nullptr && r.object(*zones, "measures.cordon", { "pass", "service_s", "patience_h", "prepare_h", "post_prepare_h",
				"area_km2", "max_zones", "max_posts", "intro", "daily", "new_post" })) {
		const json::Value &z = *zones;
		c.pass = r.number(*z.get("pass"), "measures.cordon.pass", 0.0, 1.0);
		c.service_s = r.whole(*z.get("service_s"), "measures.cordon.service_s", 1, 3600);
		c.patience_h = r.number(*z.get("patience_h"), "measures.cordon.patience_h", 1.0 / 60.0, 24.0);
		c.prepare_h = r.whole(*z.get("prepare_h"), "measures.cordon.prepare_h", 0, 720);
		c.post_prepare_h = r.number(*z.get("post_prepare_h"), "measures.cordon.post_prepare_h", 0.0, 720.0);
		if (r.object(*z.get("area_km2"), "measures.cordon.area_km2", { "min", "max" })) {
			c.area_min_km2 = r.number(*z.get("area_km2")->get("min"), "measures.cordon.area_km2.min", 0.01, 1000.0);
			c.area_max_km2 = r.number(*z.get("area_km2")->get("max"), "measures.cordon.area_km2.max", 0.01, 1000.0);
		}
		c.max_zones = r.whole(*z.get("max_zones"), "measures.cordon.max_zones", 1, kMaxCordonZones);
		c.max_posts = r.whole(*z.get("max_posts"), "measures.cordon.max_posts", 1, kMaxCordonPosts);
		for (const char *part : { "intro", "daily" }) {
			const std::string where = std::string("measures.cordon.") + part;
			const json::Value &price = *z.get(part);
			if (r.object(price, where, { "zone", "post" })) {
				const bool intro = part[0] == 'i';
				(intro ? c.zone.intro : c.zone.daily) = r.number(*price.get("zone"), where + ".zone", 0.0, kMaxMoneyDays);
				(intro ? c.post.intro : c.post.daily) = r.number(*price.get("post"), where + ".post", 0.0, kMaxMoneyDays);
			}
		}
		c.new_post = r.number(*z.get("new_post"), "measures.cordon.new_post", 0.0, kMaxMoneyDays);
		if (r.ok()) {
			const Status st = check_cordon_settings(c);
			if (!st.ok()) {
				r.fail(st.message);
			}
		}
	}
	if (!r.ok()) {
		return r.status();
	}
	has_cordon = zones != nullptr;
	cordon = c;
	out = m;
	return Status::success();
}

} // namespace mesim
