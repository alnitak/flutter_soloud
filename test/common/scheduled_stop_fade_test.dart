// A scheduled stop without a click: the `fadeOut` of stopScheduled() and
// scheduleStop(), and of the `duration` of playScheduled(),
// play3dScheduled() and their Bus versions, with the real engine and
// generated sounds.
//
// A constant-level sound makes the mixer output equal to the gain of its
// voice, so a cut shows in the captured output as a step of the whole level
// and a fade as a ramp. The output is read with startMixerOutputStream.
//
// - with fadeOut the output ramps to silence over the fade time, and the
//   fade ends where the stop is: the voice ends at the time asked, not a
//   fade later;
// - a stop nearer than the fade starts the fade at once, from full level,
//   and a time in the past leaves none;
// - the fade is not in the volume of the sound;
// - the fade of a duration is never longer than the duration, and does
//   nothing without one.
@Tags(['device'])
library;

import 'dart:async';
import 'dart:typed_data';

import 'package:flutter/foundation.dart' show kIsWeb;
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:logging/logging.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

/// A handle no voice has ever had.
const _bogus = SoundHandle(0x0BAD0BAD);

/// How late (in engine time) an end may be observed: the engine clock
/// advances one mix block at a time, the device may mix a couple of blocks
/// at once, and the test polls.
const _tolerance = Duration(milliseconds: 160);

