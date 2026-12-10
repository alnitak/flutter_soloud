#!/bin/bash
# Helpers for running a test/ios engine test on a connected iPhone or iPad
# instead of the simulator (ios_engine_test --device, see
# test/support/ios_engine_test.sh). Source it, don't run it.
#
#   . test/support/ios_device.sh
#   ios_dev_require || exit 0          # picks the device and the signing; prints SKIPPED and returns 1 if one is missing
#   ios_dev_cxx -o "$OUT" sources...   # xcrun -sdk iphoneos clang++ -arch arm64 ...
#   ios_dev_run "$OUT" <name> args...  # wraps it in a signed app, installs it, runs it with its output here, uninstalls it
#
# iOS runs only signed apps, and kills an app that does not finish launching
# within about 20 s, so the test is linked with test/support/ios_device_host.m
# as its entry point (IOS_DEV_HOST_LDFLAGS), which runs UIKit and calls the
# test's main() once the app is up. devicectl does not exit with the app's
# status: ios_dev_run reads the exit code devicectl prints and the test's
# summary line ("All ... checks passed.").
#
# Env:
#   IOS_DEVICE_UDID     the device (default: the first paired physical iPhone
#                       or iPad that `xcrun devicectl list devices` shows).
#   IOS_DEVICE_PROFILE  a development provisioning profile (.mobileprovision)
#                       that includes the device (default: the first installed
#                       one, not expired, with a wildcard app ID such as
#                       "TEAM.*", whose certificate is in the keychain; Xcode
#                       makes one, "iOS Team Provisioning Profile: *", for a
#                       team with automatic signing).
#   IOS_DEV_MIN         minimum iOS version (default 15.0).
#   IOS_DEV_TIMEOUT     seconds the test may run (default 600).
# The app's bundle ID is com.example.soloudtest.<name> (with a wildcard
# profile; else the profile's own app ID).

IOS_DEV_MIN="${IOS_DEV_MIN:-15.0}"
IOS_DEV_TIMEOUT="${IOS_DEV_TIMEOUT:-600}"
IOS_DEV_HOST_LDFLAGS=(-Wl,-e,_soloud_ios_device_host_main -framework UIKit)

