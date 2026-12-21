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

# fmt comes from the mooncake_log component, which is gitignored and only
# fetched by pio's pre-build script. On a fresh clone (e.g. CI running tests
# before the build) it does not exist yet, so fetch just that component.
LOG_SRC="components/mooncake_log/src"
if [ ! -f "$LOG_SRC/fmt/format.h" ]; then
    read -r LOG_URL LOG_REF < <(python3 -c "import json; r = next(x for x in json.load(open('repos.json')) if x['path'] == 'components/mooncake_log'); print(r['url'], r['branch'])")
    LOG_TMP="$(mktemp -d)"
    trap 'rm -rf "$LOG_TMP"' EXIT
    git -c advice.detachedHead=false clone --quiet --depth 1 --branch "$LOG_REF" "$LOG_URL" "$LOG_TMP/mooncake_log"
    LOG_SRC="$LOG_TMP/mooncake_log/src"
fi

# test/stubs must come first so <hal/hal.h> and <mooncake_log.h> resolve to the
# host stubs; real headers under main/ provide the units under test.
# -D_GLIBCXX_ASSERTIONS turns on libstdc++ bounds checks (matching CI's newer,
# hardened GCC) so out-of-bounds access fails locally too, not just on CI.
"$CXX" -std=c++17 -Wall -Wextra -Werror \
    -DFMT_HEADER_ONLY \
    -D_GLIBCXX_ASSERTIONS \
    -I test/stubs \
    -I main \
    -I "$LOG_SRC" \
    -I main/apps/app_stopwatch \
    test/test_main.cpp \
    main/apps/app_stopwatch/model/stopwatch.cpp \
    -o "$OUT"

"$OUT"