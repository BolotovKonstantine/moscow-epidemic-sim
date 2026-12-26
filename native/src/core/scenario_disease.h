#pragma once

#include <string>

#include "json.h"
#include "mesim/session.h"

// Разбор объекта disease сценария (#115). Внутренний заголовок ядра.

namespace mesim {

// Ошибка — format_error с путём поля; значения проверены теми же правилами, что при запуске.
Status parse_disease(const json::Value &value, DiseaseScenario &out);

} // namespace mesim
