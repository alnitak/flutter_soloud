// Sounds moved by a finger as a record, with the real engine: scratchBegin,
// scratchTo and scratchEnd. Where the sound is, and what is heard, follow a
// finger that the tests move in real time. How exactly, to the sample, is for
// the native tests: scratch_test.cpp.
@Tags(['device'])
library;

import 'package:flutter/foundation.dart' show kIsWeb;
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

const _length = Duration(seconds: 4);
const _zero = Duration.zero;

/// Matches the exception of a sound that cannot be scratched, whose message
/// tells about [reason].
Matcher _refused([String reason = '']) => throwsA(
  isA<SoLoudNotImplementedException>().having(
    (e) => e.message,
    'message',
    contains(reason),
  ),
);

/// A finger on a sound, that says where it is about 100 times a second.
class _Finger {
  _Finger(this.handle, {this.timed = true})
    : start = SoLoud.instance.scratchBegin(handle);

  final SoundHandle handle;

  /// Whether it says when it was there.
  final bool timed;

  /// Where it landed.
  final Duration start;

  /// How far it has moved the sound since.
  Duration moved = _zero;

  Duration get position => start + moved;

  static final _clock = Stopwatch()..start();

  /// Moves at [speed] for [time].
  Future<void> move(double speed, Duration time) async {
    final from = moved;
    final began = _clock.elapsed;
    var now = began;
    while (now - began < time) {
      await Future<void>.delayed(const Duration(milliseconds: 10));
      now = _clock.elapsed;
      moved = from + (now - began) * speed;
      SoLoud.instance.scratchTo(
        handle,
        position,
        timeStamp: timed ? now : null,
      );
    }
  }
}

