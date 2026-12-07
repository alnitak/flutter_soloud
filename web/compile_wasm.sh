#!/bin/bash

set -euo pipefail

BOLD_WHITE_ON_GREEN="\e[1;37;42m"
RESET="\e[0m"

# Comment this line or set it to 0 to build with opus and ogg.
# If set to 1, the plugin will be built without opus and ogg.
NO_XIPH_LIBS="0"

# Get number of CPU cores for parallel compilation
CORES=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 2)

# Check if we should force rebuild ogg and opus and not only the whole plugin.
# Since it takes a while to build the libraries, we don't want to do it every time.
FORCE_REBUILD_LIBS=0

# Check if we should skip Opus/Ogg
if [ -n "${NO_XIPH_LIBS+x}" ] && [ "$NO_XIPH_LIBS" = "1" ]; then
    SKIP_OPUS_OGG="1"
else
    SKIP_OPUS_OGG="0"
fi

# Directories
XIPH_DIR="$PWD/../xiph"
OPUS_DIR="$XIPH_DIR/opus"
OGG_DIR="$XIPH_DIR/ogg"
VORBIS_DIR="$XIPH_DIR/vorbis"
FLAC_DIR="$XIPH_DIR/flac"

# Clean and create build directory
if [ "${SKIP_ST:-0}" != "1" ]; then
    rm -f libflutter_soloud_plugin.js libflutter_soloud_plugin.wasm
fi
if [ "${SKIP_MT:-0}" != "1" ]; then
    rm -f libflutter_soloud_plugin_mt.js libflutter_soloud_plugin_mt.wasm
fi

# Handle Opus and Ogg compilation only if not skipped
if [ "${SKIP_OPUS_OGG}" != "1" ]; then
    # Clone Opus and Ogg if not exists
    if [ ! -d "$OPUS_DIR" ]; then
        git clone https://github.com/xiph/opus "$OPUS_DIR"
        # reset to a known good commit
        cd "$OPUS_DIR"
        git reset --hard c79a9bd
        cd -
    fi

    if [ ! -d "$OGG_DIR" ]; then
        git clone https://github.com/xiph/ogg "$OGG_DIR"
        # reset to a known good commit
        cd "$OGG_DIR"
        git reset --hard db5c7a4
        cd -
    fi

    if [ ! -d "$VORBIS_DIR" ]; then
        git clone https://github.com/xiph/vorbis "$VORBIS_DIR"
        # reset to a known good commit
        cd "$VORBIS_DIR"
        git reset --hard 84c0236
        cd -
    fi

    if [ ! -d "$FLAC_DIR" ]; then
        git clone https://github.com/xiph/flac "$FLAC_DIR"
        # reset to a known good commit
        cd "$FLAC_DIR"
        git reset --hard 9547dbc
        cd -
    fi

    # Build Ogg if not built or force rebuild is set
    echo -e "${BOLD_WHITE_ON_GREEN}Building Ogg${RESET}"
    if [ ! -f "$OGG_DIR/src/.libs/libogg.a" ] || [ $FORCE_REBUILD_LIBS -eq 1 ]; then
        cd "$OGG_DIR"
        ./autogen.sh
        emconfigure ./configure CFLAGS="-O3 -msimd128 -fPIC"
        emmake make -j$CORES
        cd -
    fi

    # Build Opus if not built or force rebuild is set
    echo -e "${BOLD_WHITE_ON_GREEN}Building Opus${RESET}"
    if [ ! -f "$OPUS_DIR/.libs/libopus.a" ] || [ $FORCE_REBUILD_LIBS -eq 1 ]; then
        cd "$OPUS_DIR"
        ./autogen.sh
        emconfigure ./configure \
            --disable-extra-programs \
            --disable-doc \
            --disable-rtcd \
            --disable-intrinsics \
            CFLAGS="-O3 -msimd128 -fno-math-errno -fno-trapping-math -ffp-contract=fast -fPIC"
        emmake make -j$CORES
        cd -
    fi

    # Opus keeps its public headers directly in include/, but the source
    # includes them as <opus/opus.h>. Create a compatibility symlink so the
    # same include path works for Opus as for the other Xiph libraries.
    if [ ! -L "$OPUS_DIR/include/opus" ]; then
        ln -sf . "$OPUS_DIR/include/opus"
    fi

    # Build Vorbis if not built or force rebuild is set
    echo -e "${BOLD_WHITE_ON_GREEN}Building Vorbis${RESET}"
    if [ ! -f "$VORBIS_DIR/lib/.libs/libvorbis.a" ] || [ $FORCE_REBUILD_LIBS -eq 1 ]; then
        cd "$VORBIS_DIR"
        ./autogen.sh
        emconfigure ./configure \
            CFLAGS="-O3 -msimd128 -fno-math-errno -fno-trapping-math -ffp-contract=fast -fPIC -L$OGG_DIR/src/.libs -I$OGG_DIR/include" \
            --with-ogg="$OGG_DIR"
        emmake make -j$CORES
        cd -
    fi

    # Build Flac if not built or force rebuild is set
    echo -e "${BOLD_WHITE_ON_GREEN}Building Flac${RESET}"
    if [ ! -f "$FLAC_DIR/src/libFLAC/.libs/libFLAC-static.a" ] || [ $FORCE_REBUILD_LIBS -eq 1 ]; then
        cd "$FLAC_DIR"
        ./autogen.sh
        emconfigure ./configure \
            CFLAGS="-O3 -msimd128 -fno-math-errno -fno-trapping-math -ffp-contract=fast -fPIC -L$OGG_DIR/src/.libs -I$OGG_DIR/include" \
            --with-ogg="$OGG_DIR" \
            --disable-cpplibs \
            --disable-doxygen-docs \
            --disable-xmms-plugin \
            --disable-cpplibs \
            --disable-programs \
            --disable-examples
        emmake make -j$CORES
        cd -
    fi

    echo -e "${BOLD_WHITE_ON_GREEN}Building libraries completed!${RESET}"
