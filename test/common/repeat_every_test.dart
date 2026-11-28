// The `repeatEvery` argument of playClocked, playScheduled and their 3D
// versions, with the real engine: one voice that starts the sound again at
// a fixed period, to the sample, until it is stopped. Checked on the mixer
// output, so a pass that is late by a frame fails.
@Tags(['device'])
library;

import 'dart:typed_data';

import 'package:flutter/foundation.dart' show kIsWeb;
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

/// The engine rate, which the generated sounds share.
const _sampleRate = 44100;

/// The frames at which a burst starts in [data]: a sample that is not
/// silent after at least [gap] silent ones.
List<int> _onsets(Float32List data, {int gap = 300}) {
  final found = <int>[];
  var quiet = gap;
  for (var i = 0; i < data.length; i++) {
    if (data[i].abs() > 1e-3) {
      if (quiet >= gap) found.add(i);
      quiet = 0;
    } else {
      quiet++;
    }
  }
  return found;
}

/// Expects [onsets] to be [periodFrames] apart, to the frame.
void _expectCadence(List<int> onsets, int periodFrames, {int atLeast = 8}) {
  expect(onsets.length, greaterThanOrEqualTo(atLeast), reason: '$onsets');
  for (var i = 1; i < onsets.length; i++) {
    expect(
      onsets[i] - onsets[i - 1],
      closeTo(periodFrames, 1),
      reason: 'pass $i of $onsets',
    );
  }
}

