#include "mesim/hospital.h"

#include <algorithm>
#include <cmath>
#include <numeric>
#include <string>
#include <tuple>

#include "mesim/city_data.h"
#include "mesim/event_queue.h"
#include "mesim/rng.h"

namespace mesim {

namespace {

constexpr uint8_t kHospitalFacility = 0;  // код hospital колонки kind таблицы facilities
constexpr uint32_t kHospitalTestDraw = 4;  // 0–3 — обращение к врачу (medicine.cpp)

Status bad(const char *what) {
	return Status::error(StatusCode::invalid_argument, std::string("Больница: ") + what);
}

uint32_t boundary_after(uint32_t t) {
	return (t / kSecondsPerMinute + 1) * kSecondsPerMinute;
}

} // namespace

const char *bed_state_name(BedState state) {
	static const char *const kNames[kBedStates] = { "waiting", "assigned", "admitted", "closed" };
	return state < BedState::count ? kNames[int(state)] : "?";
}

const char *hospital_event_name(HospitalEventKind kind) {
	static const char *const kNames[size_t(HospitalEventKind::count)] = { "need", "bed", "admit", "negative", "positive", "release",
		"unserved", "discharge", "death" };
	return kind < HospitalEventKind::count ? kNames[size_t(kind)] : "?";
}

Status check_hospital_settings(const HospitalSettings &s) {
	if (!(s.beds_per_1000 >= 0.0 && s.beds_per_1000 <= 1000.0)) {
		return bad("коек на 1000 жителей — от 0 до 1000");
	}
	if (!(s.transfer_h >= 0.0 && s.transfer_h <= 168.0)) {
		return bad("перевозка — от 0 до 168 ч");
	}
	if (!(s.death_factor >= 0.0 && s.death_factor <= 1.0)) {
		return bad("доля риска при лечении вне [0, 1]");
	}
	return Status::success();
}

Status hospitals_from_city(const CityData &city, const RouteNetwork &net, std::vector<HospitalSite> &sites) {
	sites.clear();
	const Table &facilities = city.table(TableId::facilities);
	const auto kind = facilities.column<uint8_t>("kind");
	const auto x = facilities.column<int32_t>("x_cm");
	const auto y = facilities.column<int32_t>("y_cm");
	const auto offset = facilities.column<uint32_t>("building_offset");
	const auto pool = facilities.column<uint32_t>("buildings");
	const auto area = city.table(TableId::buildings).column<uint32_t>("floor_area_dm2");
	if (kind.size != facilities.rows() || x.size != kind.size || y.size != kind.size || offset.size != kind.size + 1 ||
			area.size != net.buildings) {
		return Status::error(StatusCode::format_error, "Больница: нет колонок учреждений");
	}
	PointGrid grid;
	grid.build(std::vector<RoutePoint>(net.endpoint_pos.begin(), net.endpoint_pos.begin() + std::ptrdiff_t(net.buildings)), {}, 500.0);
	for (size_t f = 0; f < kind.size; ++f) {
		if (kind[f] != kHospitalFacility) {
			continue;
		}
		HospitalSite site;
		if (offset[f] < offset[f + 1]) {
			site.building = pool[offset[f]];
			for (uint32_t i = offset[f]; i < offset[f + 1]; ++i) {
				site.area += area[pool[i]];
			}
		} else {
			double d = 0.0;
			site.building = grid.nearest({ double(x[f]) / 100.0, double(y[f]) / 100.0 }, nullptr, d);
			if (site.building < net.buildings) {
				site.area = area[site.building];
			}
		}
		if (site.building < net.buildings) {
			sites.push_back(site);
		}
	}
	return Status::success();
}

std::vector<uint32_t> share_beds(uint64_t total, const std::vector<HospitalSite> &sites) {
	uint64_t sum = 0;
	for (const HospitalSite &s : sites) {
		sum += s.area;
	}
	const bool equal = sum == 0;
	sum = equal ? sites.size() : sum;
	const auto part = [&](size_t i) { return total * (equal ? 1 : sites[i].area); };
	std::vector<uint32_t> beds(sites.size()), order(sites.size());
	uint64_t given = 0;
	for (size_t i = 0; i < sites.size(); ++i) {
		beds[i] = uint32_t(part(i) / sum);
		given += beds[i];
	}
	std::iota(order.begin(), order.end(), 0);
	std::sort(order.begin(), order.end(), [&](uint32_t a, uint32_t b) {
		const uint64_t x = part(a) % sum, y = part(b) % sum;
		return x != y ? x > y : a < b;
	});
	for (size_t i = 0; given < total; ++i, ++given) {
		++beds[order[i]];
	}
	return beds;
}

size_t DiseaseTest::profile_class(uint32_t id) const {
	const ProfileCodes codes = decode_profile(profile[id]);
	return size_t(codes.behavior) * kSocioLevels + codes.socio;
}

DiseaseTest::Result DiseaseTest::take(uint32_t id, uint32_t t, bool ill, uint32_t test_draw) const {
	const auto draw = [&](uint32_t n) {
		return philox4x32_10({ { id, n, 0, 0 } }, { { uint32_t(key), uint32_t(key >> 32) } }).c[0];
	};
	Result r;
	r.time = t + quantile_duration(delay, draw(test_draw + 1));
	r.positive = ill && draw(test_draw) < sensitivity;
	// Тот же розыгрыш, что у решения остаться дома при симптомах (#114).
	if (r.positive && RngDraws(behavior_key, id, 0, 0).next_u32() < isolate[profile_class(id)]) {
		r.isolated_until = r.time + isolation_s;
	}
	return r;
}

// ---------- Подготовка ----------

Status HospitalSim::init(MobilitySim &mobility, DiseaseSim &disease, const HospitalSettings &settings,
		const std::vector<HospitalSite> &sites, const DiseaseTest &test, const uint32_t *home, bool log_all, uint32_t watch) {
	clear();
	const Status st = check_hospital_settings(settings);
	if (!st.ok()) {
		return st;
	}
	if (sites.empty()) {
		return bad("в пакете нет больниц");
	}
	const RouteNetwork &net = mobility.planner().network();
	uint64_t area = 0;
	for (const HospitalSite &s : sites) {
		if (s.building >= net.buildings) {
			return bad("здание вне сети");
		}
		area += s.area;
	}
	total_beds_ = uint64_t(std::floor(double(mobility.persons()) * settings.beds_per_1000 / 1000.0));
	if (area > 0 && total_beds_ > ~uint64_t(0) / area) {
		return Status::error(StatusCode::limit_exceeded, "Больница: слишком большая площадь");
	}
	const std::vector<uint32_t> beds = share_beds(total_beds_, sites);
	for (size_t i = 0; i < sites.size(); ++i) {
		sites_.push_back({ sites[i].building, beds[i], beds[i], net.endpoint_pos[sites[i].building] });
	}
	free_ = total_beds_;
	disease_ = &disease;
	home_ = home;
	test_ = test;
	transfer_s_ = uint32_t(std::floor(settings.transfer_h * 3600.0 + 0.5));
	factor_ = uint32_t(std::floor(settings.death_factor * 65536.0 + 0.5));
	log_all_ = log_all;
	watch_ = watch;
	mobility_ = &mobility;
	return Status::success();
}

// ---------- Расчёт на границе минуты ----------

const BedRecord *HospitalSim::record(uint32_t id) const {
	const auto it = index_.find(id);
	return it != index_.end() ? &records_[it->second] : nullptr;
}

bool HospitalSim::isolated(uint32_t id, uint32_t t) const {
	const BedRecord *r = record(id);
	return r != nullptr && t < r->isolated_until && t >= r->result;
}

void HospitalSim::set_state(BedRecord &r, BedState state) {
	--counts_[size_t(r.state)];
	r.state = state;
	++counts_[size_t(state)];
}

void HospitalSim::note(uint32_t time, const BedRecord &r, HospitalEventKind kind) {
	++stats_.events[size_t(kind)];
	if (log_all_ || r.id == watch_) {
		log_.push_back({ time, r.id, kind, r.hospital });
	}
}

// Новые тяжёлые — в очередь; закончившаяся болезнь освобождает койку, где бы ни был больной.
void HospitalSim::take_changes(const std::vector<StageRecord> &changes, std::vector<HospitalMove> &moves) {
	for (const StageRecord &s : changes) {
		if (s.to == Stage::V) {
			BedRecord r;
			r.id = s.id;
			r.need = s.time;
			index_[s.id] = uint32_t(records_.size());
			records_.push_back(r);
			++counts_[size_t(BedState::waiting)];
			queue_.insert({ s.time, s.id });
			note(s.time, r, HospitalEventKind::need);
			continue;
		}
		if ((s.from != Stage::V && s.from != Stage::H) || s.to == Stage::H) {
			continue;
		}
		BedRecord &r = records_[index_.find(s.id)->second];
		r.closed = s.time;
		if (r.state == BedState::waiting) {
			queue_.erase({ r.need, r.id });
			note(s.time, r, HospitalEventKind::unserved);
		} else {
			++sites_[r.hospital].free;
			++free_;
			if (r.state == BedState::assigned) {
				note(s.time, r, HospitalEventKind::release);
			} else if (s.to == Stage::D) {
				note(s.time, r, HospitalEventKind::death);
				mobility_->hospital_death(s.id, s.time);
			} else {
				note(s.time, r, HospitalEventKind::discharge);
				moves.push_back({ r.id, 0, false });
			}
		}
		set_state(r, BedState::closed);
	}
}

void HospitalSim::assign(uint32_t now) {
	while (free_ > 0 && !queue_.empty()) {
		BedRecord &r = records_[index_.find(queue_.begin()->second)->second];
		queue_.erase(queue_.begin());
		const RoutePoint &home = mobility_->planner().network().endpoint_pos[home_[r.id]];
		double best = 0.0;
		for (uint32_t h = 0; h < sites_.size(); ++h) {
			const double dx = sites_[h].pos.x - home.x, dy = sites_[h].pos.y - home.y;
			const double d = dx * dx + dy * dy;
			if (sites_[h].free > 0 && (r.hospital == kNoHospital || d < best)) {
				best = d;
				r.hospital = h;
			}
		}
		--sites_[r.hospital].free;
		--free_;
		r.assigned = now;
		stats_.wait_s += now - r.need;
		set_state(r, BedState::assigned);
		note(now, r, HospitalEventKind::bed);
		const uint32_t arrival = (now + transfer_s_ + kSecondsPerMinute - 1) / kSecondsPerMinute * kSecondsPerMinute;
		arrivals_[arrival].push_back(uint32_t(&r - records_.data()));
	}
}

Status HospitalSim::admit(uint32_t now, const std::function<bool(uint32_t)> &detected, std::vector<HospitalMove> &moves) {
	while (!arrivals_.empty() && arrivals_.begin()->first <= now) {
		const std::vector<uint32_t> due = std::move(arrivals_.begin()->second);
		arrivals_.erase(arrivals_.begin());
		for (uint32_t index : due) {
			BedRecord &r = records_[index];
			// Исход ровно в эту секунду — уже без больницы: койку освободит следующая граница.
			if (r.state != BedState::assigned || disease_->next_change(r.id) <= now) {
				continue;
			}
			if (!mobility_->can_admit(r.id)) {  // в пути или вне региона: заберут, когда приедет
				arrivals_[now + kSecondsPerMinute].push_back(index);
				continue;
			}
			const Status st = disease_->admit(r.id, r.need, factor_);
			if (!st.ok()) {
				return st;
			}
			moves.push_back({ r.id, sites_[r.hospital].building, true });
			r.admitted = now;
			set_state(r, BedState::admitted);
			note(now, r, HospitalEventKind::admit);
			if (detected(r.id)) {
				continue;
			}
			const DiseaseTest::Result result = test_.take(r.id, now, true, kHospitalTestDraw);
			r.result = result.time;
			r.positive = result.positive;
			r.isolated_until = result.isolated_until;
			results_[boundary_after(r.result)].push_back(index);
		}
	}
	return Status::success();
}

Status HospitalSim::step(uint32_t now, const std::vector<StageRecord> &changes, const std::function<bool(uint32_t)> &detected,
		std::vector<DetectedCase> &found) {
	if (!active()) {
		return Status::success();
	}
	std::vector<HospitalMove> moves;
	take_changes(changes, moves);
	stats_.max_waiting = std::max<uint64_t>(stats_.max_waiting, queue_.size());
	assign(now);
	Status st = admit(now, detected, moves);
	while (!results_.empty() && results_.begin()->first <= now) {
		for (uint32_t index : results_.begin()->second) {
			const BedRecord &r = records_[index];
			note(r.result, r, r.positive ? HospitalEventKind::positive : HospitalEventKind::negative);
			if (r.positive) {
				found.push_back({ r.id, r.result });
			}
		}
		results_.erase(results_.begin());
	}
	return st.ok() ? mobility_->move_hospital(moves) : st;
}

// ---------- Проверка и выход ----------

bool HospitalSim::conserved() const {
	if (!active()) {
		return true;
	}
	std::array<uint64_t, kBedStates> counts{};
	std::vector<uint32_t> busy(sites_.size(), 0);
	for (const BedRecord &r : records_) {
		++counts[size_t(r.state)];
		if (r.state == BedState::assigned || r.state == BedState::admitted) {
			++busy[r.hospital];
		}
	}
	uint64_t free = 0;
	for (size_t h = 0; h < sites_.size(); ++h) {
		if (sites_[h].free > sites_[h].beds || busy[h] != sites_[h].beds - sites_[h].free) {
			return false;
		}
		free += sites_[h].free;
	}
	const auto &stages = disease_->counts();
	const uint64_t in_hospital = stages[size_t(Stage::H)] + disease_->pending_admissions();
	return counts == counts_ && free == free_ && queue_.size() == counts[size_t(BedState::waiting)] &&
			counts[size_t(BedState::admitted)] == in_hospital &&
			counts[size_t(BedState::waiting)] + counts[size_t(BedState::assigned)] + in_hospital ==
					stages[size_t(Stage::V)] + stages[size_t(Stage::H)];
}

std::vector<HospitalEvent> HospitalSim::log() const {
	std::vector<HospitalEvent> out = log_;
	std::stable_sort(out.begin(), out.end(), [](const HospitalEvent &a, const HospitalEvent &b) {
		return std::tie(a.time, a.id, a.kind) < std::tie(b.time, b.id, b.kind);
	});
	return out;
}

uint64_t HospitalSim::memory_bytes() const {
	constexpr uint64_t kNode = 4 * sizeof(void *);  // узел дерева или хеш-таблицы, оценка
	uint64_t bytes = sites_.capacity() * sizeof(Site) + records_.capacity() * sizeof(BedRecord) + log_.capacity() * sizeof(HospitalEvent) +
			index_.size() * (sizeof(uint64_t) + kNode) + index_.bucket_count() * sizeof(void *) + queue_.size() * (sizeof(uint64_t) + kNode);
	for (const auto *list : { &arrivals_, &results_ }) {
		for (const auto &minute : *list) {
			bytes += sizeof(minute) + kNode + minute.second.capacity() * sizeof(uint32_t);
		}
	}
	return bytes;
}

uint64_t HospitalSim::state_hash() const {
	uint64_t h = 0xcbf29ce484222325ull;
	const auto add = [&h](uint64_t word) {
		h ^= word;
		h *= 0x100000001b3ull;
	};
	for (const BedRecord &r : records_) {
		add(uint64_t(r.id) << 32 | r.hospital);
		add(uint64_t(r.need) << 32 | r.assigned);
		add(uint64_t(r.admitted) << 32 | r.closed);
		add(uint64_t(r.result) << 32 | r.isolated_until);
		add(uint64_t(r.state) << 8 | uint64_t(r.positive));
	}
	for (const Site &s : sites_) {
		add(uint64_t(s.beds) << 32 | s.free);
	}
	return h;
}

} // namespace mesim
