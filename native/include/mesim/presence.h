#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "mesim/status.h"

// Группы совместного присутствия (#113, docs/infection.md#где-люди-заражаются): движение сообщает входы
// и выходы, расчёт заражения (transmission.h) их складывает. Коды групп сплошные: семьи, коллективы,
// здания посещений, затем вагоны рейсов блоками по суткам отправления. Блоков столько, чтобы самый долгий
// рейс закончился раньше, чем его блок займут новые сутки: обычно два.

namespace mesim {

constexpr uint32_t kNoGroup = 0xFFFFFFFFu;

enum class PresenceKind : uint8_t { household, collective, visit, ride, count };
constexpr int kPresenceKinds = static_cast<int>(PresenceKind::count);
const char *presence_kind_name(PresenceKind kind);

struct PresenceLayout {
	uint32_t households = 0;
	uint32_t collectives = 0;
	uint32_t visits = 0;
	uint32_t rides = 0;  // вагонов в блоке одних суток
	uint32_t ride_blocks = 2;

	uint32_t first_visit() const { return households + collectives; }
	uint32_t first_ride(uint32_t day) const { return first_visit() + visits + (day % ride_blocks) * rides; }
	uint64_t total() const { return uint64_t(households) + collectives + visits + uint64_t(ride_blocks) * rides; }
	PresenceKind kind(uint32_t group) const {
		return group < households ? PresenceKind::household :
				group < first_visit() ? PresenceKind::collective :
				group < first_visit() + visits ? PresenceKind::visit : PresenceKind::ride;
	}
};

struct PresenceEvent {
	uint32_t time = 0;
	uint32_t id = 0;
	uint32_t code = 0;  // группа | вход << 31
	static PresenceEvent make(uint32_t time, uint32_t id, uint32_t group, bool enter) {
		return { time, id, group | uint32_t(enter) << 31 };
	}
	uint32_t group() const { return code & 0x7FFFFFFFu; }
	bool enter() const { return (code >> 31) != 0; }
};

struct PresentRider {
	uint32_t id = 0;
	uint32_t group = 0;
};

// Что за группа — для записи о заражении.
struct PresencePlace {
	PresenceKind kind = PresenceKind::household;
	uint32_t a = kNoGroup, b = 0, c = 0;  // семья | коллектив | здание | сутки рейса, номер, вагон
	uint32_t route = kNoGroup;            // маршрут рейса
};

// Кто где сейчас. Умерший остаётся в учёте движения на своём месте, из групп его убирает расчёт заражения.
class PresenceView {
public:
	virtual ~PresenceView() = default;
	virtual PresenceLayout presence_layout() const = 0;
	// Группы жителей [first, first + count); едущий и житель вне групп — kNoGroup.
	virtual void standing_groups(uint32_t first, uint32_t count, uint32_t *out) const = 0;
	// Группа жителя, в том числе вагон.
	virtual uint32_t present_group(uint32_t id) const = 0;
	// Едущие по порциям (рейсам).
	virtual size_t carriers() const = 0;
	virtual void riders(size_t carrier, std::vector<PresentRider> &out) const = 0;
	// Присутствующие в группе; у зданий посещений списка нет — false.
	virtual bool members(uint32_t group, std::vector<uint32_t> &out) const = 0;
	virtual PresencePlace describe(uint32_t group) const = 0;
};

// Получатель входов и выходов окна [begin, end) не длиннее минуты. События окна разложены по
// спискам в произвольном порядке; вызывается между окнами из вызывающего потока.
class PresenceObserver {
public:
	virtual ~PresenceObserver() = default;
	virtual Status on_window(uint32_t begin, uint32_t end, const std::vector<const std::vector<PresenceEvent> *> &events) = 0;
};

} // namespace mesim
