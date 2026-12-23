#!/bin/sh
# Host test of the 64-bit kernel32 layer: builds runtime/win64/k32_*.c with the
# test (no core, no lifted code) and runs it. Usage: sh runtime/win64/test/k32_test.sh
set -e
D=$(cd "$(dirname "$0")/.." && pwd)
OUT=${TMPDIR:-/tmp}/k32_test
${CC:-clang} -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -I"$D" -o "$OUT" \
    "$D/test/k32_test.c" "$D"/k32_sync.c "$D"/k32_thread.c "$D"/k32_file.c "$D"/k32_time.c "$D"/k32_str.c "$D"/k32_sys.c -lpthread
"$OUT"
