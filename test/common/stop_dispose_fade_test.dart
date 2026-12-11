// Stopping and disposing several voices without a click: the `fadeOut` of
// stopAll(), stopAudioSource(), disposeSource(), disposeAllSources() and
// Bus.dispose(), with the real engine and generated sounds.
//
// A constant-level sound makes the mixer output equal to the gain of its
// voice, so a cut shows in the captured output as a step of the whole level
// and a fade as a ramp. The output is read with startMixerOutputStream.
//
// - with fadeOut the output ramps to silence over the fade time, and what
//   was asked (the stop, the dispose) happens at the end of the fade;
// - stopAll() and stopAudioSource() return at once and each voice emits its
//   event when it ends; the three disposes complete after the fade;
// - a voice that is not heard, and every voice while the device is stopped,
//   has nothing to fade: all happens at once;
// - a sound that fades out to be disposed is still loaded but cannot be
//   played, and a bus counts as disposed from the call;
// - a fade that cannot end (the device stopped during it) and an engine
//   deinitialized during it leave nothing waiting;
// - a dispose that arrives during the fade wins, and what is loaded or
//   created after it is not touched when the first call wakes up.
@Tags(['device'])
library;

import 'dart:async';
import 'dart:typed_data';

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:logging/logging.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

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
  });

  tearDown(() async {
    await logs.cancel();
    expect(
      severe.map((r) => '[${r.level}] ${r.message}'),
      isEmpty,
      reason: 'severe logs',
    );
  });

  const timeout = Duration(seconds: 5);
  const fade = Duration(milliseconds: 20);
  const longFade = Duration(milliseconds: 200);
  const neverEnding = Duration(seconds: 3);

  // What waits for a fade gives up 300 ms after the time it should have
  // ended: something that takes that long was left without its event.
  const withoutEvent = 250;

  /// Plays [source] and waits until the mixer is reading it.
  Future<SoundHandle> playHeard(
    AudioSource source, {
    double volume = 1,
    Bus? bus,
  }) async {
    final handle = bus == null
        ? soloud.play(source, volume: volume)
        : bus.play(source, volume: volume);
    final heard = await waitUntil(
      () => soloud.getPosition(handle) > const Duration(milliseconds: 100),
    );
    expect(heard, isTrue, reason: 'the voice does not advance');
    return handle;
  }

  /// The mixer output around [act]. Something must be playing after it too:
  /// the device stops mixing when idle.
  Future<Float32List> outputAround(Future<void> Function() act) async {
    final capture = OutputRecorder();
    await capture.more(4096);
    await act().timeout(timeout);
    await capture.more(8192);
    return capture.finish();
  }

  /// Expects in [out] a steady level that goes without a step, over [over],
  /// to the level [out] ends at: silence, unless [toSilence] is false.
  void expectFade(
    Float32List out, {
    Duration over = fade,
    bool toSilence = true,
  }) {
    final end = out.last.abs();
    final level = out.first.abs() - end;
    expect(level, greaterThan(0.01), reason: 'the sound is not heard');
    if (toSilence) expect(out.last, 0, reason: 'the sound still plays');
    final fadeFrames = over.inMicroseconds * soloud.sampleRate ~/ 1000000;
    // A linear ramp changes by level / fadeFrames at each sample.
    expect(largestStep(out), lessThan(level * 2 / fadeFrames));
    final ramp = out.where(
      (s) => s.abs() - end > level * 0.01 && s.abs() - end < level * 0.999,
    );
    expect(ramp.length, inInclusiveRange(fadeFrames * 0.9, fadeFrames));
  }

  /// The types of the events of [source], in order.
  List<SoundEventType> eventsOf(AudioSource source) {
    final events = <SoundEventType>[];
    source.soundEvents.listen((e) => events.add(e.event));
    return events;
  }

  /// Every play method refuses [source] as it does a disposed sound.
  void expectNotPlayable(AudioSource source) {
    final refused = throwsA(isA<SoLoudSoundHashNotFoundCppException>());
    expect(() => soloud.play(source), refused);
    expect(() => soloud.playClocked(source, Duration.zero), refused);
    expect(() => soloud.playScheduled(source, Duration.zero), refused);
    expect(() => soloud.play3d(source, 0, 0, 0), refused);
    expect(() => soloud.play3dClocked(source, Duration.zero, 0, 0, 0), refused);
    expect(
      () => soloud.play3dScheduled(source, Duration.zero, 0, 0, 0),
      refused,
    );
    // Each refusal is logged.
    expect(severe, hasLength(6));
    severe.clear();
  }

  const negative = Duration(milliseconds: -1);

  group('stopAll()', () {
    test(
      'without fadeOut cuts the sounds: a step of the whole level',
      () async {
        final silence = await loadSilence();
        await playHeard(sound);
        final out = await outputAround(() async {
          soloud
            ..stopAll()
            ..play(silence, looping: true);
        });
        final level = out.first.abs();
        expect(level, greaterThan(0.01), reason: 'the sound is not heard');
        expect(out.last, 0, reason: 'the sound still plays');
        expect(largestStep(out), greaterThan(level * 0.9));
      },
    );

    test('with fadeOut ramps every voice to silence, then they end', () async {
      final other = await loadTestSound(
        signal: TestSignal.dc,
        duration: const Duration(seconds: 10),
      );
      final silence = await loadSilence();
      final voices = [
        await playHeard(sound),
        await playHeard(other, volume: 0.5),
      ];
      late SoundHandle after;
      final out = await outputAround(() async {
        soloud.stopAll(fadeOut: fade);
        // It returns at once: the voices are still there.
        expect(voices.every(soloud.getIsValidVoiceHandle), isTrue);
        after = soloud.play(silence, looping: true);
      });
      expectFade(out);
      expect(voices.any(soloud.getIsValidVoiceHandle), isFalse);
      expect(sound.handles, isEmpty);
      expect(other.handles, isEmpty);
      // The sounds are still loaded, and what was played during the fade
      // was not stopped.
      expect(soloud.isValidAudioSource(sound), isTrue);
      expect(soloud.getIsValidVoiceHandle(after), isTrue);
    });

    test('each voice emits its event at the end of the fade', () async {
      final handle = await playHeard(sound);
      final events = eventsOf(sound);
      final watch = Stopwatch()..start();
      soloud.stopAll(fadeOut: longFade);
      await pumpEventQueue();
      expect(events, isEmpty);

      final ended = await waitUntil(() => events.isNotEmpty);
      expect(ended, isTrue, reason: 'no event');
      expect(events, [SoundEventType.handleIsNoMoreValid]);
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice that is not heard stops at once', () async {
      final paused = soloud.play(sound, paused: true);
      final heard = await playHeard(sound);
      soloud.stopAll(fadeOut: neverEnding);
      expect(soloud.getIsValidVoiceHandle(paused), isFalse);
      expect(soloud.getIsValidVoiceHandle(heard), isTrue);
    });

    test('without a running device stops at once', () async {
      final handle = await playHeard(sound);
      await soloud.stopAudioDevice(force: true);
      soloud.stopAll(fadeOut: neverEnding);
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a fade the device stops during still ends the voices', () async {
      final handle = await playHeard(sound);
      const fadeOut = Duration(milliseconds: 500);
      final watch = Stopwatch()..start();
      soloud.stopAll(fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);

      final ended = await waitUntil(
        () => !soloud.getIsValidVoiceHandle(handle),
      );
      expect(ended, isTrue, reason: 'the voice is still fading');
      expect(watch.elapsedMilliseconds, greaterThan(fadeOut.inMilliseconds));
      await waitUntil(() => sound.handles.isEmpty);
      expect(sound.handles, isEmpty);
    });

    test('a voice played during the fade is never stopped', () async {
      await playHeard(sound);
      soloud.stopAll(fadeOut: longFade);
      final after = soloud.play(sound);
      // Past the time a fade that did not end is cut.
      await Future<void>.delayed(longFade + const Duration(milliseconds: 450));
      expect(soloud.getIsValidVoiceHandle(after), isTrue);
      expect(sound.handles, {after});
    });

    test('a negative fadeOut throws', () async {
      final handle = await playHeard(sound);
      expect(() => soloud.stopAll(fadeOut: negative), throwsArgumentError);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });
  });

  group('stopAudioSource()', () {
    test(
      'with fadeOut ramps the voices of the sound, the others play on',
      () async {
        final other = await loadTestSound(
          signal: TestSignal.dc,
          duration: const Duration(seconds: 10),
        );
        final kept = await playHeard(other, volume: 0.25);
        final voices = [
          await playHeard(sound),
          await playHeard(sound, volume: 0.5),
        ];
        final out = await outputAround(() async {
          soloud.stopAudioSource(sound, fadeOut: fade);
          expect(voices.every(soloud.getIsValidVoiceHandle), isTrue);
        });
        expectFade(out, toSilence: false);
        expect(out.last.abs(), greaterThan(0.005));
        expect(voices.any(soloud.getIsValidVoiceHandle), isFalse);
        expect(sound.handles, isEmpty);
        expect(soloud.getIsValidVoiceHandle(kept), isTrue);
        expect(soloud.getVolume(kept), 0.25);
        // The sound is still loaded.
        expect(soloud.getIsValidVoiceHandle(soloud.play(sound)), isTrue);
      },
    );

    test('each voice emits its event at the end of the fade', () async {
      final handle = await playHeard(sound);
      final events = eventsOf(sound);
      final watch = Stopwatch()..start();
      soloud.stopAudioSource(sound, fadeOut: longFade);
      await pumpEventQueue();
      expect(events, isEmpty);

      final ended = await waitUntil(() => events.isNotEmpty);
      expect(ended, isTrue, reason: 'no event');
      expect(events, [SoundEventType.handleIsNoMoreValid]);
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice that is not heard stops at once', () async {
      final paused = soloud.play(sound, paused: true);
      final heard = await playHeard(sound);
      soloud.stopAudioSource(sound, fadeOut: neverEnding);
      expect(soloud.getIsValidVoiceHandle(paused), isFalse);
      expect(soloud.getIsValidVoiceHandle(heard), isTrue);
    });

    test('a fade the device stops during still ends the voices', () async {
      final handle = await playHeard(sound);
      const fadeOut = Duration(milliseconds: 500);
      final watch = Stopwatch()..start();
      soloud.stopAudioSource(sound, fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);

      final ended = await waitUntil(
        () => !soloud.getIsValidVoiceHandle(handle),
      );
      expect(ended, isTrue, reason: 'the voice is still fading');
      expect(watch.elapsedMilliseconds, greaterThan(fadeOut.inMilliseconds));
    });

    test('a negative fadeOut throws', () async {
      final handle = await playHeard(sound);
      expect(
        () => soloud.stopAudioSource(sound, fadeOut: negative),
        throwsArgumentError,
      );
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });
  });

  group('disposeSource()', () {
    test('with fadeOut ramps to silence, then disposes the sound', () async {
      soloud.play(await loadSilence(), looping: true);
      await playHeard(sound);
      await playHeard(sound, volume: 0.5);
      final events = eventsOf(sound);
      final out = await outputAround(
        () => soloud.disposeSource(sound, fadeOut: fade),
      );
      expectFade(out);
      expect(soloud.isValidAudioSource(sound), isFalse);
      expect(soloud.activeSounds, isNot(contains(sound)));
      // The voices ended by themselves, before the sound was disposed.
      expect(events, [
        SoundEventType.handleIsNoMoreValid,
        SoundEventType.handleIsNoMoreValid,
        SoundEventType.soundDisposed,
      ]);
    });

    test('the future completes at the end of the fade', () async {
      final handle = await playHeard(sound);
      final watch = Stopwatch()..start();
      final disposed = soloud.disposeSource(sound, fadeOut: longFade);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      await disposed.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
      expect(soloud.isValidAudioSource(sound), isFalse);
    });

    test('during the fade the sound is loaded but cannot be played', () async {
      final other = await loadSilence();
      await playHeard(sound);
      final disposed = soloud.disposeSource(sound, fadeOut: longFade);
      expect(soloud.isValidAudioSource(sound), isTrue);
      expectNotPlayable(sound);
      // Only that sound.
      expect(soloud.getIsValidVoiceHandle(soloud.play(other)), isTrue);

      await disposed.timeout(timeout);
      // As after the dispose.
      expectNotPlayable(sound);
    });

    test('a sound with no voice that is heard is disposed at once', () async {
      final idle = await loadSilence();
      soloud.play(sound, paused: true);
      final watch = Stopwatch()..start();
      await soloud.disposeSource(sound, fadeOut: neverEnding).timeout(timeout);
      await soloud.disposeSource(idle, fadeOut: neverEnding).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.isValidAudioSource(sound), isFalse);
      expect(soloud.isValidAudioSource(idle), isFalse);
    });

    test('without a running device disposes at once', () async {
      await playHeard(sound);
      await soloud.stopAudioDevice(force: true);
      final watch = Stopwatch()..start();
      await soloud.disposeSource(sound, fadeOut: neverEnding).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.isValidAudioSource(sound), isFalse);
    });

    test('a fade the device stops during still disposes the sound', () async {
      final handle = await playHeard(sound);
      const fadeOut = Duration(milliseconds: 500);
      final watch = Stopwatch()..start();
      final disposed = soloud.disposeSource(sound, fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);

      await disposed.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(fadeOut.inMilliseconds));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
      expect(soloud.isValidAudioSource(sound), isFalse);
    });

    test(
      'a dispose without fadeOut during the fade disposes at once',
      () async {
        final handle = await playHeard(sound);
        final events = eventsOf(sound);
        final watch = Stopwatch()..start();
        final fading = soloud.disposeSource(sound, fadeOut: neverEnding);
        await soloud.disposeSource(sound).timeout(timeout);
        expect(soloud.getIsValidVoiceHandle(handle), isFalse);
        expect(soloud.isValidAudioSource(sound), isFalse);

        // The first call has nothing left to wait for.
        await fading.timeout(timeout);
        expect(watch.elapsedMilliseconds, lessThan(1000));
        await pumpEventQueue();
        expect(
          events.where((e) => e == SoundEventType.soundDisposed),
          hasLength(1),
        );
      },
    );

    test('a sound loaded with the same name during the fade is kept', () async {
      final bytes = wavBytes(
        signal: TestSignal.dc,
        duration: const Duration(seconds: 10),
      );
      final first = await soloud.loadMem('same_name.wav', bytes);
      await playHeard(first);
      final fading = soloud.disposeSource(first, fadeOut: neverEnding);
      await soloud.disposeSource(first).timeout(timeout);
      // On the native platforms a name gives the same hash again.
      final second = await soloud.loadMem('same_name.wav', bytes);

      // The first call wakes up to a hash that is no longer its sound's.
      await fading.timeout(timeout);
      expect(soloud.isValidAudioSource(second), isTrue);
      expect(soloud.getIsValidVoiceHandle(soloud.play(second)), isTrue);
    });

    test('a negative fadeOut throws', () async {
      await expectLater(
        soloud.disposeSource(sound, fadeOut: negative),
        throwsArgumentError,
      );
      expect(soloud.isValidAudioSource(sound), isTrue);
    });
  });

  group('disposeAllSources()', () {
    test('with fadeOut ramps to silence, then disposes every sound', () async {
      final other = await loadTestSound(
        signal: TestSignal.dc,
        duration: const Duration(seconds: 10),
      );
      await playHeard(sound);
      await playHeard(other, volume: 0.5);
      final events = eventsOf(sound);
      final out = await outputAround(() async {
        await soloud.disposeAllSources(fadeOut: fade);
        expect(soloud.activeSounds, isEmpty);
        // The device stopped with the last voice: this starts it again.
        soloud.play(await loadSilence(), looping: true);
      });
      expectFade(out);
      expect(soloud.isValidAudioSource(sound), isFalse);
      expect(soloud.isValidAudioSource(other), isFalse);
      expect(events, [
        SoundEventType.handleIsNoMoreValid,
        SoundEventType.soundDisposed,
      ]);
    });

    test('the future completes at the end of the fade', () async {
      final handle = await playHeard(sound);
      final watch = Stopwatch()..start();
      final disposed = soloud.disposeAllSources(fadeOut: longFade);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      await disposed.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + withoutEvent),
      );
      expect(soloud.activeSounds, isEmpty);
    });

    test('during the fade no sound can be played', () async {
      final other = await loadSilence();
      await playHeard(sound);
      final disposed = soloud.disposeAllSources(fadeOut: longFade);
      expectNotPlayable(sound);
      expectNotPlayable(other);
      // Also one loaded meanwhile, which is disposed with the others.
      final late = await loadSilence();
      expectNotPlayable(late);

      await disposed.timeout(timeout);
      expect(soloud.activeSounds, isEmpty);
      expect(soloud.isValidAudioSource(late), isFalse);
      // Sounds can be loaded and played again.
      final next = await loadSilence();
      expect(soloud.getIsValidVoiceHandle(soloud.play(next)), isTrue);
    });

    test('the voice of a bus fades too', () async {
      final bus = soloud.createMixingBus();
      final busHandle = bus.playOnEngine();
      await playHeard(sound, bus: bus);
      final watch = Stopwatch()..start();
      await soloud.disposeAllSources(fadeOut: longFade).timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + withoutEvent),
      );
      // As without a fade: the bus is left, its voice is stopped.
      expect(soloud.getIsValidVoiceHandle(busHandle), isFalse);
      await bus.dispose();
    });

    test('with nothing that is heard disposes at once', () async {
      soloud.play(sound, paused: true);
      final watch = Stopwatch()..start();
      await soloud.disposeAllSources(fadeOut: neverEnding).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.activeSounds, isEmpty);
    });

    test('a fade the device stops during still disposes the sounds', () async {
      await playHeard(sound);
      const fadeOut = Duration(milliseconds: 500);
      final watch = Stopwatch()..start();
      final disposed = soloud.disposeAllSources(fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      await disposed.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(fadeOut.inMilliseconds));
      expect(soloud.activeSounds, isEmpty);
    });

    test('a sound loaded after a dispose during the fade is kept', () async {
      await playHeard(sound);
      final fading = soloud.disposeAllSources(fadeOut: neverEnding);
      await soloud.disposeAllSources().timeout(timeout);
      expect(soloud.activeSounds, isEmpty);
      final next = await loadSilence();

      // The first call wakes up to sounds that are not the ones it faded.
      await fading.timeout(timeout);
      expect(soloud.isValidAudioSource(next), isTrue);
      expect(soloud.getIsValidVoiceHandle(soloud.play(next)), isTrue);
    });

    test('a negative fadeOut throws', () async {
      await expectLater(
        soloud.disposeAllSources(fadeOut: negative),
        throwsArgumentError,
      );
      expect(soloud.isValidAudioSource(sound), isTrue);
    });
  });

  group('Bus.dispose()', () {
    test('with fadeOut ramps the bus to silence, then destroys it', () async {
      soloud.play(await loadSilence(), looping: true);
      final bus = soloud.createMixingBus();
      final busHandle = bus.playOnEngine();
      final voices = [
        await playHeard(sound, bus: bus),
        await playHeard(sound, volume: 0.5, bus: bus),
      ];
      final out = await outputAround(() => bus.dispose(fadeOut: fade));
      expectFade(out);
      expect(Buses().buses, isNot(contains(bus)));
      expect(bus.isActive, isFalse);
      expect(soloud.getIsValidVoiceHandle(busHandle), isFalse);
      expect(voices.any(soloud.getIsValidVoiceHandle), isFalse);
      // The sound is not disposed with the bus.
      expect(soloud.getIsValidVoiceHandle(soloud.play(sound)), isTrue);
    });

    test('the bus counts as disposed from the call', () async {
      final bus = soloud.createMixingBus();
      final busHandle = bus.playOnEngine();
      final voice = await playHeard(sound, bus: bus);
      final watch = Stopwatch()..start();
      final disposed = bus.dispose(fadeOut: longFade);

      final isDisposed = throwsA(isA<SoLoudBusDisposedDartException>());
      expect(() => bus.play(sound), isDisposed);
      expect(bus.playOnEngine, isDisposed);
      expect(bus.dispose, isDisposed);
      // Its sounds still play, under the fade.
      expect(soloud.getIsValidVoiceHandle(busHandle), isTrue);
      expect(soloud.getIsValidVoiceHandle(voice), isTrue);

      await disposed.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(voice), isFalse);
      expect(Buses().buses, isNot(contains(bus)));
    });

    test('without fadeOut it is destroyed before the call returns', () async {
      final bus = soloud.createMixingBus()..playOnEngine();
      final voice = await playHeard(sound, bus: bus);
      unawaited(bus.dispose());
      expect(Buses().buses, isNot(contains(bus)));
      expect(bus.isActive, isFalse);
      expect(soloud.getIsValidVoiceHandle(voice), isFalse);
      expect(bus.dispose, throwsA(isA<SoLoudBusDisposedDartException>()));
    });

    test('a bus that does not play has nothing to fade out', () async {
      final neverPlayed = soloud.createMixingBus();
      unawaited(neverPlayed.dispose(fadeOut: neverEnding));
      expect(Buses().buses, isNot(contains(neverPlayed)));

      // Its voice was stopped.
      final stopped = soloud.createMixingBus();
      await soloud.stop(stopped.playOnEngine()).timeout(timeout);
      final watch = Stopwatch()..start();
      await stopped.dispose(fadeOut: neverEnding).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(Buses().buses, isNot(contains(stopped)));

      // Its voice is paused.
      final paused = soloud.createMixingBus()..playOnEngine(paused: true);
      watch.reset();
      await paused.dispose(fadeOut: neverEnding).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(Buses().buses, isNot(contains(paused)));
    });

    test('a fade the device stops during still destroys the bus', () async {
      final bus = soloud.createMixingBus()..playOnEngine();
      final voice = await playHeard(sound, bus: bus);
      const fadeOut = Duration(milliseconds: 500);
      final watch = Stopwatch()..start();
      final disposed = bus.dispose(fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getIsValidVoiceHandle(voice), isTrue);

      await disposed.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(fadeOut.inMilliseconds));
      expect(soloud.getIsValidVoiceHandle(voice), isFalse);
      expect(Buses().buses, isNot(contains(bus)));
    });

    test('a negative fadeOut throws at the call', () async {
      final bus = soloud.createMixingBus()..playOnEngine();
      expect(() => bus.dispose(fadeOut: negative), throwsArgumentError);
      expect(Buses().buses, contains(bus));
      await bus.dispose();
    });
  });

  group('an engine deinitialized during the fade', () {
    // Nothing is left waiting for the end of a fade that will not come.
    const soon = Duration(seconds: 1);

    test('disposeSource() completes', () async {
      await playHeard(sound);
      final disposed = soloud.disposeSource(sound, fadeOut: neverEnding);
      soloud.deinit();
      await disposed.timeout(soon);
    });

    test('disposeAllSources() completes', () async {
      await playHeard(sound);
      final disposed = soloud.disposeAllSources(fadeOut: neverEnding);
      soloud.deinit();
      await disposed.timeout(soon);
    });

    test(
      'Bus.dispose() completes, and the next engine is not touched',
      () async {
        final bus = soloud.createMixingBus()..playOnEngine();
        await playHeard(sound, bus: bus);
        final disposed = bus.dispose(fadeOut: neverEnding);
        soloud.deinit();
        await initTestEngine();
        // The new engine numbers its buses from 1 again.
        final next = soloud.createMixingBus();
        expect(next.busId, bus.busId);

        await disposed.timeout(soon);
        expect(Buses().buses, [next]);
        expect(next.playOnEngine().isError, isFalse);
        await next.dispose();
      },
    );

    test('the voices of stopAll() are not cut in the next engine', () async {
      await playHeard(sound);
      soloud
        ..stopAll(fadeOut: longFade)
        ..deinit();
      await initTestEngine();
      final next = await loadTestSound(
        signal: TestSignal.dc,
        duration: const Duration(seconds: 10),
      );
      // The first voice of an engine has the handle the first voice of the
      // engine before it had.
      final handle = soloud.play(next);
      await Future<void>.delayed(longFade + const Duration(milliseconds: 450));
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });
  });
}
