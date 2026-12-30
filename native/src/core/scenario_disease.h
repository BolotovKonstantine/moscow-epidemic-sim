#pragma once

#include <string>

#include "json.h"
#include "mesim/session.h"

// Разбор объектов disease (#115), medicine (#116, #117) и measures (#141) сценария. Внутренний заголовок ядра.

namespace mesim {

// Ошибка — format_error с путём поля; значения проверены теми же правилами, что при запуске.
Status parse_disease(const json::Value &value, DiseaseScenario &out);
Status parse_medicine(const json::Value &value, const StayHomeSettings &stay_home, MedicineSettings &out);
Status parse_measures(const json::Value &value, MeasureSettings &out, bool &has_cordon, CordonSettings &cordon);

} // namespace mesim
