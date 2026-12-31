// Sounds that play backwards, with the real engine: the `reverse` and the
// negative `scale` of the plays, setReverse, and negative speeds. What is
// heard is checked on the mixer output: a level that rises from the beginning
// of a sound to its end falls when the sound plays backwards. The tests to the
// sample are native: reverse_test.cpp and reverse_stream_test.cpp.
@Tags(['device'])
library;

import 'package:flutter/foundation.dart' show kIsWeb;
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

const _length = Duration(seconds: 2);

/// Matches the exception of a sound that cannot play backwards, whose message
/// tells about [reason].
Matcher _refused([String reason = '']) => throwsA(
  isA<SoLoudNotImplementedException>().having(
    (e) => e.message,
    'message',
    contains(reason),
  ),
);

/// Whether the level of the output rises (1), falls (-1) or neither (0).
Future<int> _heard() async {
  final level = (await captureOutput()).channel(0);
  final change = level[level.length - 200] - level[200];
  return change > 1e-3
      ? 1
      : change < -1e-3
      ? -1
      : 0;
}

void main() {
  setUpEngineTests();
  final soloud = SoLoud.instance;

  /// A level that rises over [_length], loaded in memory.
  late AudioSource ramp;
  setUp(() async {
    ramp = await loadTestSound(
      signal: TestSignal.ramp,
      duration: _length,
      amplitude: 0.9,
    );
  });

  /// A stream of a level that rises over [_length].
  AudioSource stream({
    BufferingType type = BufferingType.preserved,
    bool ended = true,
  }) {
    final source = soloud.setBufferStream(
      bufferingType: type,
      bufferingTimeNeeds: 0.1,
      format: BufferType.f32le,
      sampleRate: 44100,
    );
    final samples = testSamples(
      signal: TestSignal.ramp,
      duration: _length,
      amplitude: 0.9,
    );
    soloud.addAudioDataStream(source, samples.buffer.asUint8List());
    if (ended) soloud.setDataIsEnded(source);
    return source;
  }

  group('play', () {
    for (final ring in [false, true]) {
      test(
        'every play starts a sound backwards from its end'
        '${ring ? ', with the render-ahead ring' : ''}',
        skip: ring && kIsWeb ? 'the render-ahead ring is native only' : null,
        () async {
          if (ring) {
            soloud.deinit();
            await soloud.init(renderAheadFrames: 4096);
            soloud.setGlobalVolume(0.1);
            ramp = await loadTestSound(
              signal: TestSignal.ramp,
              duration: _length,
            );
          }
          final bus = soloud.createMixingBus()..playOnEngine();
          final now = soloud.getEngineTime();
          const zero = Duration.zero;
          final handles = {
            'play': soloud.play(ramp, reverse: true),
            'playClocked': soloud.playClocked(ramp, zero, reverse: true),
            'playScheduled': soloud.playScheduled(ramp, now, reverse: true),
            'play3d': soloud.play3d(ramp, 0, 0, 0, reverse: true),
            'play3dClocked': soloud.play3dClocked(
              ramp,
              zero,
              0,
              0,
              0,
              reverse: true,
            ),
            'play3dScheduled': soloud.play3dScheduled(
              ramp,
              now,
              0,
              0,
              0,
              reverse: true,
            ),
            'Bus.play': bus.play(ramp, reverse: true),
            'Bus.playClocked': bus.playClocked(ramp, zero, reverse: true),
            'Bus.playScheduled': bus.playScheduled(ramp, now, reverse: true),
            'Bus.play3d': bus.play3d(ramp, 0, 0, 0, reverse: true),
            'Bus.play3dClocked': bus.play3dClocked(
              ramp,
              zero,
              0,
              0,
              0,
              reverse: true,
            ),
            'Bus.play3dScheduled': bus.play3dScheduled(
              ramp,
              now,
              0,
              0,
              0,
              reverse: true,
            ),
          };
          for (final MapEntry(key: name, value: h) in handles.entries) {
            expect(soloud.getReverse(h), isTrue, reason: name);
            expect(soloud.getRelativePlaySpeed(h), -1, reason: name);
            // Near the end, however late the test is.
            final at = soloud.getPosition(h);
            expect(at, greaterThan(_length ~/ 2), reason: name);
            expect(at, lessThanOrEqualTo(_length), reason: name);
            expect(
              await waitUntil(() => soloud.getPosition(h) < at),
              isTrue,
              reason: '$name: it stays at $at',
            );
          }
        },
      );
    }

    test('the sound is heard backwards', () async {
      final h = soloud.play(ramp);
      expect(await _heard(), 1);
      await soloud.stop(h);
      soloud.play(ramp, reverse: true);
      expect(await _heard(), -1);
    });

    test('a stream with all its data is heard backwards', () async {
      soloud.play(stream(), reverse: true);
      expect(await _heard(), -1);
    });

    test('a paused one waits at the end', () {
      final h = soloud.play(ramp, paused: true, reverse: true);
      expect(soloud.getPosition(h), _length);
      final looping = soloud.play(
        ramp,
        paused: true,
        reverse: true,
        looping: true,
        loopingStartAt: const Duration(milliseconds: 500),
        loopingEndAt: const Duration(milliseconds: 700),
      );
      expect(soloud.getPosition(looping), const Duration(milliseconds: 700));
    });

    test('the direction of reverse and of a negative scale', () {
      for (final (scale, reverse, speed) in [
        (-2.0, false, -2.0),
        (-2.0, true, -2.0),
        (2.0, true, -2.0),
        (0.0, true, -0.05),
        (0.01, true, -0.05),
        (-0.01, false, -0.05),
        (0.0, false, 0.05),
        (2.0, false, 2.0),
      ]) {
        final h = soloud.play(ramp, scale: scale, reverse: reverse);
        expect(
          soloud.getRelativePlaySpeed(h),
          closeTo(speed, 1e-6),
          reason: 'scale $scale, reverse $reverse',
        );
        expect(soloud.getReverse(h), speed < 0);
      }
    });
  });

  group('setReverse', () {
    test('turns a sound, which then ends at its beginning', () async {
      final h = soloud.play(ramp);
      const start = Duration(milliseconds: 400);
      expect(await waitUntil(() => soloud.getPosition(h) > start), isTrue);
      expect(soloud.getReverse(h), isFalse);
      soloud.setReverse(h, true);
      expect(soloud.getReverse(h), isTrue);
      expect(soloud.getRelativePlaySpeed(h), -1);
      final at = soloud.getPosition(h);
      expect(await waitUntil(() => soloud.getPosition(h) < at), isTrue);
      expect(await _heard(), -1);

      soloud.setReverse(h, false);
      expect(soloud.getReverse(h), isFalse);
      expect(await _heard(), 1);

      soloud.setReverse(h, true);
      expect(await waitUntil(() => !soloud.getIsValidVoiceHandle(h)), isTrue);
      expect(await waitUntil(() => ramp.handles.isEmpty), isTrue);
      // It is not there any more: nothing to turn.
      soloud.setReverse(h, true);
      expect(soloud.getReverse(h), isFalse);
    });

    test('keeps the speed, and negative speeds turn too', () {
      final h = soloud.play(ramp, scale: 1.5);
      soloud.setReverse(h, true);
      expect(soloud.getRelativePlaySpeed(h), -1.5);
      soloud.setRelativePlaySpeed(h, 0.5);
      expect(soloud.getReverse(h), isFalse);
      soloud.setRelativePlaySpeed(h, -0.5);
      expect(soloud.getReverse(h), isTrue);
      // 0 is the slowest speed in the direction the sound has.
      soloud.setRelativePlaySpeed(h, 0);
      expect(soloud.getRelativePlaySpeed(h), closeTo(-0.05, 1e-6));
      soloud
        ..setReverse(h, false)
        ..setRelativePlaySpeed(h, 0);
      expect(soloud.getRelativePlaySpeed(h), closeTo(0.05, 1e-6));
    });

    test('a loop goes on from the end of its region', () async {
      const from = Duration(milliseconds: 500);
      const to = Duration(milliseconds: 700);
      final h = soloud.play(
        ramp,
        reverse: true,
        looping: true,
        loopingStartAt: from,
        loopingEndAt: to,
      );
      // The position moves on by whole blocks.
      const slack = Duration(milliseconds: 50);
      var wraps = 0;
      var last = soloud.getPosition(h);
      expect(
        await waitUntil(() {
          final at = soloud.getPosition(h);
          expect(at, greaterThan(from - slack));
          expect(at, lessThan(to + slack));
          if (at > last + slack) wraps++;
          last = at;
          return wraps >= 3;
        }),
        isTrue,
        reason: '$wraps wraps',
      );
    });

    test('a fade and an oscillation between the two directions', () async {
      final h = soloud.play(ramp, looping: true);
      soloud.fadeRelativePlaySpeed(h, -1, const Duration(milliseconds: 200));
      final speeds = <double>[];
      expect(
        await waitUntil(() {
          speeds.add(soloud.getRelativePlaySpeed(h));
          return speeds.last == -1;
        }),
        isTrue,
        reason: '$speeds',
      );
      soloud.oscillateRelativePlaySpeed(
        h,
        1,
        -1,
        const Duration(milliseconds: 200),
      );
      expect(
        await waitUntil(() {
          speeds.add(soloud.getRelativePlaySpeed(h));
          return speeds.last > 0.5;
        }),
        isTrue,
        reason: '$speeds',
      );
      expect(
        speeds.map((s) => s.abs()),
        everyElement(inInclusiveRange(0.05 - 1e-6, 1 + 1e-6)),
      );
    });

    test('a stream that still receives data goes back over it', () async {
      final h = soloud.play(stream(ended: false));
      const start = Duration(milliseconds: 300);
      expect(await waitUntil(() => soloud.getPosition(h) > start), isTrue);
      soloud.setReverse(h, true);
      expect(await _heard(), -1);
      expect(await waitUntil(() => !soloud.getIsValidVoiceHandle(h)), isTrue);
    });
  });

  group('refused', () {
    test('the sounds that are not held decoded in memory', () async {
      final sounds = {
        'a waveform': await loadTestWaveform(),
        'a sound on disk': await loadTestSound(mode: LoadMode.disk),
        'a stream that does not keep its data': stream(
          type: BufferingType.released,
        ),
      };
      for (final MapEntry(key: name, value: sound) in sounds.entries) {
        final refused = _refused('LoadMode.memory');
        final now = soloud.getEngineTime();
        const zero = Duration.zero;
        for (final play in <SoundHandle Function()>[
          () => soloud.play(sound, reverse: true),
          () => soloud.play(sound, scale: -1),
          () => soloud.playClocked(sound, zero, reverse: true),
          () => soloud.playScheduled(sound, now, reverse: true),
          () => soloud.play3d(sound, 0, 0, 0, reverse: true),
          () => soloud.play3dClocked(sound, zero, 0, 0, 0, reverse: true),
          () => soloud.play3dScheduled(sound, now, 0, 0, 0, reverse: true),
        ]) {
          expect(play, refused, reason: name);
        }
        expect(sound.handles, isEmpty, reason: name);

        final h = soloud.play(sound, scale: 1.5);
        const time = Duration(milliseconds: 50);
        for (final turn in [
          () => soloud.setReverse(h, true),
          () => soloud.setRelativePlaySpeed(h, -1),
          () => soloud.fadeRelativePlaySpeed(h, -1, time),
          () => soloud.fadeRelativePlaySpeed(h, -1, zero),
          () => soloud.oscillateRelativePlaySpeed(h, 1, -1, time),
        ]) {
          expect(turn, refused, reason: name);
        }
        // It goes on as it was.
        soloud.setReverse(h, false);
        expect(soloud.getRelativePlaySpeed(h), 1.5, reason: name);
        expect(soloud.getIsValidVoiceHandle(h), isTrue, reason: name);
      }
    });

    test('a stream without its end cannot start from it', () {
      final source = stream(ended: false);
      expect(
        () => soloud.play(source, reverse: true),
        _refused('setDataIsEnded'),
      );
      soloud.setDataIsEnded(source);
      expect(soloud.getReverse(soloud.play(source, reverse: true)), isTrue);
    });

    test('a sound that repeats', () {
      const every = Duration(milliseconds: 500);
      final now = soloud.getEngineTime();
      for (final play in <SoundHandle Function()>[
        () =>
            soloud.playScheduled(ramp, now, reverse: true, repeatEvery: every),
        () => soloud.playClocked(
          ramp,
          Duration.zero,
          scale: -1,
          repeatEvery: every,
        ),
      ]) {
        expect(play, _refused('repeatEvery'));
      }
      final h = soloud.playScheduled(ramp, now, repeatEvery: every);
      expect(() => soloud.setReverse(h, true), _refused('repeatEvery'));
    });

    test('a sound that keeps its pitch, and the other way round', () {
      const speech = PreservePitchMode.speech;
      expect(
        () => soloud.play(ramp, reverse: true, preservePitch: speech),
        _refused('preservePitch'),
      );
      final keeps = soloud.play(ramp, preservePitch: speech);
      expect(() => soloud.setReverse(keeps, true), _refused('PreservePitch'));
      expect(soloud.getPreservePitch(keeps), isTrue);

      final h = soloud.play(ramp, reverse: true);
      expect(() => soloud.setPreservePitch(h, speech), _refused('pitch'));
      expect(soloud.getPreservePitch(h), isFalse);
      // It keeps none: nothing to turn off.
      soloud
        ..setPreservePitch(h, null)
        ..setReverse(h, false)
        ..setPreservePitch(h, speech);
      expect(soloud.getPreservePitch(h), isTrue);
    });

    test('in a group, the others turn', () async {
      final wave = soloud.play(await loadTestWaveform());
      final h = soloud.play(ramp);
      final group = soloud.createVoiceGroup();
      soloud.addVoicesToGroup(group, [wave, h]);
      expect(() => soloud.setReverse(group, true), _refused());
      expect(soloud.getReverse(h), isTrue);
      expect(soloud.getReverse(wave), isFalse);
      soloud.destroyVoiceGroup(group);
    });
  });
}
