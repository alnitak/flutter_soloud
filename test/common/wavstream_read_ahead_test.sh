#!/bin/bash
# Build and run the test of a disk-streamed WavStream voice reading its file
# ahead of its decoder, on a thread of its own (see
# test/common/wavstream_read_ahead_test.cpp): its bytes as a DiskFile's, no
# read on the mixing thread once its reader runs (back round a loop too, from
# the head its source keeps), the same samples as from memory (MP3, WAV,
# FLAC, Ogg Vorbis, Opus), and in the mixer: loops with a loop fade, seeks
# inside and outside what it read ahead, render-ahead with a play() inside
# its window, and the end of a voice, of its source and of the engine, none of
# which waits for its reader. Uses the null backend, so no audio hardware is
# needed. It reads the example's assets (example/assets/audio/).
#
# Ogg Vorbis and Opus need the Xiph libraries; they are linked from the system
# (brew: libogg libvorbis opus flac). Without all of them, or with NO_XIPH=1,
# it builds without them and skips those files.
#
# With ffmpeg installed it also makes, in a temporary directory: a FLAC of
# big frames (24-bit stereo in blocks of 16384, up to 98 KB a frame: a
# second of loud noise, then two minutes of faint noise), whose head and ring
# must hold two and four of its biggest frames, more than its average bitrate
# alone would give them; a FLAC at 192 kHz (24-bit stereo in blocks of 4096: a
# second of loud noise, then two minutes of silence), three of whose frames
# one mix takes; an Opus file of pages up to 64 KB (25 s of noise at
# 510 kbps, then 125 s of silence), whose head and ring must hold two and
# four of its biggest page; and two MP3s, one with an Info frame (a frame
# count, as LAME writes) and one without, which play to their end with a
# trailing tag after them. Audio files after the option are tested too.
#
# Pass --asan to build under AddressSanitizer and UndefinedBehaviorSanitizer,
# or --tsan to build under ThreadSanitizer. Sanitized runs skip the checks
# that paced reads never miss the ring (the sanitizer slows the reader too
# much to keep ahead).
#
# Verified on macOS (arm64): plain, --asan and --tsan; and cross-built with
# mingw-w64 (x86_64, without the Xiph libraries or ffmpeg's files) under
# Wine in test/docker's Windows image.

set -e

REPO_ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$REPO_ROOT"

SANITIZER=(-O1 -g)
OUT="${TMPDIR:-/tmp}/wavstream_read_ahead_test"
if [ "$1" == "--asan" ]; then
    SANITIZER=(-fsanitize=address,undefined -fno-omit-frame-pointer -g -O1)
    OUT="${OUT}_asan"
    shift
elif [ "$1" == "--tsan" ]; then
    SANITIZER=(-fsanitize=thread -g -O1)
    OUT="${OUT}_tsan"
    shift
fi

XIPH_HEADERS=(ogg/ogg.h vorbis/codec.h vorbis/vorbisfile.h opus/opus.h FLAC/stream_decoder.h)
XIPH_LINK=(vorbisfile vorbis ogg opus FLAC)

