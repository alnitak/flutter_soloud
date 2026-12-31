// Relative play speed on a playing voice (set, fade, oscillate), and the
// pitch kept when it changes (setPreservePitch, the preservePitch of the
// plays), with the real engine and a generated sound.
@Tags(['device'])
library;

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:logging/logging.dart';

import '../support/sounds.dart';

void main() {
  setUpEngineTests();

  late SoundHandle handle;
  setUp(() async {
    final sound = await loadSine(duration: const Duration(seconds: 2));
    handle = SoLoud.instance.play(sound, looping: true);
  });

  test('setRelativePlaySpeed and getRelativePlaySpeed', () {
    expect(SoLoud.instance.getRelativePlaySpeed(handle), closeTo(1, 0.01));
    for (final speed in [2.0, 0.5, 1.0]) {
      SoLoud.instance.setRelativePlaySpeed(handle, speed);
      expect(
        SoLoud.instance.getRelativePlaySpeed(handle),
        closeTo(speed, 1e-2),
      );
    }
  });

  test('a faster voice advances faster', () async {
    final sound = await loadSine(duration: const Duration(seconds: 5));
    final normal = SoLoud.instance.play(sound);
    final fast = SoLoud.instance.play(sound);
    SoLoud.instance.setRelativePlaySpeed(fast, 2);
    await Future<void>.delayed(const Duration(milliseconds: 500));
    final n = SoLoud.instance.getPosition(normal).inMilliseconds;
    final f = SoLoud.instance.getPosition(fast).inMilliseconds;
    expect(n, greaterThan(0));
    expect(f / n, closeTo(2, 0.3), reason: 'positions: normal $n, fast $f');
  });

  test('fadeRelativePlaySpeed reaches its target', () async {
    SoLoud.instance.fadeRelativePlaySpeed(
      handle,
      1.5,
      const Duration(milliseconds: 200),
    );
    expect(
      await waitUntil(
        () => (SoLoud.instance.getRelativePlaySpeed(handle) - 1.5).abs() < 0.05,
      ),
      isTrue,
      reason: 'speed ended at ${SoLoud.instance.getRelativePlaySpeed(handle)}',
    );
  });

  test('oscillateRelativePlaySpeed stays between its bounds', () async {
    SoLoud.instance.oscillateRelativePlaySpeed(
      handle,
      0.8,
      1.2,
      const Duration(milliseconds: 300),
    );
    // The oscillation starts on the engine's next mix.
    await waitUntil(() {
      final v = SoLoud.instance.getRelativePlaySpeed(handle);
      return v >= 0.8 - 1e-3 && v <= 1.2 + 1e-3;
    });
    final speeds = <double>[];
    for (var i = 0; i < 10; i++) {
      await Future<void>.delayed(const Duration(milliseconds: 50));
      speeds.add(SoLoud.instance.getRelativePlaySpeed(handle));
    }
    expect(speeds, everyElement(inInclusiveRange(0.8 - 1e-3, 1.2 + 1e-3)));
    expect(
      speeds.reduce((a, b) => a > b ? a : b) -
          speeds.reduce((a, b) => a < b ? a : b),
      greaterThan(0.1),
      reason: 'speed does not oscillate: $speeds',
    );
  });

  // Each play of SoLoud and of a Bus, without the render-ahead ring and with
  // it, where a play that starts now goes through playScheduled.
  for (final ring in [false, true]) {
    test('every play gives a scale slower than 0.05, 0 included, or a '
        'negative one, the speed that setRelativePlaySpeed gives it'
        '${ring ? ', with the render-ahead ring' : ''}', () async {
      if (ring) {
        SoLoud.instance.deinit();
        await SoLoud.instance.init(renderAheadFrames: 4096);
        SoLoud.instance.setGlobalVolume(0.1);
      }
      final sound = await loadSine(duration: const Duration(seconds: 2));
      final bus = SoLoud.instance.createMixingBus(name: 'scale');
      addTearDown(bus.dispose);
      bus.playOnEngine();
      for (final (scale, speed) in [
        (0.01, 0.05),
        (0.0, 0.05),
        (-0.01, -0.05),
        (-1.0, -1.0),
      ]) {
        final reference = SoLoud.instance.play(sound, paused: true);
        SoLoud.instance.setRelativePlaySpeed(reference, scale);
        final want = SoLoud.instance.getRelativePlaySpeed(reference);
        final now = SoLoud.instance.getEngineTime();
        final handles = {
          'play': SoLoud.instance.play(sound, scale: scale),
          'playClocked': SoLoud.instance.playClocked(
            sound,
            Duration.zero,
            scale: scale,
          ),
          'playScheduled': SoLoud.instance.playScheduled(
            sound,
            now,
            scale: scale,
          ),
          'play3d': SoLoud.instance.play3d(sound, 1, 0, 0, scale: scale),
          'play3dClocked': SoLoud.instance.play3dClocked(
            sound,
            Duration.zero,
            1,
            0,
            0,
            scale: scale,
          ),
          'play3dScheduled': SoLoud.instance.play3dScheduled(
            sound,
            now,
            1,
            0,
            0,
            scale: scale,
          ),
          'Bus.play': bus.play(sound, scale: scale),
          'Bus.playClocked': bus.playClocked(
            sound,
            Duration.zero,
            scale: scale,
          ),
          'Bus.playScheduled': bus.playScheduled(sound, now, scale: scale),
          'Bus.play3d': bus.play3d(sound, 1, 0, 0, scale: scale),
          'Bus.play3dClocked': bus.play3dClocked(
            sound,
            Duration.zero,
            1,
            0,
            0,
            scale: scale,
          ),
          'Bus.play3dScheduled': bus.play3dScheduled(
            sound,
            now,
            1,
            0,
            0,
            scale: scale,
          ),
        };
        final speeds = handles.map(
          (k, h) => MapEntry(k, SoLoud.instance.getRelativePlaySpeed(h)),
        );
        expect(
          want,
          closeTo(speed, 1e-3),
          reason: 'setRelativePlaySpeed($scale)',
        );
        expect(
          speeds.values,
          everyElement(closeTo(want, 1e-3)),
          reason:
              'scale $scale: setRelativePlaySpeed gives $want, '
              'the plays $speeds',
        );
        for (final h in [reference, ...handles.values]) {
          await SoLoud.instance.stop(h);
        }
      }
    });

    test('fadeRelativePlaySpeed and oscillateRelativePlaySpeed raise a speed '
        'slower than 0.05, 0 included, to 0.05'
        '${ring ? ', with the render-ahead ring' : ''}', () async {
      if (ring) {
        SoLoud.instance.deinit();
        await SoLoud.instance.init(renderAheadFrames: 4096);
        SoLoud.instance.setGlobalVolume(0.1);
      }
      final sound = await loadSine(duration: const Duration(seconds: 2));
      SoundHandle play() => SoLoud.instance.play(sound, looping: true);
      double speedOf(SoundHandle h) => SoLoud.instance.getRelativePlaySpeed(h);
      const speeds = [0.01, 0.0];

      // At once: a fade of no time, and an oscillation whose ends are both
      // below 0.05.
      for (final speed in speeds) {
        final faded = play();
        SoLoud.instance.fadeRelativePlaySpeed(faded, speed, Duration.zero);
        final oscillating = play();
        SoLoud.instance.oscillateRelativePlaySpeed(
          oscillating,
          speed,
          0.04,
          const Duration(milliseconds: 200),
        );
        expect(
          speedOf(faded),
          closeTo(0.05, 1e-3),
          reason: 'fadeRelativePlaySpeed($speed, Duration.zero)',
        );
        expect(
          speedOf(oscillating),
          closeTo(0.05, 1e-3),
          reason: 'oscillateRelativePlaySpeed($speed, 0.04)',
        );
      }

      // Over time: a fade of 100 ms, and an oscillation up to 0.5 with a
      // period of 200 ms, sampled for 600 ms once it has started (on the
      // engine's next mix, until which the voice keeps its speed of 1).
      final faded = {for (final speed in speeds) speed: play()};
      final oscillating = {for (final speed in speeds) speed: play()};
      for (final speed in speeds) {
        SoLoud.instance
          ..fadeRelativePlaySpeed(
            faded[speed]!,
            speed,
            const Duration(milliseconds: 100),
          )
          ..oscillateRelativePlaySpeed(
            oscillating[speed]!,
            speed,
            0.5,
            const Duration(milliseconds: 200),
          );
      }
      await waitUntil(
        () => oscillating.values.every((h) => speedOf(h) < 1 - 1e-3),
      );
      final fadedSpeeds = {for (final speed in speeds) speed: <double>[]};
      final oscillatingSpeeds = {for (final speed in speeds) speed: <double>[]};
      for (var i = 0; i < 30; i++) {
        await Future<void>.delayed(const Duration(milliseconds: 20));
        for (final speed in speeds) {
          fadedSpeeds[speed]!.add(speedOf(faded[speed]!));
          oscillatingSpeeds[speed]!.add(speedOf(oscillating[speed]!));
        }
      }
      for (final speed in speeds) {
        final fade = fadedSpeeds[speed]!;
        expect(
          fade,
          everyElement(greaterThanOrEqualTo(0.05 - 1e-3)),
          reason: 'fadeRelativePlaySpeed($speed) over 100 ms: $fade',
        );
        expect(
          fade.last,
          closeTo(0.05, 1e-3),
          reason: 'fadeRelativePlaySpeed($speed) over 100 ms: $fade',
        );
        final oscillation = oscillatingSpeeds[speed]!;
        expect(
          oscillation,
          everyElement(inInclusiveRange(0.05 - 1e-3, 0.5 + 1e-3)),
          reason: 'oscillateRelativePlaySpeed($speed, 0.5): $oscillation',
        );
        expect(
          oscillation.reduce((a, b) => a > b ? a : b) -
              oscillation.reduce((a, b) => a < b ? a : b),
          greaterThan(0.1),
          reason:
              'oscillateRelativePlaySpeed($speed, 0.5) does not oscillate: '
              '$oscillation',
        );
      }
    });
  }

  group('setPreservePitch', () {
    for (final mode in PreservePitchMode.values) {
      test('turns on and off with the ${mode.name} mode, and '
          'getPreservePitch tells', () {
        expect(SoLoud.instance.getPreservePitch(handle), isFalse);
        SoLoud.instance.setPreservePitch(handle, mode);
        expect(SoLoud.instance.getPreservePitch(handle), isTrue);
        SoLoud.instance.setRelativePlaySpeed(handle, 2);
        expect(SoLoud.instance.getRelativePlaySpeed(handle), closeTo(2, 1e-2));
        expect(SoLoud.instance.getPreservePitch(handle), isTrue);
        SoLoud.instance.setPreservePitch(handle, null);
        expect(SoLoud.instance.getPreservePitch(handle), isFalse);
      });

      test('a voice that keeps its pitch with the ${mode.name} mode '
          'advances as fast', () async {
        final sound = await loadSine(duration: const Duration(seconds: 5));
        final normal = SoLoud.instance.play(sound, paused: true);
        final fast = SoLoud.instance.play(sound, paused: true);
        SoLoud.instance.setPreservePitch(fast, mode);
        SoLoud.instance.setRelativePlaySpeed(fast, 2);
        SoLoud.instance.setPause(normal, false);
        SoLoud.instance.setPause(fast, false);
        await Future<void>.delayed(const Duration(milliseconds: 500));
        final n = SoLoud.instance.getPosition(normal).inMilliseconds;
        final f = SoLoud.instance.getPosition(fast).inMilliseconds;
        expect(n, greaterThan(0));
        expect(f / n, closeTo(2, 0.3), reason: 'positions: normal $n, fast $f');
        expect(SoLoud.instance.getPreservePitch(fast), isTrue);
      });

      test('the ${mode.name} mode has no effect on a bus, nor on an '
          'invalid handle', () {
        final bus = SoLoud.instance.createMixingBus(name: 'preserve pitch');
        addTearDown(bus.dispose);
        final busHandle = bus.playOnEngine();
        SoLoud.instance.setPreservePitch(busHandle, mode);
        expect(SoLoud.instance.getPreservePitch(busHandle), isFalse);

        const bogus = SoundHandle(0x0BAD0BAD);
        SoLoud.instance.setPreservePitch(bogus, mode);
        expect(SoLoud.instance.getPreservePitch(bogus), isFalse);
      });
    }

    test(
      'the mode changes while the switch is on, the voice playing',
      () async {
        final sound = await loadSine(duration: const Duration(seconds: 5));
        final h = SoLoud.instance.play(sound, paused: true);
        SoLoud.instance.setPreservePitch(h, PreservePitchMode.speech);
        SoLoud.instance.setRelativePlaySpeed(h, 1.5);
        SoLoud.instance.setPause(h, false);
        for (final mode in [
          PreservePitchMode.music,
          PreservePitchMode.speech,
          PreservePitchMode.music,
        ]) {
          await Future<void>.delayed(const Duration(milliseconds: 150));
          SoLoud.instance.setPreservePitch(h, mode);
          expect(
            SoLoud.instance.getPreservePitch(h),
            isTrue,
            reason: mode.name,
          );
          expect(SoLoud.instance.getIsValidVoiceHandle(h), isTrue);
        }
        await Future<void>.delayed(const Duration(milliseconds: 150));
        expect(SoLoud.instance.getPosition(h).inMilliseconds, greaterThan(500));
        await SoLoud.instance.stop(h);
      },
    );
  });

  group('preservePitch of the plays', () {
    // Every play of SoLoud and of a Bus, at speed 1.5.
    final plays =
        <String, SoundHandle Function(AudioSource, PreservePitchMode?, Bus)>{
          'play': (s, m, _) =>
              SoLoud.instance.play(s, scale: 1.5, preservePitch: m),
          'playClocked': (s, m, _) => SoLoud.instance.playClocked(
            s,
            Duration.zero,
            scale: 1.5,
            preservePitch: m,
          ),
          'playScheduled': (s, m, _) => SoLoud.instance.playScheduled(
            s,
            SoLoud.instance.getEngineTime(),
            scale: 1.5,
            preservePitch: m,
          ),
          'play3d': (s, m, _) =>
              SoLoud.instance.play3d(s, 1, 0, 0, scale: 1.5, preservePitch: m),
          'play3dClocked': (s, m, _) => SoLoud.instance.play3dClocked(
            s,
            Duration.zero,
            1,
            0,
            0,
            scale: 1.5,
            preservePitch: m,
          ),
          'play3dScheduled': (s, m, _) => SoLoud.instance.play3dScheduled(
            s,
            SoLoud.instance.getEngineTime(),
            1,
            0,
            0,
            scale: 1.5,
            preservePitch: m,
          ),
          'Bus.play': (s, m, bus) => bus.play(s, scale: 1.5, preservePitch: m),
          'Bus.playClocked': (s, m, bus) =>
              bus.playClocked(s, Duration.zero, scale: 1.5, preservePitch: m),
          'Bus.playScheduled': (s, m, bus) => bus.playScheduled(
            s,
            SoLoud.instance.getEngineTime(),
            scale: 1.5,
            preservePitch: m,
          ),
          'Bus.play3d': (s, m, bus) =>
              bus.play3d(s, 1, 0, 0, scale: 1.5, preservePitch: m),
          'Bus.play3dClocked': (s, m, bus) => bus.play3dClocked(
            s,
            Duration.zero,
            1,
            0,
            0,
            scale: 1.5,
            preservePitch: m,
          ),
          'Bus.play3dScheduled': (s, m, bus) => bus.play3dScheduled(
            s,
            SoLoud.instance.getEngineTime(),
            1,
            0,
            0,
            scale: 1.5,
            preservePitch: m,
          ),
        };

    Bus playingBus() {
      final bus = SoLoud.instance.createMixingBus(name: 'preservePitch');
      addTearDown(bus.dispose);
      bus.playOnEngine();
      return bus;
    }

    List<String> warnings() {
      final messages = <String>[];
      final sub = Logger.root.onRecord.listen((r) {
        if (r.level == Level.WARNING) messages.add(r.message);
      });
      addTearDown(sub.cancel);
      return messages;
    }

    for (final MapEntry(key: name, value: playWith) in plays.entries) {
      test('$name: the voice keeps its pitch from the play with either '
          'mode, and not without one', () async {
        final sound = await loadSine(duration: const Duration(seconds: 2));
        final bus = playingBus();
        final logged = warnings();
        for (final mode in <PreservePitchMode?>[
          ...PreservePitchMode.values,
          null,
        ]) {
          final h = playWith(sound, mode, bus);
          expect(
            SoLoud.instance.getIsValidVoiceHandle(h),
            isTrue,
            reason: '$mode',
          );
          expect(
            SoLoud.instance.getPreservePitch(h),
            mode != null,
            reason: '$mode',
          );
          expect(
            SoLoud.instance.getRelativePlaySpeed(h),
            closeTo(1.5, 1e-2),
            reason: '$mode',
          );
          await SoLoud.instance.stop(h);
        }
        expect(logged, isEmpty);
      });
    }

    for (final mode in PreservePitchMode.values) {
      test('a voice played at speed 2 with the ${mode.name} mode advances '
          'twice as fast', () async {
        final sound = await loadSine(duration: const Duration(seconds: 5));
        final normal = SoLoud.instance.play(sound);
        final fast = SoLoud.instance.play(sound, scale: 2, preservePitch: mode);
        await Future<void>.delayed(const Duration(milliseconds: 500));
        final n = SoLoud.instance.getPosition(normal).inMilliseconds;
        final f = SoLoud.instance.getPosition(fast).inMilliseconds;
        expect(n, greaterThan(0));
        expect(f / n, closeTo(2, 0.3), reason: 'positions: normal $n, fast $f');
        expect(SoLoud.instance.getPreservePitch(fast), isTrue);
      });
    }

    test('a sound that cannot keep its pitch plays as without it, and each '
        'play and setPreservePitch log a warning', () async {
      // Below 8 kHz the speed changes the pitch (see setPreservePitch): read
      // as it plays (LoadMode.disk), in memory (on the web a stream with
      // BufferType.auto that has all its data), and a stream with
      // BufferType.auto whose data has come.
      const duration = Duration(seconds: 3);
      final stream = SoLoud.instance.setBufferStream(format: BufferType.auto);
      SoLoud.instance
        ..addAudioDataStream(
          stream,
          wavBytes(sampleRate: 4000, duration: duration),
        )
        ..setDataIsEnded(stream);
      final sounds = <String, AudioSource>{
        'LoadMode.disk': await loadTestSound(
          sampleRate: 4000,
          duration: duration,
          mode: LoadMode.disk,
        ),
        'LoadMode.memory': await loadTestSound(
          sampleRate: 4000,
          duration: duration,
        ),
        'BufferType.auto with its data': stream,
      };
      final bus = playingBus();
      final logged = warnings();
      for (final MapEntry(key: kind, value: low) in sounds.entries) {
        final plain = SoLoud.instance.play(low);
        expect(logged, isEmpty, reason: '$kind, a play without preservePitch');
        SoLoud.instance.setPreservePitch(plain, PreservePitchMode.speech);
        expect(SoLoud.instance.getPreservePitch(plain), isFalse, reason: kind);
        expect(logged, [
          contains('setPreservePitch(): no effect on this sound'),
        ], reason: '$kind, setPreservePitch');
        logged.clear();
        for (final MapEntry(key: name, value: playWith) in plays.entries) {
          final h = playWith(low, PreservePitchMode.music, bus);
          expect(
            SoLoud.instance.getIsValidVoiceHandle(h),
            isTrue,
            reason: '$kind, $name',
          );
          expect(
            SoLoud.instance.getPreservePitch(h),
            isFalse,
            reason: '$kind, $name',
          );
          await SoLoud.instance.stop(h);
        }
        expect(
          logged,
          everyElement(contains('preservePitch has no effect on this sound')),
          reason: kind,
        );
        expect(logged, hasLength(plays.length), reason: kind);
        logged.clear();
        await SoLoud.instance.stop(plain);
      }
    });

    test('a stream with BufferType.auto that has no audio data yet takes the '
        'switch without a warning, which has no effect from when its data '
        'comes at a rate that cannot keep its pitch', () async {
      // It takes its format from its data, which could change.
      final stream = SoLoud.instance.setBufferStream(format: BufferType.auto);
      final bus = playingBus();
      final logged = warnings();
      final handles = {
        for (final MapEntry(key: name, value: playWith) in plays.entries)
          name: playWith(stream, PreservePitchMode.music, bus),
      };
      for (final MapEntry(key: name, value: h) in handles.entries) {
        expect(
          SoLoud.instance.getPreservePitch(h),
          isTrue,
          reason: '$name, before its data',
        );
      }
      SoLoud.instance
        ..addAudioDataStream(
          stream,
          wavBytes(sampleRate: 4000, duration: const Duration(seconds: 3)),
        )
        ..setDataIsEnded(stream);
      for (final MapEntry(key: name, value: h) in handles.entries) {
        expect(
          SoLoud.instance.getPreservePitch(h),
          isFalse,
          reason: '$name, once its data has come',
        );
      }
      await Future<void>.delayed(const Duration(milliseconds: 300));
      for (final MapEntry(key: name, value: h) in handles.entries) {
        expect(SoLoud.instance.getIsValidVoiceHandle(h), isTrue, reason: name);
        expect(
          SoLoud.instance.getPreservePitch(h),
          isFalse,
          reason: '$name, as it plays its data',
        );
        await SoLoud.instance.stop(h);
      }
      expect(logged, isEmpty);
    });

    test('a stream with BufferType.auto has no audio data again after '
        'resetBufferStream, and takes the switch without a warning, which '
        'keeps the pitch of its new data', () async {
      // Its data at 4 kHz, which the switch has no effect on, then at
      // 44.1 kHz.
      final stream = SoLoud.instance.setBufferStream(format: BufferType.auto);
      final logged = warnings();
      final h = SoLoud.instance.play(
        stream,
        scale: 1.5,
        preservePitch: PreservePitchMode.music,
      );
      SoLoud.instance.addAudioDataStream(
        stream,
        wavBytes(sampleRate: 4000, duration: const Duration(seconds: 3)),
      );
      await Future<void>.delayed(const Duration(milliseconds: 300));
      expect(
        SoLoud.instance.getPosition(h),
        greaterThan(Duration.zero),
        reason: 'it plays its data at 4 kHz',
      );
      expect(
        SoLoud.instance.getPreservePitch(h),
        isFalse,
        reason: 'its data at 4 kHz',
      );
      SoLoud.instance.resetBufferStream(stream);
      expect(SoLoud.instance.getPreservePitch(h), isTrue, reason: 'reset');
      SoLoud.instance.setPreservePitch(h, PreservePitchMode.music);
      expect(
        SoLoud.instance.getPreservePitch(h),
        isTrue,
        reason: 'reset, set again',
      );
      SoLoud.instance.addAudioDataStream(
        stream,
        wavBytes(duration: const Duration(seconds: 3)),
      );
      expect(
        SoLoud.instance.getPreservePitch(h),
        isTrue,
        reason: 'its data at 44.1 kHz',
      );
      SoLoud.instance
        ..setPreservePitch(h, PreservePitchMode.music)
        ..setDataIsEnded(stream);
      await Future<void>.delayed(const Duration(milliseconds: 300));
      expect(SoLoud.instance.getIsValidVoiceHandle(h), isTrue);
      expect(
        SoLoud.instance.getPreservePitch(h),
        isTrue,
        reason: 'as it plays its data at 44.1 kHz',
      );
      expect(logged, isEmpty);
      await SoLoud.instance.stop(h);
    });

    test('a pull stream with BufferType.auto has no audio data again after '
        'resetPullBufferStream, and takes the switch without a '
        'warning', () async {
      // Its data at 4 kHz, which the switch has no effect on, is given by
      // hand: without onMoreDataIsNeeded nothing comes after the reset.
      final low = wavBytes(
        sampleRate: 4000,
        duration: const Duration(seconds: 3),
      );
      final stream = SoLoud.instance.setPullBufferStream(
        audioSizeBytes: low.length,
      );
      final logged = warnings();
      final h = SoLoud.instance.play(
        stream,
        scale: 1.5,
        preservePitch: PreservePitchMode.music,
      );
      expect(
        SoLoud.instance.getPreservePitch(h),
        isTrue,
        reason: 'before its data',
      );
      SoLoud.instance.addPullBufferDataStream(stream, low);
      await Future<void>.delayed(const Duration(milliseconds: 300));
      expect(
        SoLoud.instance.getPosition(h),
        greaterThan(Duration.zero),
        reason: 'it plays its data at 4 kHz',
      );
      expect(
        SoLoud.instance.getPreservePitch(h),
        isFalse,
        reason: 'its data at 4 kHz',
      );
      SoLoud.instance.resetPullBufferStream(stream);
      expect(SoLoud.instance.getPreservePitch(h), isTrue, reason: 'reset');
      SoLoud.instance.setPreservePitch(h, PreservePitchMode.music);
      expect(
        SoLoud.instance.getPreservePitch(h),
        isTrue,
        reason: 'reset, set again',
      );
      expect(logged, isEmpty);
      await SoLoud.instance.stop(h);
    });

    test('with the render-ahead ring the voice keeps its pitch from the '
        'play', () async {
      SoLoud.instance.deinit();
      await SoLoud.instance.init(renderAheadFrames: 4096);
      SoLoud.instance.setGlobalVolume(0.1);
      final sound = await loadSine(duration: const Duration(seconds: 2));
      final bus = playingBus();
      for (final MapEntry(key: name, value: playWith) in plays.entries) {
        for (final mode in PreservePitchMode.values) {
          final h = playWith(sound, mode, bus);
          expect(
            SoLoud.instance.getPreservePitch(h),
            isTrue,
            reason: '$name, ${mode.name}',
          );
          await SoLoud.instance.stop(h);
        }
      }
    });
  });
}