fi

    echo
    echo -e "${BOLD_WHITE_ON_GREEN}Start building flutter_soloud!${RESET}"

# Check if we need to recompile the final output
SOURCES=(
    ../src/soloud/src/core/*.c*
    ../src/soloud/src/filter/*.c*
    ../src/soloud/src/backend/miniaudio/*.c*
    ../src/soloud/src/audiosource/ay/*.c*
    ../src/soloud/src/audiosource/speech/*.c*
    ../src/soloud/src/audiosource/wav/*.c*
    ../src/mixeroutput/*.cpp
    ../src/soloud_common.cpp
    ../src/bindings.cpp
    ../src/player.cpp
    ../src/pffft/*.c*
    ../src/analyzer.cpp
    ../src/synth/*.cpp
    ../src/filters/*.cpp
    ../src/waveform/*.cpp
    ../src/audiobuffer/*.cpp
    ../src/native_decoder/os_decoder_web.cpp
)

# Prepare include directories and libraries based on configuration
INCLUDE_DIRS=(
    -I ../src/soloud/include
    -I ../src/soloud/src
    -I ../src
    -I ../src/filters
    -I ../src/synth
    -I ../src/pffft
    -I ../src/native_decoder
)

if [ "${SKIP_OPUS_OGG}" != "1" ]; then
    INCLUDE_DIRS+=(
        -I "$OPUS_DIR/include"
        -I "$OGG_DIR/include"
        -I "$VORBIS_DIR/include"
        -I "$FLAC_DIR/include"
    )
fi

LIBS=()
if [ "${SKIP_OPUS_OGG}" != "1" ]; then
    LIBS+=(
        "$OPUS_DIR/.libs/libopus.a"
        "$OGG_DIR/src/.libs/libogg.a"
        "$VORBIS_DIR/lib/.libs/libvorbis.a"
        "$VORBIS_DIR/lib/.libs/libvorbisenc.a"
        "$VORBIS_DIR/lib/.libs/libvorbisfile.a"
        "$FLAC_DIR/src/libFLAC/.libs/libFLAC-static.a"
    )
fi

# Define compiler flags based on NO_XIPH_LIBS
# SOLOUD_NO_ASSERTS: on web the engine runs entirely on the main browser
# thread, so the audio mutex (recursive, see Thread::createMutex) can be
# re-entered by the same thread. SoLoud's internal asserts assume the mutex
# is never re-entered (mInsideAudioThreadMutex) and would fire spuriously.
COMPILER_DEFINES="-D WITH_MINIAUDIO -D SIGNALSMITH_USE_PFFFT -D SOLOUD_NO_ASSERTS"
if [ "${SKIP_OPUS_OGG}" = "1" ]; then
    COMPILER_DEFINES="$COMPILER_DEFINES -D NO_XIPH_LIBS"
fi

# Now compile everything together.
#
# Two flavors are produced (see the AudioWorklet plan and issue #523):
#
# - ST (single-threaded, default): no `-pthread`/`SHARED_MEMORY`. The engine
#   runs entirely on the main browser thread on the web (all thread creation
#   is guarded out under `__EMSCRIPTEN__`), so pthreads are not strictly
#   needed at runtime. The WASM memory stays a plain ArrayBuffer and the
#   hosting page does NOT need to be cross-origin isolated (no COOP/COEP
#   headers). This flavor is used on pages that are not cross-origin
#   isolated (e.g. game portals like CrazyGames/Poki).
#
# - MT (multi-threaded): with `-pthread`/`SHARED_MEMORY`. The WASM memory is
#   a SharedArrayBuffer, so the page MUST be served with COOP/COEP headers.
#   This flavor is picked at runtime by init_soloud.js only when the
#   page is cross-origin isolated, and is the foundation for threading-based
#   features (AudioWorklet rendering, off-thread encode/decode).
#
# Both flavors use MODULARIZE with the same EXPORT_NAME so the Dart bindings
# (`Module_soloud._…` externs) work unchanged with either one.
build_flavor() {
    local output_name="$1"
    shift
    # -g -fdebug-compilation-dir=./debug \
    # -s NO_DISABLE_EXCEPTION_CATCHING=1 \
    em++ -O3 \
        "$@" \
        -s ASSERTIONS=${ASSERTIONS:-0} \
        ${INCLUDE_DIRS[@]} \
        ${SOURCES[@]} \
        ${LIBS[@]} \
        ${COMPILER_DEFINES} \
        -msimd128 \
        -std=c++17 \
        -s "EXPORTED_RUNTIME_METHODS=['ccall','cwrap','setValue','getValue','UTF8ToString','HEAPF32','HEAPU8']" \
        -s "EXPORTED_FUNCTIONS=['_free', '_malloc', '_memcpy', '_memset']" \
        -s NO_EXIT_RUNTIME=1 \
        -s STACK_SIZE=4194304 \
        -s ALLOW_MEMORY_GROWTH=1 \
        -s INITIAL_MEMORY=16777216 \
        -s MAXIMUM_MEMORY=2147483648 \
        -s MODULARIZE=1 \
        -s EXPORT_NAME="'Module_soloud'" \
        -o "../web/${output_name}.js"
}

# ST flavor (default, keeps the historical file names).
if [ "${SKIP_ST:-0}" != "1" ]; then
    echo -e "${BOLD_WHITE_ON_GREEN}Building single-threaded flavor (libflutter_soloud_plugin)${RESET}"
    build_flavor "libflutter_soloud_plugin"
fi

# MT flavor (requires COOP/COEP; selected at runtime only when isolated).
# MA_ENABLE_AUDIO_WORKLETS: render audio on a real-time AudioWorklet thread
# instead of the deprecated main-thread ScriptProcessorNode. This needs
# AUDIO_WORKLET/WASM_WORKERS (shared WASM memory with the worklet thread,
# hence SHARED_MEMORY) and ASYNCIFY (miniaudio spin-waits on
# emscripten_sleep() while the worklet thread starts up, see
# ma_device_init__webaudio in miniaudio.h; only initEngine/changeDevice can
# reach that sleep, and on web they are invoked via async ccall from Dart).
# PTHREAD_POOL_SIZE=0: no workers are started ahead of need. On web the only
# threads SoLoud can start are the detached idle-timeout worker
# (setAudioDeviceIdleTimeout) and the engine teardown worker; the
# pause scheduler, analyzer, mixer-output and background decode threads are
# native only. A detached thread gets its worker on demand when the main
# thread next yields. A pool of 8 started 8 idle workers in every isolated
# page, each with its own copy of this module's JS and instance: 73-97 MB of
# an iPhone 11 tab's peak in Safari.
# NOTE: no SAFE_HEAP here — SAFE_HEAP aborts on legitimate TLS accesses
# (errno/__pthread_self) made by libc on the AudioWorklet rendering thread.
# NOTE: SoLoud mutexes in this flavor are NOT pthread mutexes (see
# soloud_thread.cpp): musl's pthread mutexes are broken on AudioWorklet
# threads (__pthread_self() is null there, so ownership bookkeeping and
# recursive re-entry detection fail and a contended lock aborts the module).
# Thread::createMutex returns a custom TLS-keyed recursive spin mutex that
# never lowers to a futex wait.
echo -e "${BOLD_WHITE_ON_GREEN}Building multi-threaded flavor (libflutter_soloud_plugin_mt)${RESET}"
if [ "${SKIP_MT:-0}" != "1" ]; then
    build_flavor "libflutter_soloud_plugin_mt" \
        -pthread \
        -DMA_ENABLE_AUDIO_WORKLETS \
        -s SHARED_MEMORY=1 \
        -s PTHREAD_POOL_SIZE=0 \
        -s ALLOW_BLOCKING_ON_MAIN_THREAD=1 \
        -s AUDIO_WORKLET=1 \
        -s WASM_WORKERS=1 \
        -s ASYNCIFY=1 \
        -s ASYNCIFY_STACK_SIZE=65536
fi

echo
echo -e "${BOLD_WHITE_ON_GREEN}Build completed successfully...${RESET}"
if [ "${SKIP_OPUS_OGG}" != "1" ]; then
    echo -e "${BOLD_WHITE_ON_GREEN}with Opus and Ogg${RESET}"
else
    echo -e "${BOLD_WHITE_ON_GREEN}without Opus and Ogg${RESET}"
fi
