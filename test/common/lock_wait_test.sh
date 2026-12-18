#!/bin/bash
# Build and run the standalone native tests for waits on the locks the mixing
# threads and an OS interruption's handler share with the threads that control
# playback (see lock_wait_test.cpp for what each scenario verifies).
#
# Like engine_lifecycle_test this links the plugin's own `bindings.cpp` -- the
# engine is driven through the same exports Dart uses -- so it needs the whole
# plugin translation unit set. It is built with the test-only hooks enabled
# (SOLOUD_LIFECYCLE_TEST_HOOKS), which the shipping build never defines: they
# park a thread while it holds the lock under test.
#
# Needs no audio device and no assets: it is built with miniaudio's null
# backend only (MA_ENABLE_ONLY_SPECIFIC_BACKENDS + MA_ENABLE_NULL), so a
# failure to initialize is treated as a broken environment rather than a
# reason to pass vacuously; set SOLOUD_LIFECYCLE_TEST_ALLOW_NO_DEVICE=1 to
# downgrade that to a skip.
#
# Pass --asan to build under AddressSanitizer, or --tsan to build under
# ThreadSanitizer. A scenario name after it runs only that scenario.
#
# Verified on macOS (plain, --asan, --tsan).

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=()
OUT="${TMPDIR:-/tmp}/lock_wait_test"
if [ "$1" == "--asan" ]; then
    . test/support/asan_flags.sh
    SANITIZER=("${ASAN_FLAGS[@]}")
    OUT="${OUT}_asan"
    shift
elif [ "$1" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
    shift
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

# pffft.c is C99: the CMake build forces C for it, so do the same here rather
# than letting the C++ front end reject its VLAs.
cc -std=gnu99 -O2 -c "${SANITIZER[@]}" \
    -I src/pffft \
    -o "$WORK_DIR/pffft.o" \
    src/pffft/pffft.c

# The plugin's sources, shared by the native test builds
# (test/support/plugin_sources.txt).
. test/support/engine_sources.sh
plugin_sources

c++ -std=c++17 -O2 -w -pthread "${SANITIZER[@]}" \
    -DWITH_MINIAUDIO \
    -DMA_ENABLE_ONLY_SPECIFIC_BACKENDS -DMA_ENABLE_NULL \
    -DNO_XIPH_LIBS \
    -DSOLOUD_LIFECYCLE_TEST_HOOKS \
    "${PLUGIN_INCLUDES[@]}" \
    -o "$OUT" \
    test/common/lock_wait_test.cpp \
    "$WORK_DIR/pffft.o" \
    "${PLUGIN_SOURCES[@]}" \
    src/soloud/src/backend/miniaudio/soloud_miniaudio.cpp \
    "${PLUGIN_LIBS[@]}" \
    -ldl -lm

"$OUT" "$@"
