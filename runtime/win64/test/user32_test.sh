#!/bin/sh
# Host test of the window / input layer: user32.c, rawinput.c and xinput.c with a
# fake backend from the test (no SDL, no core). Usage: sh runtime/win64/test/user32_test.sh
set -e
D=$(cd "$(dirname "$0")/.." && pwd)
OUT=${TMPDIR:-/tmp}/user32_test
${CC:-clang} -std=gnu11 -O1 -g -Wall -Wextra -Wno-unused-parameter -D_GNU_SOURCE -I"$D" -I"$D/../../tools/lift64" -o "$OUT" \
    "$D/test/user32_test.c" "$D/user32.c" "$D/rawinput.c" "$D/xinput.c" -lpthread
"$OUT"
