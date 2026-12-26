#!/bin/sh
# Прототип расчёта заражений по группам присутствия (#109, #113). Запуск из корня репозитория:
#   benchmarks/disease_contacts/run.sh [жителей] [seed] [потоки …]
# По умолчанию — 17 286 718 жителей, seed 20261226, 1 поток и все ядра. Пакет не нужен.
set -eu
[ $# -ge 2 ] || set -- "${1:-17286718}" 20261226
cmake -S native -B native/build/core -DCMAKE_BUILD_TYPE=Release > /dev/null
cmake --build native/build/core --target mesim_disease_bench -j8 > /dev/null
if [ "$(uname)" = Darwin ]; then
	sysctl -n machdep.cpu.brand_string hw.memsize
	sw_vers -productVersion
	pmset -g batt | head -1
fi
git rev-parse --short HEAD
native/build/core/mesim_disease_bench "$@"
