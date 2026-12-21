#!/usr/bin/env bash
# Host unit tests for pure firmware logic (no ESP-IDF / target hardware needed).
# Used by CI (.github/workflows/build-firmware.yml) and runnable locally:
#   bash test/run_tests.sh
set -euo pipefail

cd "$(dirname "$0")/.."

if [ -n "${CXX:-}" ]; then
    :
elif command -v clang++ >/dev/null 2>&1; then
    CXX=clang++
else
    CXX=g++
fi

ROOT="$(pwd)"
OUT="${TMPDIR:-/tmp}/m5stopwatch_unit_tests"

# test/stubs must come first so <hal/hal.h> and <mooncake_log.h> resolve to the
# host stubs; real headers under main/ provide the units under test.
"$CXX" -std=c++17 -Wall -Wextra -Werror \
    -DFMT_HEADER_ONLY \
    -I test/stubs \
    -I main \
    -I components/mooncake_log/src \
    -I main/apps/app_stopwatch \
    test/test_main.cpp \
    main/apps/app_stopwatch/model/stopwatch.cpp \
    -o "$OUT"

"$OUT"