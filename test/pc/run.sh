#!/usr/bin/env bash
# Build and run the APASYNC PC tests. Needs g++ (on Windows: run inside WSL).
# Exit code 0 = everything passed.
cd "$(dirname "$0")"
FLAGS="-std=c++17 -Wall -Wextra -I. -I../../src"

# ── 1. The test program ──────────────────────────────────────────────────────────
g++ $FLAGS -o t test.cpp ../../src/APASYNC.cpp || { echo "BUILD FAILED"; exit 2; }
./t
suite=$?

# ── 2. Build-time settings check ─────────────────────────────────────────────────
# A sketch that #defines APASYNC_MAX_BLOCKS 2 must NOT link against a library built
# with the default (4): link error naming apasync_settings_2_<buffer>.
echo
echo "=== Build-time settings check ==="
build=0
g++ $FLAGS -c -o lib.o ../../src/APASYNC.cpp || { echo "BUILD FAILED"; exit 2; }
if g++ $FLAGS -DSETTINGS_SAME -o sm settings_mismatch.cpp lib.o; then
    echo "  PASS  control: same settings in sketch and library -> links"
else
    echo "  FAIL  control: same settings in sketch and library -> did NOT link"
    build=1
fi
out=$(g++ $FLAGS -o sm settings_mismatch.cpp lib.o 2>&1)
if [ $? -eq 0 ]; then
    echo "  FAIL  sketch with #define APASYNC_MAX_BLOCKS 2 linked (must fail)"
    build=1
elif echo "$out" | grep -q "apasync_settings_2_"; then
    echo "  PASS  sketch with #define APASYNC_MAX_BLOCKS 2 -> link error:"
    echo "$out" | grep -m1 "apasync_settings_2_" | sed 's/^/        /'
else
    echo "  FAIL  sketch with #define APASYNC_MAX_BLOCKS 2 failed, but not with the expected link error:"
    echo "$out" | head -5 | sed 's/^/        /'
    build=1
fi
rm -f lib.o sm

if [ $suite -ne 0 ] || [ $build -ne 0 ]; then
    echo; echo "RESULT: FAILED (test program exit $suite, build check $build)"; exit 1
fi
echo; echo "RESULT: ALL PASSED"