/// Whether [a] is [b], but for the time a block of the mixer lasts.
bool _near(Duration a, Duration b, [int slack = 5]) =>
    (a - b).abs() < Duration(milliseconds: slack);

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
  AudioSource stream({bool ended = true}) {
    final source = soloud.setBufferStream(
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

  /// Plays [sound] from its middle.
  Future<SoundHandle> play(AudioSource sound, {bool looping = false}) async {
    final h = soloud.play(sound, paused: true, looping: looping);
    await soloud.seek(h, _length ~/ 2);
    soloud.setPause(h, false);
    return h;
  }

  Future<bool> isAt(SoundHandle h, Duration position) =>
      waitUntil(() => _near(soloud.getPosition(h), position));

  /// Whether nothing is heard once the disc has come to a stop.
  Future<bool> isSilent() async {
    await Future<void>.delayed(const Duration(milliseconds: 250));
    return (await captureOutput()).peak(0) == 0;
  }

  for (final timed in [true, false]) {
    test(
      'the sound goes where the finger goes, '
      '${timed ? 'at the times it tells' : 'at the times of the calls'}',
      () async {
        final h = await play(ramp);
        await Future<void>.delayed(const Duration(milliseconds: 100));
        final finger = _Finger(h, timed: timed);
        expect(finger.start, greaterThan(_length ~/ 2));
        expect(_near(finger.start, soloud.getPosition(h), 60), isTrue);

        for (final speed in [-1.5, 2.0, -0.4]) {
          const time = Duration(milliseconds: 400);
          final before = soloud.getPosition(h);
          await finger.move(speed, time);
          expect(
            await isAt(h, finger.position),
            isTrue,
            reason:
                'at $speed: from $before to ${soloud.getPosition(h)}, the '
                'finger is at ${finger.position}',
          );
        }
        // It stays there, in silence.
        expect(await isSilent(), isTrue);
        expect(await isAt(h, finger.position), isTrue);
        expect(soloud.getIsValidVoiceHandle(h), isTrue);
      },
    );
  }

  test('it is heard at the speed of the finger', () async {
    const frequency = 500.0;
    final tone = await loadTestSound(duration: _length, frequency: frequency);
    final h = await play(tone);
    final finger = _Finger(h);
    for (final speed in [-1.0, 1.0]) {
      final moving = finger.move(speed, const Duration(milliseconds: 900));
      await Future<void>.delayed(const Duration(milliseconds: 300));
      final output = await captureOutput();
      await moving;
      expect(
        output.frequency(0),
        closeTo(frequency, frequency * 0.15),
        reason: 'at $speed',
      );
    }
  });

  group('scratchEnd', () {
    test('gives the sound its speed and its direction', () async {
      for (final reverse in [false, true]) {
        for (final inertia in [_zero, const Duration(milliseconds: 100)]) {
          final h = await play(ramp);
          soloud.setReverse(h, reverse);
          final finger = _Finger(h);
          await finger.move(1, const Duration(milliseconds: 100));
          expect(await isAt(h, finger.position), isTrue);
          soloud.scratchEnd(h, inertia: inertia);
          final from = soloud.getPosition(h);
          const way = Duration(milliseconds: 300);
          expect(
            await waitUntil(() {
              final went = soloud.getPosition(h) - from;
              return reverse ? went < -way : went > way;
            }),
            isTrue,
            reason: 'reverse $reverse, inertia $inertia',
          );
          // It has no finger on it any more: nothing moves it.
          soloud.scratchTo(h, _zero);
          await Future<void>.delayed(const Duration(milliseconds: 100));
          expect(soloud.getPosition(h), greaterThan(_length ~/ 8));
          await soloud.stop(h);
        }
      }
    });

    test('the speed set under the finger is the one it has then', () async {
      final h = await play(ramp);
      final finger = _Finger(h);
      await finger.move(0.5, const Duration(milliseconds: 100));
      soloud.setRelativePlaySpeed(h, -2);
      expect(soloud.getRelativePlaySpeed(h), -2);
      expect(await isAt(h, finger.position), isTrue);
      soloud.scratchEnd(h);
      expect(soloud.getRelativePlaySpeed(h), -2);
      expect(await waitUntil(() => !soloud.getIsValidVoiceHandle(h)), isTrue);
    });

    test('refuses a negative inertia', () async {
      final h = await play(ramp);
      soloud.scratchBegin(h);
      expect(
        () => soloud.scratchEnd(h, inertia: const Duration(milliseconds: -1)),
        throwsArgumentError,
      );
    });
  });

  test('outside of the sound it does not end, and is not heard', () async {
    final h = await play(ramp);
    final finger = _Finger(h);
    await finger.move(-6, const Duration(milliseconds: 600));
    expect(finger.position, lessThan(const Duration(milliseconds: -500)));
    expect(await isAt(h, _zero), isTrue);
    expect(await isSilent(), isTrue);
    expect(soloud.getIsValidVoiceHandle(h), isTrue);
    // Left there, it plays from its start.
    soloud.scratchEnd(h, inertia: _zero);
    const start = Duration(milliseconds: 100);
    expect(await waitUntil(() => soloud.getPosition(h) > start), isTrue);

    // And past its end it ends once it is left.
    final again = _Finger(h);
    await again.move(9, const Duration(milliseconds: 600));
    expect(await isAt(h, _length), isTrue);
    expect(soloud.getIsValidVoiceHandle(h), isTrue);
    soloud.scratchEnd(h, inertia: _zero);
    expect(await waitUntil(() => ramp.handles.isEmpty), isTrue);
    expect(soloud.getIsValidVoiceHandle(h), isFalse);
  });

  test('a loop goes round, both ways', () async {
    const from = Duration(milliseconds: 1500);
    const to = Duration(milliseconds: 2500);
    final h = soloud.play(
      ramp,
      looping: true,
      loopingStartAt: from,
      loopingEndAt: to,
    );
    await soloud.seek(h, _length ~/ 2);
    for (final speed in [3.0, -3.0]) {
      final finger = _Finger(h);
      await finger.move(speed, const Duration(milliseconds: 600));
      var place = finger.position;
      while (place >= to) {
        place -= to - from;
      }
      while (place < from) {
        place += to - from;
      }
      expect(
        await isAt(h, place),
        isTrue,
        reason:
            'at $speed: at ${soloud.getPosition(h)}, not $place '
            '(${finger.position})',
      );
      soloud.scratchEnd(h, inertia: _zero);
    }
  });

  for (final stopped in [false, true]) {
    test('a paused sound goes with the finger in silence, with the audio '
        'device ${stopped ? 'stopped' : 'running'}', () async {
      final h = await play(ramp);
      await Future<void>.delayed(const Duration(milliseconds: 100));
      soloud.setPause(h, true);
      if (stopped) {
        // The device stops when nothing plays.
        await Future<void>.delayed(const Duration(milliseconds: 900));
      }
      final finger = _Finger(h);
      await finger.move(-2, const Duration(milliseconds: 200));
      expect(soloud.getPause(h), isTrue);
      const slack = Duration(microseconds: 50);
      expect((soloud.getPosition(h) - finger.position).abs(), lessThan(slack));
      // Heard again, it is there already.
      soloud.setPause(h, false);
      await Future<void>.delayed(const Duration(milliseconds: 100));
      expect((soloud.getPosition(h) - finger.position).abs(), lessThan(slack));

      // Left while it is paused, it plays on from there.
      soloud.setPause(h, true);
      await finger.move(3, const Duration(milliseconds: 100));
      soloud.scratchEnd(h);
      expect((soloud.getPosition(h) - finger.position).abs(), lessThan(slack));
      soloud.setPause(h, false);
      expect(
        await waitUntil(() => soloud.getPosition(h) > finger.position + slack),
        isTrue,
      );
    });
  }

  test('a seek moves the sound under the finger', () async {
    final h = await play(ramp);
    final finger = _Finger(h);
    await finger.move(1, const Duration(milliseconds: 100));
    expect(await isAt(h, finger.position), isTrue);
    const place = Duration(milliseconds: 700);
    await soloud.seek(h, place);
    expect(_near(soloud.getPosition(h), place), isTrue);
    final moved = finger.moved;
    await finger.move(1, const Duration(milliseconds: 200));
    expect(await isAt(h, place + finger.moved - moved), isTrue);
  });

  test('a stream that keeps its data, also before its end', () async {
    for (final ended in [true, false]) {
      final h = await play(stream(ended: ended));
      final finger = _Finger(h);
      await finger.move(-2, const Duration(milliseconds: 400));
      expect(await isAt(h, finger.position), isTrue, reason: 'ended: $ended');
      soloud.scratchEnd(h, inertia: _zero);
      final from = soloud.getPosition(h);
      expect(
        await waitUntil(() => soloud.getPosition(h) > from),
        isTrue,
        reason: 'ended: $ended',
      );
      await soloud.stop(h);
    }
  });

  test('the sounds of a group go as far, each from its place', () async {
    final a = await play(ramp);
    final b = await play(ramp);
    soloud
      ..setPause(a, true)
      ..setPause(b, true);
    await soloud.seek(b, const Duration(seconds: 3));
    final group = soloud.createVoiceGroup();
    soloud
      ..addVoicesToGroup(group, [a, b])
      ..setPause(group, false);
    final finger = _Finger(group);
    final apart = soloud.getPosition(b) - soloud.getPosition(a);
    expect(_near(apart, const Duration(seconds: 1), 60), isTrue);
    await finger.move(-1, const Duration(milliseconds: 300));
    expect(await isAt(a, finger.position), isTrue);
    expect(await isAt(b, finger.position + apart), isTrue);
    soloud.destroyVoiceGroup(group);
  });

  test('refuses the sounds that cannot play backwards', () async {
    final sounds = {
      'a waveform': soloud.play(await loadTestWaveform()),
      if (!kIsWeb)
        'a sound on disk': soloud.play(
          await loadTestSound(mode: LoadMode.disk),
        ),
      'a sound that repeats': soloud.playScheduled(
        ramp,
        soloud.getEngineTime(),
        repeatEvery: const Duration(milliseconds: 500),
      ),
      'a sound that keeps its pitch': soloud.play(
        ramp,
        preservePitch: PreservePitchMode.speech,
      ),
    };
    for (final MapEntry(key: name, value: h) in sounds.entries) {
      expect(
        () => soloud.scratchBegin(h),
        _refused('LoadMode.memory'),
        reason: name,
      );
      // No finger is on it: nothing moves it, and it goes on.
      soloud
        ..scratchTo(h, _zero)
        ..scratchEnd(h);
      expect(soloud.getIsValidVoiceHandle(h), isTrue, reason: name);
    }

    // And under the finger a sound does not get to keep its pitch.
    final h = await play(ramp);
    soloud
      ..scratchBegin(h)
      ..setPreservePitch(h, PreservePitchMode.speech);
    expect(soloud.getPreservePitch(h), isFalse);
  });

  test('a sound that has ended is no error', () async {
    final h = await play(ramp);
    await soloud.stop(h);
    expect(soloud.scratchBegin(h), _zero);
    soloud
      ..scratchTo(h, _zero)
      ..scratchEnd(h);
  });
}