# Picks the device (IOS_DEV_UDID, IOS_DEV_NAME) and the signing
# (IOS_DEV_PROFILE, IOS_DEV_IDENTITY, IOS_DEV_APP_ID_PREFIX, IOS_DEV_TEAM,
# IOS_DEV_APP_ID: empty for a wildcard profile).
ios_dev_require() {
    if [ "$(uname -s)" != "Darwin" ]; then
        echo "SKIPPED: an iOS device needs macOS"
        return 1
    fi
    if ! xcrun -sdk iphoneos --show-sdk-path > /dev/null 2>&1; then
        echo "SKIPPED: no iphoneos SDK (install Xcode)"
        return 1
    fi
    if ! xcrun devicectl --version > /dev/null 2>&1; then
        echo "SKIPPED: no devicectl (Xcode 15 or later)"
        return 1
    fi
    local tmp
    tmp="$(mktemp -d "${TMPDIR:-/tmp}/soloud_iosdev_XXXXXX")"
    if ! xcrun devicectl list devices --json-output "$tmp/devices.json" > /dev/null 2>&1; then
        echo "SKIPPED: devicectl cannot list the devices"
        rm -rf "$tmp"
        return 1
    fi
    local device
    device="$(python3 -I - "$tmp/devices.json" "${IOS_DEVICE_UDID:-}" <<'EOF'
import json, sys
wanted = sys.argv[2]
for d in json.load(open(sys.argv[1]))["result"]["devices"]:
    hw, conn, props = d.get("hardwareProperties", {}), d.get("connectionProperties", {}), d.get("deviceProperties", {})
    if hw.get("reality") != "physical" or hw.get("platform") != "iOS":
        continue
    if wanted and hw.get("udid") != wanted:
        continue
    if conn.get("pairingState") != "paired":
        continue
    print("%s\t%s\t%s" % (hw.get("udid"), props.get("name", ""), props.get("developerModeStatus", "")))
    break
EOF
)"
    if [ -z "$device" ]; then
        echo "SKIPPED: no paired iPhone or iPad${IOS_DEVICE_UDID:+ with UDID $IOS_DEVICE_UDID} (connect one and trust this Mac)"
        rm -rf "$tmp"
        return 1
    fi
    IOS_DEV_UDID="$(printf '%s' "$device" | cut -f1)"
    IOS_DEV_NAME="$(printf '%s' "$device" | cut -f2)"
    if [ "$(printf '%s' "$device" | cut -f3)" == "disabled" ]; then
        echo "SKIPPED: Developer Mode is off on $IOS_DEV_NAME (Settings > Privacy & Security)"
        rm -rf "$tmp"
        return 1
    fi

    # Decode the candidate profiles, then let Python pick one.
    local profiles=() f i=0
    if [ -n "${IOS_DEVICE_PROFILE:-}" ]; then
        profiles=("$IOS_DEVICE_PROFILE")
    else
        for f in "$HOME/Library/Developer/Xcode/UserData/Provisioning Profiles"/*.mobileprovision \
                 "$HOME/Library/MobileDevice/Provisioning Profiles"/*.mobileprovision; do
            [ -f "$f" ] && profiles+=("$f")
        done
    fi
    local decoded=()
    for f in ${profiles[@]+"${profiles[@]}"}; do
        i=$((i + 1))
        if security cms -D -i "$f" > "$tmp/$i.plist" 2> /dev/null; then
            decoded+=("$f" "$tmp/$i.plist")
        fi
    done
    local identities
    identities="$(security find-identity -v -p codesigning 2> /dev/null | grep -E -o '[0-9A-F]{40}' | tr '\n' ' ')"
    local signing
    signing="$(python3 -I - "$IOS_DEV_UDID" "${IOS_DEVICE_PROFILE:+explicit}" "$identities" \
        ${decoded[@]+"${decoded[@]}"} <<'EOF'
import datetime, hashlib, plistlib, sys
udid, explicit, identities = sys.argv[1], sys.argv[2] == "explicit", set(sys.argv[3].split())
args = sys.argv[4:]
now = datetime.datetime.now(datetime.timezone.utc)
for path, plist in zip(args[0::2], args[1::2]):
    p = plistlib.load(open(plist, "rb"))
    expires = p.get("ExpirationDate")
    if expires is not None and expires.replace(tzinfo=datetime.timezone.utc) < now:
        continue
    if udid not in p.get("ProvisionedDevices", []) and not p.get("ProvisionsAllDevices"):
        continue
    ent = p.get("Entitlements", {})
    if not ent.get("get-task-allow"):
        continue
    prefix = p.get("ApplicationIdentifierPrefix", [""])[0]
    app_id = ent.get("application-identifier", "")
    wildcard = app_id == prefix + ".*"
    if not wildcard and not explicit:
        continue
    certs = [hashlib.sha1(c).hexdigest().upper() for c in p.get("DeveloperCertificates", [])]
    identity = next((c for c in certs if c in identities), None)
    if identity is None:
        continue
    team = ent.get("com.apple.developer.team-identifier", p.get("TeamIdentifier", [""])[0])
    print("\t".join([path, identity, prefix, team, "" if wildcard else app_id[len(prefix) + 1:]]))
    break
EOF
)"
    rm -rf "$tmp"
    if [ -z "$signing" ]; then
        echo "SKIPPED: no development provisioning profile for $IOS_DEV_NAME with its certificate in the keychain" \
             "(set IOS_DEVICE_PROFILE, or build any app for the device in Xcode with automatic signing)"
        return 1
    fi
    IOS_DEV_PROFILE="$(printf '%s' "$signing" | cut -f1)"
    IOS_DEV_IDENTITY="$(printf '%s' "$signing" | cut -f2)"
    IOS_DEV_APP_ID_PREFIX="$(printf '%s' "$signing" | cut -f3)"
    IOS_DEV_TEAM="$(printf '%s' "$signing" | cut -f4)"
    IOS_DEV_APP_ID="$(printf '%s' "$signing" | cut -f5)"
    return 0
}

ios_dev_cxx() {
    xcrun -sdk iphoneos clang++ -arch arm64 -miphoneos-version-min="$IOS_DEV_MIN" "$@"
}

ios_dev_cc() {
    xcrun -sdk iphoneos clang -arch arm64 -miphoneos-version-min="$IOS_DEV_MIN" "$@"
}

IOS_DEV_INSTALLED_BUNDLE_ID=""

# ios_dev_run <executable> <name> [args...]
ios_dev_run() {
    local exe="$1" name="$2"
    shift 2
    local bundle_id="${IOS_DEV_APP_ID:-com.example.soloudtest.$(printf '%s' "$name" | tr '_' '-')}"
    local app
    app="$(dirname "$exe")/$name.app"
    rm -rf "$app"
    mkdir -p "$app"
    cp "$exe" "$app/$name"
    cp "$IOS_DEV_PROFILE" "$app/embedded.mobileprovision"
    cat > "$app/Info.plist" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleIdentifier</key><string>$bundle_id</string>
    <key>CFBundleExecutable</key><string>$name</string>
    <key>CFBundleName</key><string>soloud test</string>
    <key>CFBundlePackageType</key><string>APPL</string>
    <key>CFBundleVersion</key><string>1</string>
    <key>CFBundleShortVersionString</key><string>1.0</string>
    <key>CFBundleInfoDictionaryVersion</key><string>6.0</string>
    <key>CFBundleSupportedPlatforms</key><array><string>iPhoneOS</string></array>
    <key>MinimumOSVersion</key><string>$IOS_DEV_MIN</string>
    <key>UIDeviceFamily</key><array><integer>1</integer><integer>2</integer></array>
    <key>LSRequiresIPhoneOS</key><true/>
    <key>UIApplicationSceneManifest</key>
    <dict><key>UIApplicationSupportsMultipleScenes</key><false/></dict>
</dict>
</plist>
EOF
    local entitlements
    entitlements="$(dirname "$exe")/$name.entitlements"
    cat > "$entitlements" <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>application-identifier</key><string>$IOS_DEV_APP_ID_PREFIX.$bundle_id</string>
    <key>com.apple.developer.team-identifier</key><string>$IOS_DEV_TEAM</string>
    <key>get-task-allow</key><true/>
</dict>
</plist>
EOF
    if ! codesign -f -s "$IOS_DEV_IDENTITY" --entitlements "$entitlements" "$app" > "$app.log" 2>&1; then
        echo "FAIL: codesign"
        cat "$app.log"
        return 1
    fi
    if ! xcrun devicectl device install app --device "$IOS_DEV_UDID" "$app" > "$app.log" 2>&1; then
        echo "FAIL: installing the test app on $IOS_DEV_NAME"
        cat "$app.log"
        return 1
    fi
    IOS_DEV_INSTALLED_BUNDLE_ID="$bundle_id"
    local out="$app.out"
    # The device must be unlocked for the launch.
    xcrun devicectl device process launch --device "$IOS_DEV_UDID" --console --terminate-existing \
        --timeout "$IOS_DEV_TIMEOUT" "$bundle_id" -- "$@" 2>&1 | tee "$out"
    ios_dev_uninstall
    # devicectl reports "The app terminated with the exit code N." (or a
    # signal); trust a non-zero code, and the summary line either way.
    if grep -qE 'exit code [1-9]' "$out"; then
        return 1
    fi
    grep -qE '^All .* checks passed\.' "$out"
}

# Removes the test app ios_dev_run installed, if it is still there.
ios_dev_uninstall() {
    [ -n "$IOS_DEV_INSTALLED_BUNDLE_ID" ] || return 0
    xcrun devicectl device uninstall app --device "$IOS_DEV_UDID" "$IOS_DEV_INSTALLED_BUNDLE_ID" > /dev/null 2>&1 || true
    IOS_DEV_INSTALLED_BUNDLE_ID=""
}
