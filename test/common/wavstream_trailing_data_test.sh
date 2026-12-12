#!/bin/bash
# Build and run the regression test for a disk-streamed WavStream voice of a
# FLAC or an MP3 with something after its audio: zero padding, an APEv2 tag
# with a large picture, an ID3v1 tag (see
# test/common/wavstream_trailing_data_test.cpp). The voice must not read what
# follows the audio (its decoder used to scan all of it in one mix), and must
# play to its source's count and end. Uses the null backend, so no audio
# hardware is needed. It reads two of the example's assets
# (example/assets/audio/sample-FLAC.flac, 8_bit_mentality.mp3). FLAC and MP3
# stream through dr_flac and dr_mp3, so it builds without the Xiph libraries.
#
# Pass --asan to build under AddressSanitizer and UndefinedBehaviorSanitizer,
# or --tsan to build under ThreadSanitizer.
#
# Verified on macOS (arm64): plain, --asan and --tsan.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=(-O1 -g)
OUT="${TMPDIR:-/tmp}/wavstream_trailing_data_test"
if [ "$1" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
elif [ "$1" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
fi

# dr_mp3's implementation is compiled in src/audiobuffer/mp3_stream_decoder.cpp,
# like in the plugin.
c++ -std=c++17 -Wall -Wextra -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -DNO_XIPH_LIBS \
    -I src/soloud/include \
    -I src/soloud/src/audiosource/wav \
    -o "$OUT" \
    test/common/wavstream_trailing_data_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/audiosource/wav/soloud_wavstream.cpp \
    src/soloud/src/audiosource/wav/dr_impl.cpp \
    src/audiobuffer/mp3_stream_decoder.cpp \
    src/soloud/src/backend/null/soloud_null.cpp

"$OUT"
