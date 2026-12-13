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
O1–O3, S1–S9, K1–K2, P1–P12, P14, P15, A1–A35, B1–B26, C1–C7, H1–H2, J1–J18,
L1, L2, L4, L5, L6, M1–M9.

## All platforms

| ID | Bug | Where | Test |
|---|---|---|---|
| P13 | `getPosition` of a sound started with `playScheduled` (or held back with `setDelaySamples`) counts the wait before its start: 0.2 s after a start scheduled 0.4 s ahead it returns 0.6 s. The position of its `handleIsNoMoreValid` event too, when it is stopped | `Soloud::mixVoicesLocked_internal()` advances `mStreamPosition` while `mDelaySamples` runs out | common/scheduled_playback_test |
| P16 | A seek in an Ogg Opus stream that resumes on the last page of the file plays up to one packet (20 ms) after its target, and as much of the padding that follows the end of the file | `pageStartGranule()` counts back from the granule of the page, but the one of the last page is where the audio ends, not where its last packet does (RFC 7845, 4.4): the page alone does not tell where it starts | common/opus_stream_decoder_test |

## Android

| ID | Bug | Where | Test |
|---|---|---|---|
| L3 | Android streaming of loud AC-3 in MP4 on Dolby's decoder (S22): PCM after seek differs from the sequential decode by ~0.03 (length, placement and quiet content are right) | the platform decoder: it adds ~6 dB and limits, and the limiter's state survives a flush and depends on what came long before; no exposed parameter turns it off | android/native_stream_decoder_android_test, android/native_stream_test (S22) |

## Windows

| ID | Bug | Where | Test |
|---|---|---|---|
| M10 | After another client held the default device in exclusive mode and let it go (the engine is started and plays, `startAudioDevice()` returns `noError`), `dispose()` stops a device that miniaudio does not see as started: a build without `NDEBUG` aborts on `MA_ASSERT(ma_device_get_state(pDevice) == ma_device_state_started)`, and the plugin's release build stops it anyway. Happens with and without the fix of M9, which hid it: the case could not enumerate the endpoints after the previous case's `dispose()` | `soloud_miniaudio_deinit()` -> `ma_device_stop()` (miniaudio.h:44553). Just before `dispose()`, `getAudioDeviceState()` says started; what moves the state is not known yet | windows/wasapi_device_change_test (`--strict`) |