# Sets XIPH_PREFIX to the first prefix with every header and library, so a
# partial install falls back to NO_XIPH_LIBS instead of failing to build;
# XIPH_MISSING says what each partial install lacks.
find_xiph() {
    XIPH_PREFIX=""
    XIPH_MISSING=""
    local prefix header lib missing
    for prefix in /opt/homebrew /usr/local /usr; do
        missing=()
        for header in "${XIPH_HEADERS[@]}"; do
            [ -f "$prefix/include/$header" ] || missing+=("$header")
        done
        [ ${#missing[@]} -eq ${#XIPH_HEADERS[@]} ] && continue
        for lib in "${XIPH_LINK[@]}"; do
            printf 'int main() { return 0; }\n' |
                c++ -x c++ - -o /dev/null -L "$prefix/lib" "-l$lib" 2>/dev/null ||
                missing+=("lib$lib")
        done
        if [ ${#missing[@]} -eq 0 ]; then
            XIPH_PREFIX="$prefix"
            return 0
        fi
        XIPH_MISSING="$XIPH_MISSING $prefix lacks ${missing[*]};"
    done
    return 1
}

XIPH_FLAGS=()
XIPH_LIBS=()
if [ "${NO_XIPH:-0}" == "1" ]; then
    XIPH_FLAGS=(-DNO_XIPH_LIBS)
elif find_xiph; then
    XIPH_FLAGS=(-I "$XIPH_PREFIX/include")
    XIPH_LIBS=(-L "$XIPH_PREFIX/lib")
    for lib in "${XIPH_LINK[@]}"; do
        XIPH_LIBS+=("-l$lib")
    done
else
    echo "Xiph libraries not found;${XIPH_MISSING} building with NO_XIPH_LIBS" >&2
    XIPH_FLAGS=(-DNO_XIPH_LIBS)
fi

c++ -std=c++17 -Wall -Wextra -pthread "${SANITIZER[@]}" \
    -DWITH_NULL \
    -DSOLOUD_LIFECYCLE_TEST_HOOKS \
    "${XIPH_FLAGS[@]}" \
    -I src/soloud/include \
    -I src/soloud/src/audiosource/wav \
    -o "$OUT" \
    test/common/wavstream_read_ahead_test.cpp \
    src/soloud/src/core/*.cpp \
    src/soloud/src/audiosource/wav/soloud_wavstream.cpp \
    src/soloud/src/audiosource/wav/dr_impl.cpp \
    src/soloud/src/audiosource/wav/mb_ogg.cpp \
    src/audiobuffer/mp3_stream_decoder.cpp \
    src/soloud/src/backend/null/soloud_null.cpp \
    src/device_lifecycle_test_hooks.cpp \
    "${XIPH_LIBS[@]}"

EXTRA=()
if command -v ffmpeg > /dev/null 2>&1; then
    WORK_DIR="$(mktemp -d)"
    trap 'rm -rf "$WORK_DIR"' EXIT
    BIG_FLAC="$WORK_DIR/big_frames.flac"
    NOISE="anoisesrc=d=1:a=1:r=48000:seed=1[a];anoisesrc=d=1:a=1:r=48000:seed=2[b];[a][b]amerge=inputs=2[loud]"
    FAINT="anoisesrc=d=120:a=0.000005:r=48000:seed=3[c];anoisesrc=d=120:a=0.000005:r=48000:seed=4[d]"
    ffmpeg -loglevel error -y \
        -filter_complex "$NOISE;$FAINT;[c][d]amerge=inputs=2[faint];[loud][faint]concat=n=2:v=0:a=1" \
        -c:a flac -sample_fmt s32 -bits_per_raw_sample 24 -frame_size 16384 "$BIG_FLAC" &&
        EXTRA+=("$BIG_FLAC")
    HIGH_RATE_FLAC="$WORK_DIR/high_rate.flac"
    NOISE="anoisesrc=d=1:a=1:r=192000:seed=1[a];anoisesrc=d=1:a=1:r=192000:seed=2[b];[a][b]amerge=inputs=2[loud]"
    ffmpeg -loglevel error -y -f lavfi -i "anullsrc=r=192000:cl=stereo:d=120" \
        -filter_complex "$NOISE;[loud][0]concat=n=2:v=0:a=1" \
        -c:a flac -sample_fmt s32 -bits_per_raw_sample 24 -frame_size 4096 "$HIGH_RATE_FLAC" &&
        EXTRA+=("$HIGH_RATE_FLAC")
    NO_XING_MP3="$WORK_DIR/no_xing.mp3"
    ffmpeg -loglevel error -y -f lavfi -i "anoisesrc=d=30:a=0.5:r=44100:seed=5" -ac 2 \
        -c:a libmp3lame -b:a 128k -write_xing 0 "$NO_XING_MP3" && EXTRA+=("$NO_XING_MP3")
    INFO_MP3="$WORK_DIR/info.mp3"
    ffmpeg -loglevel error -y -f lavfi -i "anoisesrc=d=30:a=0.5:r=44100:seed=7" -ac 2 \
        -c:a libmp3lame -b:a 128k "$INFO_MP3" && EXTRA+=("$INFO_MP3")
    if [ "${XIPH_FLAGS[0]}" != "-DNO_XIPH_LIBS" ]; then
        BIG_OPUS="$WORK_DIR/big_pages.opus"
        NOISE="anoisesrc=d=25:a=1:r=48000:seed=1[a];anoisesrc=d=25:a=1:r=48000:seed=2[b];[a][b]amerge=inputs=2[loud]"
        ffmpeg -loglevel error -y -f lavfi -i "anullsrc=r=48000:cl=stereo:d=125" \
            -filter_complex "$NOISE;[loud][0]concat=n=2:v=0:a=1" \
            -c:a libopus -b:a 510k "$BIG_OPUS" && EXTRA+=("$BIG_OPUS")
    fi
fi

"$OUT" "$@" "${EXTRA[@]}"