void main() {
  setUpEngineTests(globalVolume: 0.05);
  final soloud = SoLoud.instance;

  /// A 2 ms burst, loaded in memory.
  late AudioSource click;
  setUp(() async {
    click = await loadTestSound(
      duration: const Duration(milliseconds: 2),
      frequency: 4000,
    );
    // Keeps the device mixing, so the engine clock advances.
    final keepAlive = await loadTestWaveform();
    soloud.play(keepAlive, volume: 0);
    await Future<void>.delayed(const Duration(milliseconds: 100));
  });

  /// The engine time a little ahead, for a first pass still to come.
  Duration soon() => soloud.getEngineTime() + const Duration(milliseconds: 150);

  group('cadence', () {
    // 50 ms is 2205 frames.
    const every = Duration(milliseconds: 50);
    const frames = 2205;

    test('playScheduled starts a pass every period, to the sample', () async {
      final h = soloud.playScheduled(click, soon(), repeatEvery: every);
      final out = await captureOutput(frames: _sampleRate, skipFrames: 0);
      _expectCadence(_onsets(out.channel(0)), frames);
      // It is one voice, and it does not end by itself.
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      expect(click.handles, {h});
    });

    test('playClocked starts a pass every period, to the sample', () async {
      final h = soloud.playClocked(click, Duration.zero, repeatEvery: every);
      final out = await captureOutput(frames: _sampleRate, skipFrames: 0);
      _expectCadence(_onsets(out.channel(0)), frames);
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
    });

    test('the 3D plays start a pass every period, to the sample', () async {
      final scheduled = soloud.play3dScheduled(
        click,
        soon(),
        0,
        0,
        0,
        repeatEvery: every,
      );
      var out = await captureOutput(frames: _sampleRate, skipFrames: 0);
      _expectCadence(_onsets(out.channel(0)), frames);
      await soloud.stop(scheduled);

      final clocked = soloud.play3dClocked(
        click,
        Duration.zero,
        0,
        0,
        0,
        repeatEvery: every,
      );
      out = await captureOutput(frames: _sampleRate);
      _expectCadence(_onsets(out.channel(0)), frames, atLeast: 2);
      expect(soloud.getIsValidVoiceHandle(clocked), isTrue);
    });

    test('a bus repeats too', () async {
      final bus = soloud.createMixingBus()..playOnEngine();
      final h = bus.playScheduled(click, soon(), repeatEvery: every);
      final out = await captureOutput(frames: _sampleRate, skipFrames: 0);
      _expectCadence(_onsets(out.channel(0)), frames);
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
    });

    test('a preserved buffer stream with all its data repeats', () async {
      // What the web loads a sound in memory as.
      final stream = soloud.setBufferStream(
        sampleRate: _sampleRate,
        format: BufferType.f32le,
      );
      final burst = testSamples(
        duration: const Duration(milliseconds: 2),
        frequency: 4000,
      );
      soloud
        ..addAudioDataStream(stream, burst.buffer.asUint8List())
        ..setDataIsEnded(stream);
      final h = soloud.playScheduled(stream, soon(), repeatEvery: every);
      final out = await captureOutput(frames: _sampleRate, skipFrames: 0);
      _expectCadence(_onsets(out.channel(0)), frames);
      expect(soloud.getIsValidVoiceHandle(h), isTrue);

      // No further pass, and the voice ends by itself.
      soloud.stopRepeating(h);
      expect(
        await waitUntil(() => !soloud.getIsValidVoiceHandle(h)),
        isTrue,
        reason: 'the repetition went on',
      );
    });

    test('the play speed given with the call keeps the period', () async {
      // Twice the speed halves the burst, not the time between two passes.
      soloud.playScheduled(click, soon(), scale: 2, repeatEvery: every);
      final out = await captureOutput(frames: _sampleRate, skipFrames: 0);
      _expectCadence(_onsets(out.channel(0)), frames);
    });
  });

  test('a pass does not cut the one before it', () async {
    // 100 ms of tone every 25 ms: four passes sound at once, in phase
    // (25 ms is a whole number of cycles at 400 Hz), so four times one.
    final tone = await loadTestSound(
      duration: const Duration(milliseconds: 100),
      frequency: 400,
      amplitude: 0.1,
    );
    final single = soloud.playScheduled(
      tone,
      soon(),
      repeatEvery: const Duration(milliseconds: 100),
    );
    await Future<void>.delayed(const Duration(milliseconds: 500));
    final one = (await captureOutput()).rms(0);
    await soloud.stop(single);
    await Future<void>.delayed(const Duration(milliseconds: 200));

    soloud.playScheduled(
      tone,
      soon(),
      repeatEvery: const Duration(milliseconds: 25),
    );
    await Future<void>.delayed(const Duration(milliseconds: 500));
    final four = (await captureOutput()).rms(0);
    expect(one, greaterThan(1e-4));
    expect(four / one, closeTo(4, 0.2));
  });

  group('ending', () {
    test('stop ends every pass', () async {
      final h = soloud.playScheduled(
        click,
        Duration.zero,
        repeatEvery: const Duration(milliseconds: 20),
      );
      await Future<void>.delayed(const Duration(milliseconds: 300));
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      await soloud.stop(h);
      expect(soloud.getIsValidVoiceHandle(h), isFalse);
      expect(
        await waitUntil(() => click.handles.isEmpty),
        isTrue,
        reason: 'the handle is still tracked',
      );
      final out = await captureOutput();
      expect(out.peak(0), lessThan(1e-4));
    });

    test('stopRepeating lets the passes that sound finish', () async {
      // Half a second of tone every 200 ms.
      final tone = await loadTestSound(
        duration: const Duration(milliseconds: 500),
        frequency: 400,
        amplitude: 0.1,
      );
      final h = soloud.playScheduled(
        tone,
        Duration.zero,
        repeatEvery: const Duration(milliseconds: 200),
      );
      await Future<void>.delayed(const Duration(milliseconds: 450));
      final stopped = soloud.getEngineTime();
      soloud.stopRepeating(h);
      // The passes that sound are not cut...
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      expect(
        (await captureOutput(frames: 4096, skipFrames: 0)).peak(0),
        greaterThan(1e-3),
      );
      // ...and the voice ends with the last of them, by itself: within the
      // length of the sound, plus what was already mixed.
      expect(
        await waitUntil(
          () => !soloud.getIsValidVoiceHandle(h),
          timeout: const Duration(seconds: 2),
        ),
        isTrue,
        reason: 'the repetition went on',
      );
      expect(
        soloud.getEngineTime() - stopped,
        lessThan(const Duration(milliseconds: 900)),
      );
      expect(await waitUntil(() => tone.handles.isEmpty), isTrue);
      // Again, and on a voice that does not repeat: nothing happens.
      soloud.stopRepeating(h);
      final plain = soloud.play(tone, looping: true);
      soloud.stopRepeating(plain);
      await Future<void>.delayed(const Duration(milliseconds: 700));
      expect(soloud.getIsValidVoiceHandle(plain), isTrue);
    });

    test('a duration stops the repetition', () async {
      final at = soon();
      final h = soloud.playScheduled(
        click,
        at,
        duration: const Duration(milliseconds: 300),
        repeatEvery: const Duration(milliseconds: 20),
      );
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      expect(
        await waitUntil(
          () => !soloud.getIsValidVoiceHandle(h),
          timeout: const Duration(seconds: 2),
        ),
        isTrue,
        reason: 'the repetition outlived its duration',
      );
      expect(
        soloud.getEngineTime(),
        greaterThanOrEqualTo(at + const Duration(milliseconds: 300)),
      );
    });

    test('pausing holds the whole repetition', () async {
      final h = soloud.playScheduled(
        click,
        Duration.zero,
        repeatEvery: const Duration(milliseconds: 20),
      );
      await Future<void>.delayed(const Duration(milliseconds: 200));
      soloud.setPause(h, true);
      await Future<void>.delayed(const Duration(milliseconds: 200));
      expect((await captureOutput()).peak(0), lessThan(1e-4));
      soloud.setPause(h, false);
      await Future<void>.delayed(const Duration(milliseconds: 200));
      expect((await captureOutput()).peak(0), greaterThan(1e-3));
    });
  });

  group('what cannot repeat', () {
    const every = Duration(milliseconds: 50);

    test('a period that is not positive', () {
      for (final bad in [Duration.zero, const Duration(milliseconds: -5)]) {
        expect(
          () => soloud.playScheduled(click, Duration.zero, repeatEvery: bad),
          throwsArgumentError,
        );
        expect(
          () => soloud.playClocked(click, Duration.zero, repeatEvery: bad),
          throwsArgumentError,
        );
        expect(
          () => soloud.play3dScheduled(
            click,
            Duration.zero,
            0,
            0,
            0,
            repeatEvery: bad,
          ),
          throwsArgumentError,
        );
        expect(
          () => soloud.play3dClocked(
            click,
            Duration.zero,
            0,
            0,
            0,
            repeatEvery: bad,
          ),
          throwsArgumentError,
        );
      }
      expect(click.handles, isEmpty);
    });

    test('a looping sound', () {
      expect(
        () => soloud.playScheduled(
          click,
          Duration.zero,
          looping: true,
          repeatEvery: every,
        ),
        throwsArgumentError,
      );
      expect(
        () => soloud.play3dClocked(
          click,
          Duration.zero,
          0,
          0,
          0,
          looping: true,
          repeatEvery: every,
        ),
        throwsArgumentError,
      );
      expect(click.handles, isEmpty);
    });

    test('a sound that is not held decoded in memory', () async {
      final burst = testSamples(
        duration: const Duration(milliseconds: 2),
      ).buffer.asUint8List();
      // A buffer stream that may still receive data, and one that drops
      // what it has played.
      final open = soloud.setBufferStream(
        sampleRate: _sampleRate,
        format: BufferType.f32le,
        bufferingTimeNeeds: 0,
      );
      soloud.addAudioDataStream(open, burst);
      final released = soloud.setBufferStream(
        sampleRate: _sampleRate,
        format: BufferType.f32le,
        bufferingType: BufferingType.released,
      );
      soloud
        ..addAudioDataStream(released, burst)
        ..setDataIsEnded(released);
      final sounds = [
        await loadTestWaveform(),
        open,
        released,
        // The web holds every loaded sound in memory.
        if (!kIsWeb) await loadTestSound(mode: LoadMode.disk),
      ];
      for (final sound in sounds) {
        expect(
          () => soloud.playScheduled(sound, Duration.zero, repeatEvery: every),
          throwsA(isA<SoLoudNotImplementedException>()),
        );
        expect(
          () => soloud.playClocked(sound, Duration.zero, repeatEvery: every),
          throwsA(isA<SoLoudNotImplementedException>()),
        );
        expect(
          () => soloud.play3dScheduled(
            sound,
            Duration.zero,
            0,
            0,
            0,
            repeatEvery: every,
          ),
          throwsA(isA<SoLoudNotImplementedException>()),
        );
        expect(sound.handles, isEmpty);
      }
    });

    test('a period the sound cannot keep', () async {
      // Shorter than one frame.
      expect(
        () => soloud.playScheduled(
          click,
          Duration.zero,
          repeatEvery: const Duration(microseconds: 1),
        ),
        throwsA(isA<SoLoudInvalidParameterException>()),
      );
      // One second every millisecond: a thousand passes at once.
      final long = await loadTestSound();
      expect(
        () => soloud.playClocked(
          long,
          Duration.zero,
          repeatEvery: const Duration(milliseconds: 1),
        ),
        throwsA(isA<SoLoudInvalidParameterException>()),
      );
      // 256 passes at once is the most: one second every 1/256 s.
      final h = soloud.playScheduled(
        long,
        Duration.zero,
        volume: 0,
        repeatEvery: const Duration(microseconds: 3907),
      );
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      expect(click.handles, isEmpty);
      expect(long.handles, {h});
    });
  });
}
