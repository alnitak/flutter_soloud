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
O1–O3, S1–S9, K1–K2, P1–P12, A1–A35, B1–B26, C1–C7, H1–H2, J1–J18, L1, L2,
L4, L5, L6, M1–M8.

## All platforms

| ID | Bug | Where | Test |
|---|---|---|---|
| P14 | An Ogg Opus pull stream fades in after a seek out of its buffer: the first ~50 ms are almost silent and the level is right after ~100 ms. Data that comes from the target on is not enough for the Opus decoder, which needs the 80 ms before it (RFC 7845, 4.6) | `OpusDecoderWrapper::timeToByteOffset()` and the estimate in `PullBufferStream::timeToEncodedByteOffsetLocked()` ask for the data at the target, and `resyncAfterSeek()` plays what is decoded first | common/pull_stream_early_seek_test |
| P15 | A pull stream of an ADPCM WAV (4-bit samples) plays from the start of the file after a seek out of its buffer, while its position is the target | `WavDecoderWrapper::timeToByteOffset()` counts 0 bytes per frame: the frames of ADPCM are in blocks (`blockAlign`) | common/wav_stream_decoder_test |

## Android

| ID | Bug | Where | Test |
|---|---|---|---|
| L3 | Android streaming of loud AC-3 in MP4 on Dolby's decoder (S22): PCM after seek differs from the sequential decode by ~0.03 (length, placement and quiet content are right) | the platform decoder: it adds ~6 dB and limits, and the limiter's state survives a flush and depends on what came long before; no exposed parameter turns it off | android/native_stream_decoder_android_test, android/native_stream_test (S22) |
