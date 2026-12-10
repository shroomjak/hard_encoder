#!/bin/sh
# Хостовая проверка MMA-оценки скорости pc_sync_compensate_udeg() в Q16.16 (UTF-8).
# Из корня репозитория: sh tests/host/run_pc_link_ema_test.sh
# Требуются POSIX sh, cc (C99) и mktemp. Собирается настоящий
# esp32_master/main/pc_link.c без ESP-IDF (PC_LINK_HOST_MATH_ONLY).
# Проверка UB (переполнение int64, сдвиги отрицательных чисел):
#   CFLAGS="-fsanitize=undefined -fno-sanitize-recover=all" sh tests/host/run_pc_link_ema_test.sh
# Подробные сценарии и допуски - в преамбуле pc_link_ema_test.c.
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp)
trap 'rm -f "$out"' EXIT
# shellcheck disable=SC2086
cc -std=c99 -O2 -Wall -Wextra -Werror ${CFLAGS:-} -DPC_LINK_HOST_MATH_ONLY=1 \
   -Iesp32_master/main \
   esp32_master/main/pc_link.c tests/host/pc_link_ema_test.c -lm -o "$out"
"$out"
