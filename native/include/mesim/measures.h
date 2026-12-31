#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "mesim/cordon.h"
#include "mesim/geometry.h"
#include "mesim/mobility.h"
#include "mesim/population.h"
#include "mesim/presence.h"
#include "mesim/sim_clock.h"
#include "mesim/status.h"

// Указы мэра (#141, docs/measures.md): подготовка, вступление и отмена, деньги, усталость и решение каждого
// жителя соблюдать меру. Маски действуют в TransmissionSim::set_masks (#142), удалённая работа — в RemoteWork (#143).
// Кордоны (#144, docs/cordon.md): здесь их указы, посты и деньги, пути — cordon.h, очереди — mobility.h.
// Состояние меняется лишь на границах интервалов и не зависит от порций времени, снимков и числа потоков.
// Эталон — game/sim/measures/measures_reference.gd.

namespace mesim {

class WorkerPool;

enum class Measure : uint8_t { masks, remote, cordon };
const char *measure_name(Measure measure);  // как в сценарии
constexpr int kMeasures = 2;  // меры, которые каждый решает соблюдать; кордонов бывает несколько

// Где действуют маски: биты видов групп; дома (бит 0) масок нет.
constexpr uint8_t kMaskCollective = 1 << int(PresenceKind::collective);  // работа и учёба
constexpr uint8_t kMaskVisit = 1 << int(PresenceKind::visit);
constexpr uint8_t kMaskRide = 1 << int(PresenceKind::ride);
constexpr uint8_t kMaskPlaces = kMaskCollective | kMaskVisit | kMaskRide;

// Команды: target — Measure; у введения масок value — виды мест, иначе 0. Виды 1 и 2 — mobility.h.
constexpr uint32_t kCommandDecree = 3;
constexpr uint32_t kCommandRepeal = 4;
// Кордон: ввести зону (value — номер из propose_cordon), снять указ target, поставить пост (value — узлы улицы:
// a << 32 | b), снять пост (value — его номер в указе).
constexpr uint32_t kCommandCordon = 5;
constexpr uint32_t kCommandCordonRepeal = 6;
constexpr uint32_t kCommandCordonPost = 7;
constexpr uint32_t kCommandCordonPostOff = 8;

constexpr int32_t kFatigueFull = 10000;       // усталости нет
constexpr double kMaxMoneyDays = 1.0e6;       // суммы — в суточных единицах
constexpr double kMaxLossFactor = 100.0;
constexpr uint32_t kMaxEstimateSample = 100000;
constexpr uint32_t kRemoteLossPercent = 20;   // часть смены из дома, которая считается потерянной (game_setting)

// Числа сценария, все — game_setting. Деньги — в суточных единицах (1 единица на 1000 жителей).
struct MeasureSettings {
	struct Price {
		double intro = 0.0, daily = 0.0;  // у масок — за каждый вид мест
	};
	std::array<double, kBehaviorLevels> compliance{};     // склонность по поведению
	std::array<double, kSocioLevels> mask_capability{};   // возможность носить маску по ресурсам
	std::array<double, kSocioLevels> remote_eligible{};   // доля работников, которым подходит удалённая работа
	uint32_t grace_days = 0;                              // суток без усталости
	double fatigue_per_day = 0.0, fatigue_floor = 1.0;
	double mask_source = 1.0, mask_receiver = 1.0;        // множители маски у заразного и восприимчивого
	std::array<uint32_t, kMeasures> prepare_h{};
	double budget_start = 0.0, budget_income = 0.0;
	double loss_factor = 0.0;  // во сколько раз доход падает сильнее доли потерянных рабочих часов
	std::array<Price, kMeasures> price{};
	uint32_t estimate_sample = 0;                         // жителей в суточной выборке для мэра
};

Status check_measure_settings(const MeasureSettings &settings);

struct CordonSettings {
	double pass = 0.0;                    // доля работников с пропуском
	uint32_t service_s = 9;               // проверка одного человека
	double patience_h = 2.0;              // сколько ждут едущие из дома
	uint32_t prepare_h = 24;              // затем до полуночи
	double post_prepare_h = 6.0;
	double area_min_km2 = 0.25, area_max_km2 = 25.0;
	uint32_t max_zones = kMaxCordonZones, max_posts = kMaxCordonPosts;
	MeasureSettings::Price zone, post;    // введение и сутки: за зону и за каждый пост
	double new_post = 0.0;
};

Status check_cordon_settings(const CordonSettings &settings);

struct CordonPostDecree {
	PostSite site;
	uint32_t from = 0, to = UINT32_MAX;   // берёт новые поездки в [from, to)
	uint32_t number = kRouteNone;         // номер в Cordons, когда зона вступила
};

struct CordonDecree {
	enum class State : uint8_t { preparing, active, over };
	uint32_t index = 0;  // порядковый номер изданных указов
	uint32_t from = 0;   // полночь вступления
	State state = State::preparing;
	bool ending = false;
	Polygon polygon;
	std::vector<CordonPostDecree> posts;

