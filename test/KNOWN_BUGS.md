# Known bugs

Bugs found by the test suite that are not fixed yet. Each bug has an ID, and
that ID appears in the test that covers it. Run `grep -rn "<ID>" test` to
find the cases to re-enable once a bug is fixed.

How each kind of test marks a known bug:

- **Dart**: the case is marked `skip: 'bug <ID>: ...'`. Run it anyway with
  `flutter test --run-skipped <file>`.
- **Native**: a failing check prints `KNOWN BUG <ID> (...)` and does not fail
  the run. Pass `--strict` (or set `OSDEC_STRICT=1` for the OS decoder tests)
  to make these checks fail.

**When a bug is fixed:**

1. Remove the marker: delete the `skip:`, or turn the `KNOWN_BUG` check into
   a normal `CHECK`.
2. Check that the test passes, also with `--asan` where it applies.
3. Delete the bug's entry from this file.

Line numbers are approximate. IDs already used and retired: E1–E9, F1–F5,
O1–O3, S1–S9, K1–K2, P1–P12, P14, P15, P17, P19–P23, A1–A35, B1–B26, C1–C7,
H1–H2, J1–J18, L1, L2, L4, L5, L6, M1–M10.

## All platforms

| ID | Bug | Where | Test |
|---|---|---|---|
| P13 | `getPosition` of a sound started with `playScheduled` (or held back with `setDelaySamples`) counts the wait before its start: 0.2 s after a start scheduled 0.4 s ahead it returns 0.6 s. The position of its `handleIsNoMoreValid` event too, when it is stopped | `Soloud::mixVoicesLocked_internal()` advances `mStreamPosition` while `mDelaySamples` runs out | common/scheduled_playback_test |
| P16 | A seek in an Ogg Opus stream that resumes on the last page of the file plays up to one packet (20 ms) after its target, and as much of the padding that follows the end of the file | `pageStartGranule()` counts back from the granule of the page, but the one of the last page is where the audio ends, not where its last packet does (RFC 7845, 4.4): the page alone does not tell where it starts | common/opus_stream_decoder_test |
| P18 | A buffer or pull stream whose data runs out exactly where a read of the mixer ends stops with a click: its last frames are not faded to silence. Data that comes in Opus packets at 48 kHz (960 frames) ends there at one packet in eight. With `setPreservePitch` too, at any speed, unless it uses `PreservePitchMode.music`, which fades the end of what it gets itself | `applyGapFade()` (`soloud_core_looping.cpp`) fades the end of the data only in the read that comes up short; here that read is empty, and the frames before it were given whole by the read before | common/preserve_pitch_test (`starved`) |
| P24 | The clocked plays (`playClocked`, `play3dClocked`, `pushClockedFloat32`) do not follow the clock of the output device. When it runs faster than the system's, it uses up the room of two buffers that the first of them left, and from then on each sound starts with the next buffer, up to one buffer off its place. With the default buffer and 50 ppm that takes 15 to 30 minutes without a silence (a device that stops when idle starts again from the whole room); with the virtual sound card of a Windows 11 VM, some 20000 ppm faster, a second. When it runs slower, the sounds come later and later: at 50 ppm, 0.2 s in an hour | `Soloud::getClockedDelaySamplesLocked_internal()`: the anchor between the two clocks stays where the first play put it. What to follow, and how fast, is a choice to make: a late call may also come from the app | common/device_fill_test; `PlayClocked` of example/tests can fail in such a VM |

## Android

| ID | Bug | Where | Test |
|---|---|---|---|
| L3 | Android streaming of loud AC-3 in MP4 on Dolby's decoder (S22): PCM after seek differs from the sequential decode by ~0.03 (length, placement and quiet content are right) | the platform decoder: it adds ~6 dB and limits, and the limiter's state survives a flush and depends on what came long before; no exposed parameter turns it off | android/native_stream_decoder_android_test, android/native_stream_test (S22) |

## Linux

| ID | Bug | Where | Test |
|---|---|---|---|
| M12 | In a Flutter app on Linux with PipeWire, the process crashes (SIGSEGV) when a client of PipeWire's libjack is closed, also the one a failed `jack_client_open()` closes: with `LinuxAudioBackend.jack` already in `init()`, and with the ALSA device "JACK Audio Connection Kit" (the `jack` PCM of alsa-plugins) in `changeDevice()`. pipewire-jack stops its data loop with `pthread_cancel()`; glibc unwinds the thread with libgcc's `_Unwind_ForcedUnwind`, whose personality routine then calls the `_Unwind_*` functions that `libflutter_linux_gtk.so` exports (its own libunwind), and these read libgcc's context as theirs. A bare JACK client (open, activate, close) crashes the same way with `LD_PRELOAD=libflutter_linux_gtk.so`, and does not without it; `flutter test` does not load that library and is not affected. Not a plugin bug, so it may be fixed only upstream | `libflutter_linux_gtk.so` (Flutter 3.47.9) exporting `_Unwind_*`, with pipewire-jack 1.6.11; no plugin frame on the crashing thread | example/tests/tests/playback_devices (`PlaybackDevices`, Linux: the device is not opened) |

## Windows

| ID | Bug | Where | Test |
|---|---|---|---|
| M11 | Built with `/fsanitize=address`, the process crashes (read of address 0) on a thread of `dsound.dll` when the engine is up on DirectSound: miniaudio falls back to it while another client holds the default device in exclusive mode. The crash comes after `startAudioDevice()` with the device busy and before the recovery once it is free. The same build without ASan passes, and the crash happens with and without the fix of M10, so it may be an incompatibility of ASan with dsound rather than a plugin bug | a thread that `IDirectSoundBuffer::Play()` creates (`ma_device_data_loop__dsound`, miniaudio.h:26936); no plugin frame on the crashing thread | windows/wasapi_device_change_test (`-Asan -Strict`; without `-Strict` the case does not run under ASan) |
| M13 | With `enable_vst3`, the plugin does not link on Windows ARM64 with Visual Studio 2022: "unresolved external symbol `__std_find_trivial_2`" and others like it. The prebuilt VST3 library of the release was compiled with a newer compiler (build 36260, against the 35230 of 14.44), and its C++ library calls functions that the one of Visual Studio 2022 has only for x64, where the library links and passes the tests | `vst3-windows-arm64.zip` of flutter_soloud_prebuilds 1.1.0, built on the `windows-latest` runner: to be built with the compiler of Visual Studio 2022, in a new release | windows/vst3_host_test (`-Strict`; without it the test is skipped) |
