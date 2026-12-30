#!/bin/sh
# Серия вспышек на полном регионе (#120). Запуск из корня репозитория:
#   benchmarks/outbreak_series/run.sh [сценарий] [суток] [нулевых пациентов] [seed болезни] [частоты контактов]
#       [каталог пакета] [каталог хранилища] [потоки] [указы]
# Указы — «10:masks:cvr,20:remote,40:-masks», по умолчанию нет.
# По умолчанию — game/scenarios/test_epidemic.json, 28 суток, 1000 нулевых пациентов, seed болезни 1, частоты
# из сценария («-»; иначе четыре числа 1/ч через запятую: семья, коллектив, посещение, рейс),
# data/packages/moscow-2021-0.9.0, хранилище data/processed/session-store, все ядра.
# Seed города — из сценария, поэтому места и планы считаются один раз (до получаса) и дальше читаются с диска.
set -eu
SCENARIO=${1:-game/scenarios/test_epidemic.json}
DAYS=${2:-28}
PATIENTS=${3:-1000}
SEED=${4:-1}
RATES=${5:--}
PACKAGE=${6:-data/packages/moscow-2021-0.9.0}
STORE=${7:-data/processed/session-store}
THREADS=${8:-$(sysctl -n hw.ncpu)}
DECREES=${9:--}
cmake -S native -B native/build/core -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build native/build/core --target mesim_outbreak_bench -j8 > /dev/null
sysctl -n machdep.cpu.brand_string
git rev-parse --short HEAD
native/build/core/mesim_outbreak_bench "$PACKAGE" "$SCENARIO" "$STORE" "$THREADS" "$DAYS" "$PATIENTS" "$SEED" "$RATES" "$DECREES"
