// The gain of the compressor, measured on the output of the engine: the makeup
// gain and the gain reduction must be the decibels that were asked.
//
// compressor_test.cpp checks the filter to the sample, but builds it apart.
// This goes through the library of the plugin, with the compiler options of
// hook/build.dart: with /fp:fast the gain moved in steps of 6 dB on Windows on
// ARM.
@Tags(['device'])
library;

import 'dart:math' as math;

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

void main() {
  setUpEngineTests();
  final soloud = SoLoud.instance;

  test('the gain is the one that was asked', () async {
    // -20 dB, once a sound in the center has lost its 3 dB in each channel.
    final sound = await loadTestSound(
      signal: TestSignal.dc,
      amplitude: 0.1 * math.sqrt2,
    );
    soloud.play(sound, looping: true);
    final compressor = soloud.filters.compressorFilter
      ..activate()
      ..kneeWidth.value = 0
      ..attackTime.value = 1
      ..releaseTime.value = 10;

    Future<double> level({
      double threshold = 0,
      double ratio = 1,
      double makeup = 0,
    }) async {
      compressor
        ..threshold.value = threshold
        ..ratio.value = ratio
        ..makeupGain.value = makeup;
      // Time for the envelope to settle.
      final out = await captureOutput(frames: 2048, skipFrames: 8192);
      return out.rms(0);
    }

    final plain = await level();
    expect(plain, greaterThan(0));
    for (final (threshold, ratio, makeup, expected) in [
      (0.0, 1.0, 3.0, 3.0),
      (0.0, 1.0, -4.5, -4.5),
      (0.0, 1.0, 8.0, 8.0),
      (-40.0, 4.0, 0.0, -15.0),
      (-30.0, 2.0, 0.0, -5.0),
      (-23.0, 1.5, 0.0, -1.0),
      (-40.0, 4.0, 10.0, -5.0),
    ]) {
      final out = await level(
        threshold: threshold,
        ratio: ratio,
        makeup: makeup,
      );
      expect(
        20 * math.log(out / plain) / math.ln10,
        closeTo(expected, 0.1),
        reason: 'threshold $threshold, ratio $ratio, makeup gain $makeup',
      );
    }
  });
}
