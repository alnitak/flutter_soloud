#!/bin/bash
# Builds and runs one iOS test that links the whole engine
# (test/support/engine_sources.sh, with the Objective-C++ miniaudio shim and
# the real CoreAudio backend, AVAudioSession included). Used by the
# test/ios/*_test.sh scripts that drive the FFI entry points. Source it, then:
#
#   ios_engine_test <name> "$@"
#
# builds test/ios/<name>.mm and runs it in the iOS simulator with `xcrun
# simctl spawn` (see test/support/ios_simulator.sh), or with --device on a
# connected iPhone or iPad, as an app (see test/support/ios_device.sh). Passes
# --strict through. Engine objects are cached under
# $TMPDIR/soloud_iossim_engine_objs (soloud_iosdev_engine_objs for a device).
# Prints SKIPPED without the SDK, a runtime or a simulator (a device and its
# signing with --device).

. test/support/ios_simulator.sh
. test/support/ios_device.sh
. test/support/engine_sources.sh

ios_engine_test() {
    local name="$1"
    shift
    local args=()
    local device=0
    for arg in "$@"; do
        [ "$arg" == "--strict" ] && args+=(--strict)
        [ "$arg" == "--device" ] && device=1
    done
    if [ "$device" == "1" ]; then
        ios_engine_test_device "$name" ${args[@]+"${args[@]}"}
        return
    fi
    ios_sim_require || exit 0
    engine_sources apple
    local sdk
    sdk="$(xcrun -sdk iphonesimulator --show-sdk-path)"
    local cc="xcrun -sdk iphonesimulator clang -arch $IOS_SIM_ARCH -mios-simulator-version-min=$IOS_SIM_MIN"
    local cxx="xcrun -sdk iphonesimulator clang++ -arch $IOS_SIM_ARCH -mios-simulator-version-min=$IOS_SIM_MIN"
    engine_objects "${TMPDIR:-/tmp}/soloud_iossim_engine_objs/$IOS_SIM_ARCH" "$cc" "$cxx" -DNDEBUG
    local out="${TMPDIR:-/tmp}/${name}_iossim"
    ios_sim_cxx -std=c++17 -O1 -g -w -fobjc-arc \
        "${ENGINE_INCLUDES[@]}" "${ENGINE_DEFINES[@]}" -DNDEBUG \
        -o "$out" "test/ios/$name.mm" "${ENGINE_OBJECTS[@]}" \
        -framework Foundation -framework AVFoundation -framework AVFAudio -framework AudioToolbox \
        -framework CoreAudio -framework Accelerate -framework CoreFoundation
    trap 'ios_sim_release' EXIT
    ios_sim_acquire || exit 0
    echo "Simulator: $IOS_SIM_UDID ($(xcrun simctl list devices | grep "$IOS_SIM_UDID" | sed 's/ (.*//' | xargs))"
    ios_sim_run "$out" ${args[@]+"${args[@]}"}
}

# The same test, built for arm64 iOS and run on a connected device.
ios_engine_test_device() {
    local name="$1"
    shift
    ios_dev_require || exit 0
    engine_sources apple
    local cc="xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min=$IOS_DEV_MIN"
    local cxx="xcrun -sdk iphoneos clang++ -arch arm64 -miphoneos-version-min=$IOS_DEV_MIN"
    engine_objects "${TMPDIR:-/tmp}/soloud_iosdev_engine_objs/arm64" "$cc" "$cxx" -DNDEBUG
    local dir="${TMPDIR:-/tmp}/${name}_iosdev"
    rm -rf "$dir"
    mkdir -p "$dir"
    ios_dev_cc -fobjc-arc -O1 -g -w -c test/support/ios_device_host.m -o "$dir/ios_device_host.o"
    ios_dev_cxx -std=c++17 -O1 -g -w -fobjc-arc \
        "${ENGINE_INCLUDES[@]}" "${ENGINE_DEFINES[@]}" -DNDEBUG \
        -o "$dir/$name" "test/ios/$name.mm" "$dir/ios_device_host.o" "${ENGINE_OBJECTS[@]}" \
        "${IOS_DEV_HOST_LDFLAGS[@]}" \
        -framework Foundation -framework AVFoundation -framework AVFAudio -framework AudioToolbox \
        -framework CoreAudio -framework Accelerate -framework CoreFoundation
    trap 'ios_dev_uninstall' EXIT
    echo "Device: $IOS_DEV_NAME ($IOS_DEV_UDID)"
    ios_dev_run "$dir/$name" "$name" "$@"
}
