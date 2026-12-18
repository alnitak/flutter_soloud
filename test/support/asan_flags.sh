#!/bin/bash
# The compiler flags of the --asan build of the native test scripts. Source
# it from the repo root, don't run it.
#
#   . test/support/asan_flags.sh
#   SANITIZER=("${ASAN_UBSAN_FLAGS[@]}")   # AddressSanitizer and UBSan
#   SANITIZER=("${ASAN_FLAGS[@]}")         # AddressSanitizer alone
#
# Both build at -O2 with debug info, as the CMake suite does (RelWithDebInfo):
# at -O1 the code that processes audio runs many times slower under the
# sanitizers. With GCC, UBSan's object-size check is left out, as in the CMake
# suite (see test/support/CMakeLists.header.cmake): ASan finds the accesses
# past the end of an object that the check looks for. With GCC 13,
# pitch_shift_filter_test --asan took 1636 s at -O1, 151 s at -O2 and 61 s
# at -O2 without the check.

ASAN_FLAGS=(-fsanitize=address -fno-omit-frame-pointer -g -O2)
ASAN_UBSAN_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O2)
case "$(c++ --version 2>/dev/null)" in
    *"Free Software Foundation"*) ASAN_UBSAN_FLAGS+=(-fno-sanitize=object-size) ;;
esac
