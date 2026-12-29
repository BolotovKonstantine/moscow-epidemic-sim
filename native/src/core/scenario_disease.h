#pragma once

#include <string>

#include "json.h"
#include "mesim/session.h"

// Разбор объектов disease (#115) и medicine (#116, #117) сценария. Внутренний заголовок ядра.

namespace mesim {

// Ошибка — format_error с путём поля; значения проверены теми же правилами, что при запуске.
Status parse_disease(const json::Value &value, DiseaseScenario &out);
Status parse_medicine(const json::Value &value, const StayHomeSettings &stay_home, MedicineSettings &out);

} // namespace mesim