	// Работает ли пост в секунду t; у готовящейся зоны — откроется ли вместе с ней.
	bool working(size_t post, uint32_t t) const {
		return posts[post].from <= (t > from ? t : from) && t < posts[post].to;
	}
};

struct Decree {
	uint32_t index = 0;  // порядковый номер изданных указов
	uint32_t from = 0;   // секунда вступления
	uint8_t places = 0;  // виды мест, только у масок
};

enum class DecreeEvent : uint8_t {
	issued,     // издан, введение оплачено
	rejected,   // не хватило денег на введение
	withdrawn,  // отозван до вступления
	in_force,
	repealed,
	refused,    // кордон или пост поставить нельзя
	post_added,
	post_removed,
};
const char *decree_event_name(DecreeEvent event);  // как в эталоне

struct DecreeRecord {
	uint32_t time = 0;
	DecreeEvent event = DecreeEvent::issued;
	uint32_t index = 0;
	Measure measure = Measure::masks;
	int64_t money = 0;  // остаток после события, 1/1000 суточной единицы
};

struct BudgetDay {
	uint32_t time = 0;  // полночь
	int64_t income = 0, spent = 0, left = 0;
};

// Оценка соблюдения для мэра: случайная выборка в полночь; у удалённой работы — из подходящих работников.
struct ComplianceEstimate {
	uint32_t time = 0;
	Measure measure = Measure::masks;
	uint32_t yes = 0, asked = 0;
};

// Изменился состав соблюдающих или места указа.
struct ComplianceChange {
	uint32_t time = 0;
	Measure measure = Measure::masks;
	uint8_t places = 0;
	uint32_t persons = 0;
};

constexpr uint32_t kNeverBroke = UINT32_MAX;
constexpr uint32_t kForecastDays = 400;

class MeasuresSim {
public:
	// profile — общий профиль жителей (живёт дольше объекта), worker — 1 у работника с поездками на работу.
	Status init(const MeasureSettings &settings, uint64_t seed, const uint16_t *profile, const uint8_t *worker, size_t persons,
			uint32_t interval_s, WorkerPool &pool);
	bool active() const { return pool_ != nullptr; }

	// Рабочие часы закончившихся суток, до begin полуночи: они определяют её доход. planned_s = 0 — доход полный.
	void set_work(uint64_t lost_s, uint64_t planned_s);
	bool bankrupt() const { return bankrupt_at_ != kNeverBroke; }
	// Полночь, в которую денег не хватило на содержание: партия проиграна. kNeverBroke — такого не было.
	uint32_t bankrupt_at() const { return bankrupt_at_; }
	// Ближайшая ещё не наступившая полночь, в которую деньги кончатся при нынешних указах и последнем доходе.
	// kNeverBroke — не раньше чем через kForecastDays.
	uint32_t broke_at() const;

	// Включить кордоны: после init; net живёт дольше объекта.
	Status init_cordons(const CordonSettings &settings, const RouteNetwork &net, const uint8_t *worker);
	bool has_cordons() const { return net_ != nullptr; }
	// Проверить зону и улицы её постов (пары узлов) и запомнить для kCommandCordon. Точки — любые, зона — их оболочка.
	Status propose_cordon(const Polygon &points, const std::vector<std::pair<uint32_t, uint32_t>> &streets, uint32_t &index);

	static bool is_command(uint32_t kind) { return kind >= kCommandDecree && kind <= kCommandCordonPostOff; }
	Status check_command(const Command &command) const;
	// Граница интервала: сначала её команды в порядке приёма, затем begin. begin вызывается для каждой границы.
	void apply_command(const Command &command);
	void begin(uint32_t t);
	// Состав масок или их места изменились на последней границе.
	bool masks_changed() const { return masks_changed_; }
	uint8_t mask_places() const { return state_[int(Measure::masks)].places; }

	// Зоны или посты изменились; sync_cordons переносит посты, отдаёт действующие зоны и снимает признак.
	bool cordons_changed() const { return cordons_changed_; }
	std::vector<CordonZone> sync_cordons(Cordons &cordons, uint32_t t);
	void number_posts(Cordons &cordons);
	// Ближайшая после t смена зон или постов, если мэр больше ничего не издаст: её время, зоны и открытые посты.
	// UINT32_MAX — смен не будет.
	uint32_t next_cordons(uint32_t t, std::vector<CordonZone> &zones, std::vector<uint32_t> &open) const;
	const std::vector<CordonDecree> &cordons() const { return cordons_; }  // все изданные, по номеру
	const std::vector<uint64_t> &pass_bits() const { return pass_; }       // пропуск на работу