void main() {
  setUpEngineTests();
  final soloud = SoLoud.instance;

  final severe = <LogRecord>[];
  late StreamSubscription<LogRecord> logs;
  late AudioSource sound;

  setUp(() async {
    severe.clear();
    logs = Logger.root.onRecord.listen((r) {
      if (r.level >= Level.SEVERE) severe.add(r);
    });
    sound = await loadTestSound(
      signal: TestSignal.dc,
      duration: const Duration(seconds: 10),
    );
    // Keeps the device mixing after the sound has stopped, so that the
    // engine clock advances and the output keeps coming.
    soloud.play(await loadSilence(), looping: true);
  });

  tearDown(() async {
    await logs.cancel();
    expect(
      severe.map((r) => '[${r.level}] ${r.message}'),
      isEmpty,
      reason: 'severe logs',
    );
  });

  const negative = Duration(milliseconds: -1);

  int framesOf(Duration time) =>
      time.inMicroseconds * soloud.sampleRate ~/ 1000000;

  /// Plays [source] ([sound] by default) and waits until the mixer is
  /// reading it.
  Future<SoundHandle> playHeard([AudioSource? source]) async {
    final handle = soloud.play(source ?? sound);
    final heard = await waitUntil(
      () => soloud.getPosition(handle) > const Duration(milliseconds: 100),
    );
    expect(heard, isTrue, reason: 'the voice does not advance');
    return handle;
  }

  /// The level of [source] ([sound] by default) in the mixer output when
  /// nothing fades it.
  Future<double> fullLevel([AudioSource? source]) async {
    final handle = await playHeard(source);
    final capture = OutputRecorder();
    await capture.more(2048);
    final out = await capture.finish();
    await soloud.stop(handle);
    expect(out.last.abs(), greaterThan(0.01), reason: 'the sound is not heard');
    return out.last.abs();
  }

  /// The mixer output from before [act] until [handle] (the one [act]
  /// returns) has ended, and the engine time at which the end was seen.
  Future<({Float32List out, Duration ended})> outputUntilEnded(
    SoundHandle Function() act,
  ) async {
    final capture = OutputRecorder();
    await capture.more(4096);
    final handle = act();
    final ended = await waitUntil(
      () => !soloud.getIsValidVoiceHandle(handle),
      timeout: const Duration(seconds: 5),
      interval: const Duration(milliseconds: 5),
    );
    final at = soloud.getEngineTime();
    expect(ended, isTrue, reason: 'the voice never ended');
    await capture.more(8192);
    return (out: await capture.finish(), ended: at);
  }

  /// What [out] holds from the first sample at the level of the sound on:
  /// a sound that starts inside [out] starts with a step.
  Float32List fromFullLevel(Float32List out) {
    var level = 0.0;
    for (final s in out) {
      if (s.abs() > level) level = s.abs();
    }
    expect(level, greaterThan(0.01), reason: 'the sound is not heard');
    final first = out.indexWhere((s) => s.abs() > level * 0.999);
    return Float32List.sublistView(out, first);
  }

  /// The frames of [out] that are between silence and the level it starts
  /// at: those of a fade.
  int rampFrames(Float32List out) {
    final level = out.first.abs();
    return out
        .where((s) => s.abs() > level * 0.01 && s.abs() < level * 0.999)
        .length;
  }

  /// Expects in [out] a steady level that goes to silence without a step,
  /// over [over].
  void expectFade(Float32List out, {required Duration over}) {
    final level = out.first.abs();
    expect(level, greaterThan(0.01), reason: 'the sound is not heard');
    expect(out.last, 0, reason: 'the sound still plays');
    final fadeFrames = framesOf(over);
    // A linear ramp changes by level / fadeFrames at each sample.
    expect(largestStep(out), lessThan(level * 2 / fadeFrames));
    expect(rampFrames(out), inInclusiveRange(fadeFrames * 0.9, fadeFrames));
  }

  /// Expects in [out] a steady level cut to silence.
  void expectCut(Float32List out) {
    final level = out.first.abs();
    expect(level, greaterThan(0.01), reason: 'the sound is not heard');
    expect(out.last, 0, reason: 'the sound still plays');
    expect(largestStep(out), greaterThan(level * 0.9));
  }

  /// Expects [ended], the engine time at which a voice was seen to have
  /// ended, to be [at]: not before, and not a fade later.
  void expectEndedAt(Duration ended, Duration at) {
    expect(ended, greaterThanOrEqualTo(at));
    expect(ended - at, lessThan(_tolerance));
  }

  const fade = Duration(milliseconds: 400);
  const stopIn = Duration(milliseconds: 600);

  group('stopScheduled()', () {
    test('without fadeOut cuts the sound: a step of the whole level', () async {
      final handle = await playHeard();
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + stopIn;
        soloud.stopScheduled(handle, at);
        return handle;
      });
      expectCut(result.out);
      expectEndedAt(result.ended, at);
    });

    test(
      'with fadeOut ramps to silence, and the fade ends at the stop',
      () async {
        final handle = await playHeard();
        final events = <SoundEventType>[];
        sound.soundEvents.listen((e) => events.add(e.event));
        late Duration at;
        final result = await outputUntilEnded(() {
          at = soloud.getEngineTime() + stopIn;
          soloud.stopScheduled(handle, at, fadeOut: fade);
          // The fade is not in the volume of the sound.
          expect(soloud.getVolume(handle), 1);
          return handle;
        });
        expectFade(result.out, over: fade);
        // A fade that started at the stop would end 400 ms later.
        expectEndedAt(result.ended, at);
        await pumpEventQueue();
        expect(events, [SoundEventType.handleIsNoMoreValid]);
        expect(sound.handles, isEmpty);
      },
    );

    test('the volume of the sound does not move during the fade', () async {
      final handle = await playHeard();
      soloud
        ..setVolume(handle, 0.7)
        ..stopScheduled(
          handle,
          soloud.getEngineTime() + const Duration(milliseconds: 500),
          fadeOut: const Duration(milliseconds: 500),
        );
      await Future<void>.delayed(const Duration(milliseconds: 250));
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      expect(soloud.getVolume(handle), closeTo(0.7, 1e-6));
    });

    test(
      'a stop nearer than fadeOut fades from now, from full level',
      () async {
        const near = Duration(milliseconds: 300);
        final handle = await playHeard();
        late Duration at;
        final result = await outputUntilEnded(() {
          at = soloud.getEngineTime() + near;
          soloud.stopScheduled(handle, at, fadeOut: const Duration(seconds: 5));
          return handle;
        });
        final out = result.out;
        final level = out.first.abs();
        expect(out.last, 0, reason: 'the sound still plays');
        // The fade takes the time there is: what is left of the 300 ms
        // once the mixer gets the call, and it starts at the level of the
        // sound. A fade of five seconds cut after 300 ms, or entered where
        // it would be by then, steps.
        final frames = rampFrames(out);
        expect(frames, inInclusiveRange(framesOf(near) ~/ 3, framesOf(near)));
        expect(largestStep(out), lessThan(level * 2 / frames));
        expectEndedAt(result.ended, at);
      },
    );

    test('a time in the past stops at once, with or without fadeOut', () async {
      for (final fadeOut in [Duration.zero, fade]) {
        final handle = await playHeard();
        soloud.stopScheduled(handle, Duration.zero, fadeOut: fadeOut);
        expect(
          await waitUntil(
            () => !soloud.getIsValidVoiceHandle(handle),
            timeout: const Duration(milliseconds: 300),
          ),
          isTrue,
          reason: 'fadeOut $fadeOut',
        );
      }
    });

    test('a stop scheduled again replaces the one with a fade', () async {
      final handle = await playHeard();
      late Duration at;
      final result = await outputUntilEnded(() {
        final now = soloud.getEngineTime();
        at = now + stopIn;
        soloud
          ..stopScheduled(
            handle,
            now + const Duration(seconds: 3),
            fadeOut: const Duration(seconds: 2),
          )
          ..stopScheduled(handle, at, fadeOut: fade);
        return handle;
      });
      expectFade(result.out, over: fade);
      expectEndedAt(result.ended, at);
    });

    test('a negative fadeOut throws ArgumentError', () async {
      final handle = await playHeard();
      expect(
        () => soloud.stopScheduled(
          handle,
          soloud.getEngineTime(),
          fadeOut: negative,
        ),
        throwsArgumentError,
      );
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });

    test('an invalid handle is ignored', () {
      expect(
        () => soloud.stopScheduled(
          _bogus,
          soloud.getEngineTime() + stopIn,
          fadeOut: fade,
        ),
        returnsNormally,
      );
    });

    test('throws when the engine is not initialized', () {
      soloud.deinit();
      expect(
        () => soloud.stopScheduled(_bogus, Duration.zero, fadeOut: fade),
        throwsA(isA<SoLoudNotInitializedException>()),
      );
    });
  });

  group('scheduleStop()', () {
    test('without fadeOut the sound ends within an audio buffer', () async {
      final handle = await playHeard();
      final result = await outputUntilEnded(() {
        soloud.scheduleStop(handle, stopIn);
        return handle;
      });
      // This stop is at the end of an audio buffer, and the engine takes
      // the sound to silence over the next one: not a fade of a length
      // that can be chosen.
      expect(result.out.last, 0, reason: 'the sound still plays');
      expect(rampFrames(result.out), lessThan(framesOf(fade) ~/ 4));
    });

    test('with fadeOut ramps to silence, and the fade ends when the time has '
        'passed', () async {
      final handle = await playHeard();
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + stopIn;
        soloud.scheduleStop(handle, stopIn, fadeOut: fade);
        expect(soloud.getVolume(handle), 1);
        return handle;
      });
      expectFade(result.out, over: fade);
      expectEndedAt(result.ended, at);
    });

    test(
      'a time shorter than fadeOut fades from now, from full level',
      () async {
        const near = Duration(milliseconds: 300);
        final handle = await playHeard();
        final result = await outputUntilEnded(() {
          soloud.scheduleStop(
            handle,
            near,
            fadeOut: const Duration(seconds: 5),
          );
          return handle;
        });
        final out = result.out;
        final level = out.first.abs();
        expect(out.last, 0, reason: 'the sound still plays');
        final frames = rampFrames(out);
        expect(frames, inInclusiveRange(framesOf(near) * 0.9, framesOf(near)));
        expect(largestStep(out), lessThan(level * 2 / frames));
      },
    );

    test('with fadeOut it replaces a stop scheduled without', () async {
      final handle = await playHeard();
      final result = await outputUntilEnded(() {
        soloud
          ..scheduleStop(handle, const Duration(milliseconds: 200))
          ..scheduleStop(handle, stopIn, fadeOut: fade);
        return handle;
      });
      expectFade(result.out, over: fade);
    });

    test('a negative fadeOut throws ArgumentError', () async {
      final handle = await playHeard();
      expect(
        () => soloud.scheduleStop(handle, stopIn, fadeOut: negative),
        throwsArgumentError,
      );
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });

    test('an invalid handle is ignored', () {
      expect(
        () => soloud.scheduleStop(_bogus, stopIn, fadeOut: fade),
        returnsNormally,
      );
    });

    test('throws when the engine is not initialized', () {
      soloud.deinit();
      expect(
        () => soloud.scheduleStop(_bogus, stopIn, fadeOut: fade),
        throwsA(isA<SoLoudNotInitializedException>()),
      );
    });
  });

  group('the duration of a scheduled play', () {
    const startIn = Duration(milliseconds: 200);
    const duration = Duration(milliseconds: 600);

    test('without fadeOut cuts the sound', () async {
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + startIn;
        return soloud.playScheduled(sound, at, duration: duration);
      });
      expectCut(fromFullLevel(result.out));
      expectEndedAt(result.ended, at + duration);
    });

    test('with fadeOut fades out over the end of the duration', () async {
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + startIn;
        return soloud.playScheduled(
          sound,
          at,
          duration: duration,
          fadeOut: fade,
        );
      });
      final out = fromFullLevel(result.out);
      expectFade(out, over: fade);
      // The sound is as long as its duration, fade included.
      final sounding = out.where((s) => s != 0).length;
      expect(sounding, closeTo(framesOf(duration), 4));
      expectEndedAt(result.ended, at + duration);
      expect(sound.handles, isEmpty);
    });

    test('a fadeOut longer than the duration is the whole duration', () async {
      const short = Duration(milliseconds: 300);
      final level = await fullLevel();
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + startIn;
        return soloud.playScheduled(
          sound,
          at,
          duration: short,
          fadeOut: const Duration(seconds: 2),
        );
      });
      // The sound starts at its level, not where a longer fade would be:
      // one that had started when the sound was scheduled, before it plays.
      final out = fromFullLevel(result.out);
      expect(out.first.abs(), closeTo(level, level * 0.02));
      expectFade(out, over: short);
      expectEndedAt(result.ended, at + short);
    });

    test('without a duration fadeOut does nothing', () async {
      final handle = soloud.playScheduled(
        sound,
        soloud.getEngineTime(),
        fadeOut: fade,
      );
      final capture = OutputRecorder();
      await capture.more(framesOf(const Duration(seconds: 1)));
      final out = fromFullLevel(await capture.finish());
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      expect(largestStep(out), 0);
    });

    test('play3dScheduled() fades out too', () async {
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + startIn;
        return soloud.play3dScheduled(
          sound,
          at,
          0,
          0,
          0,
          duration: duration,
          fadeOut: fade,
        );
      });
      expectFade(fromFullLevel(result.out), over: fade);
      expectEndedAt(result.ended, at + duration);
    });

    test('a sound that repeats fades out at the end of the duration', () async {
      // A sound shorter than its period: a pulse every 50 ms.
      final pulse = await loadTestSound(
        signal: TestSignal.dc,
        duration: const Duration(milliseconds: 100),
      );
      late Duration at;
      final result = await outputUntilEnded(() {
        at = soloud.getEngineTime() + startIn;
        return soloud.playScheduled(
          pulse,
          at,
          duration: duration,
          fadeOut: fade,
          repeatEvery: const Duration(milliseconds: 100),
        );
      });
      expectFade(fromFullLevel(result.out), over: fade);
      expectEndedAt(result.ended, at + duration);
    });

    test('Bus.playScheduled() and Bus.play3dScheduled() fade out', () async {
      final bus = soloud.createMixingBus()..playOnEngine();
      for (final in3d in [false, true]) {
        late Duration at;
        final result = await outputUntilEnded(() {
          at = soloud.getEngineTime() + startIn;
          return in3d
              ? bus.play3dScheduled(
                  sound,
                  at,
                  0,
                  0,
                  0,
                  duration: duration,
                  fadeOut: fade,
                )
              : bus.playScheduled(sound, at, duration: duration, fadeOut: fade);
        });
        expectFade(fromFullLevel(result.out), over: fade);
        expectEndedAt(result.ended, at + duration);
      }
      await bus.dispose();
    });

    test('a negative fadeOut throws ArgumentError and plays nothing', () {
      final at = soloud.getEngineTime();
      expect(
        () => soloud.playScheduled(
          sound,
          at,
          duration: duration,
          fadeOut: negative,
        ),
        throwsArgumentError,
      );
      expect(
        () => soloud.play3dScheduled(
          sound,
          at,
          0,
          0,
          0,
          duration: duration,
          fadeOut: negative,
        ),
        throwsArgumentError,
      );
      // Without a duration too.
      expect(
        () => soloud.playScheduled(sound, at, fadeOut: negative),
        throwsArgumentError,
      );
      expect(sound.handles, isEmpty);
    });

    test('with the render-ahead ring a duration that ends inside the window '
        'already mixed fades out', () async {
      soloud.deinit();
      await soloud.init(renderAheadFrames: 4096);
      soloud.setGlobalVolume(0.1);
      final dc = await loadTestSound(
        signal: TestSignal.dc,
        duration: const Duration(seconds: 10),
      );
      soloud.play(await loadSilence(), looping: true);
      final level = await fullLevel(dc);

      // The sound starts at the playhead and its stop is inside the
      // window the engine has already mixed: both are placed by mixing
      // the window again.
      const short = Duration(milliseconds: 60);
      const release = Duration(milliseconds: 30);
      final result = await outputUntilEnded(
        () => soloud.playScheduled(
          dc,
          soloud.getPlayheadTime(),
          duration: short,
          fadeOut: release,
        ),
      );
      final out = fromFullLevel(result.out);
      expect(out.first.abs(), closeTo(level, level * 0.02));
      expectFade(out, over: release);
      // Its event comes a little after the engine has ended it.
      expect(
        await waitUntil(() => dc.handles.isEmpty),
        isTrue,
        reason: 'no event for the voice',
      );
    }, skip: kIsWeb ? 'the render-ahead ring is native only' : null);
  });
}
