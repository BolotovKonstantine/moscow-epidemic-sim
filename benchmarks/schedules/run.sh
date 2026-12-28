#!/bin/sh
# Замер расписаний и поездок всего региона (#43, #44). Запуск из корня репозитория:
#   benchmarks/schedules/run.sh [каталог пакета] [seed] [потоки] [суток] [каталог хранилища] [предел кеша путей, МиБ] [доля заразных] [приёмов на 1000] [коек на 1000]
# По умолчанию — data/packages/moscow-2021-0.9.0, seed населения 20261013 (seed сессии — seed + 6), все ядра,
# 7 суток с понедельника, хранилище мест и планов — data/processed/session-store (вне Git), предел кеша путей
# 1024 МиБ (решение автора по #44). Доля заразных включает расчёт заражения (#113), 0 — один нулевой пациент.
# Приёмы на 1000 прикреплённых в рабочий день включают обращение к врачу (#116): все больные записываются. Койки на
# 1000 жителей включают больницы (#117): болезнь короткая, и половина больных становится тяжёлой. Первый запуск
# назначает места и планирует поездки и пишет их на диск, повторный читает с диска. Release-сборка через CMake.
set -eu
PACKAGE=${1:-data/packages/moscow-2021-0.9.0}
SEED=${2:-20261013}
THREADS=${3:-$(sysctl -n hw.ncpu)}
DAYS=${4:-7}
STORE=${5:-data/processed/session-store}
CACHE=${6:-1024}
cmake -S native -B native/build/core -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build native/build/core --target mesim_sched_bench -j8 > /dev/null
sysctl -n machdep.cpu.brand_string hw.memsize
sw_vers -productVersion
git rev-parse --short HEAD
/usr/bin/time -l native/build/core/mesim_sched_bench "$PACKAGE" "$SEED" "$THREADS" "$DAYS" "$STORE" "$CACHE" 300 ${7:+"$7"} ${8:+"$8"} ${9:+"$9"}
