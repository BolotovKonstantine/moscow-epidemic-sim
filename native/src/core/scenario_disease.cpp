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
	bool object(const json::Value &v, const std::string &where, std::initializer_list<const char *> keys) {
		if (!v.is_object()) {
			fail(where + " — объект");
			return false;
		}
		for (const auto &member : v.members) {
			if (std::find(keys.begin(), keys.end(), member.first) == keys.end()) {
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
			const std::string where = std::string("disease.durations_h.") + kDurations[k];
			const json::Value &q = *durations.get(kDurations[k]);
			if (!q.is_array() || q.items.size() != size_t(kDurationQuantiles)) {
				r.fail(where + " — 11 квантилей в часах (0, 10, …, 100 %)");
				break;
			}
			for (int i = 0; i < kDurationQuantiles; ++i) {
				double &x = d.settings.durations_h[size_t(k)][size_t(i)];
				x = r.number(q.items[size_t(i)], where, 0.0, 8784.0);
				if (x <= 0.0 || (i > 0 && x < d.settings.durations_h[size_t(k)][size_t(i) - 1])) {
					r.fail(where + ": квантили положительны и не убывают");
				}
			}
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

	const json::Value &stay = *v.get("stay_home");
	if (r.object(stay, "disease.stay_home", { "behavior", "resources" })) {
		r.levels(*stay.get("behavior"), "disease.stay_home.behavior", { "careless", "average", "careful", "strict" },
				d.stay_home.behavior, 1.0);
		r.levels(*stay.get("resources"), "disease.stay_home.resources", { "low", "middle", "upper_middle", "high" },
				d.stay_home.resources, 1.0);
	}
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

} // namespace mesim