	const Decree *in_force(Measure m) const { return state_[int(m)].active ? &state_[int(m)].now : nullptr; }
	const Decree *preparing(Measure m) const { return state_[int(m)].pending ? &state_[int(m)].next : nullptr; }
	bool ending(Measure m) const { return state_[int(m)].ending; }  // отмена в ближайшую полночь
	bool complies(Measure m, uint32_t id) const { return bit(state_[int(m)].who, id); }
	const std::vector<uint64_t> &complying_bits(Measure m) const { return state_[int(m)].who; }
	uint32_t complying(Measure m) const { return state_[int(m)].count; }
	bool can_work_remotely(uint32_t id) const { return bit(eligible_, id); }
	int32_t fatigue(Measure m) const;  // множитель соблюдения, 1/10 000
	int64_t money() const { return money_; }
	int64_t income() const { return income_; }
	// Когда вступит указ (новый пост), изданный в секунду t, и цена введения.
	uint32_t starts(Measure m, uint32_t t) const;
	uint32_t post_starts(uint32_t t) const;
	int64_t intro_cost(Measure m, const Decree &decree) const;
	int64_t cordon_intro(uint32_t posts) const;
	int64_t cordon_daily(uint32_t posts) const;
	int64_t new_post_cost() const;
	const CordonSettings &cordon_rules() const { return cordon_; }
	int64_t daily_cost(uint32_t t) const;  // указов и постов, действующих в секунду t
	int64_t cost(Measure m, const Decree &decree) const { return cost(int(m), decree); }  // в сутки
	int64_t cost(const CordonDecree &decree, uint32_t t) const;
	// Уплачено за указ с номером index: введение, посты и сутки. Запас + доходы − сумма по указам = money().
	int64_t spent(uint32_t index) const { return index < spent_.size() ? spent_[index] : 0; }

	const std::vector<DecreeRecord> &log() const { return log_; }
	const std::vector<BudgetDay> &budget() const { return budget_; }
	const std::vector<ComplianceEstimate> &estimates() const { return estimates_; }
	const std::vector<ComplianceChange> &changes() const { return changes_; }

	uint64_t state_hash() const;  // 0, пока мэр ничего не решал: партия без указов совпадает с прежней
	uint64_t memory_bytes() const;

private:
	struct State {
		bool active = false, pending = false, ending = false;
		Decree now, next;
		uint32_t days = 0;             // накоплено суток действия
		int32_t used_fatigue = 0;      // при ней посчитан who; 0 — не соблюдает никто
		uint8_t places = 0;            // виды мест последнего изменения
		uint32_t count = 0;
		std::vector<uint64_t> who;     // бит на жителя
	};

	WorkerPool *pool_ = nullptr;
	const uint16_t *profile_ = nullptr;
	size_t persons_ = 0;
	uint32_t interval_s_ = kDefaultIntervalS;
	uint64_t key_ = 0, estimate_key_ = 0;
	uint32_t grace_ = 0, sample_ = 0;
	int32_t per_day_ = 0, floor_ = kFatigueFull;
	uint32_t tired_cap_ = 0;  // дальше усталость не растёт
	uint32_t prepare_s_[kMeasures] = {};
	int64_t intro_[kMeasures] = {}, daily_[kMeasures] = {};
	int64_t full_income_ = 0, income_ = 0, money_ = 0;  // доход без потерь и доход последних суток
	uint64_t loss_milli_ = 0;                          // loss_factor · 1000
	uint32_t bankrupt_at_ = kNeverBroke;
	uint32_t issued_ = 0;
	bool masks_changed_ = false;
	std::array<std::array<uint64_t, kBehaviorLevels * kSocioLevels>, kMeasures> threshold_{};  // ⌊P·2³²⌋
	State state_[kMeasures];
	std::vector<uint64_t> eligible_;
	const RouteNetwork *net_ = nullptr;
	CordonSettings cordon_;
	std::vector<CordonDecree> proposals_, cordons_;
	std::vector<uint64_t> pass_;
	bool cordons_changed_ = false;
	std::vector<int64_t> spent_;  // по номеру указа
	std::vector<DecreeRecord> log_;
	std::vector<BudgetDay> budget_;
	std::vector<ComplianceEstimate> estimates_;
	std::vector<ComplianceChange> changes_;

	static bool bit(const std::vector<uint64_t> &bits, uint32_t id) {
		return size_t(id >> 6) < bits.size() && ((bits[id >> 6] >> (id & 63)) & 1) != 0;
	}
	int64_t cost(int m, const Decree &decree) const;
	void note(uint32_t t, DecreeEvent event, uint32_t index, int m);
	void pay(uint32_t index, int64_t price);
	CordonDecree *cordon(uint32_t index);
	void apply_cordon(const Command &command);
	void midnight(uint32_t t);
	void recompute(uint32_t t, int m);
	void estimate(uint32_t t, int m);
};

// Удалённая работа (#143): соблюдающий не едет на работу и не входит в коллектив, посещения остаются. Кого указ
// застал на работе, возвращается в обычное время. Решения о болезни и медицине — раньше.
class RemoteWork : public TripGate {
public:
	void init(const MeasuresSim &measures, const TripGate &inner) {
		measures_ = &measures;
		inner_ = &inner;
	}
	TripDecision decide(uint32_t id, TripKind kind, uint32_t t) const override {
		const TripDecision d = inner_->decide(id, kind, t);
		return d == TripDecision::go && kind == TripKind::outbound && measures_->complies(Measure::remote, id) ? TripDecision::remote : d;
	}

private:
	const MeasuresSim *measures_ = nullptr;
	const TripGate *inner_ = nullptr;
};

} // namespace mesim
