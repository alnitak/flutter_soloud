// Stops without a click: stop() with `fadeOut` and fadeVolume() with
// `thenStop`, with the real engine and generated sounds.
//
// A constant-level sound makes the mixer output equal to the gain of its
// voice, so a cut shows in the captured output as a step of the whole level
// and a fade as a ramp. The output is read with startMixerOutputStream.
//
// - stop() cuts the sound (the click); with fadeOut the output ramps to
//   silence over the fade time and the future completes at its end;
// - a voice that is not heard (paused, not started yet, at volume 0) and
//   every voice while the device is stopped are stopped at once;
// - the fade of stop() is not the volume of the voice: getVolume() does not
//   see it, and a setVolume() during it does not bring the sound back to be
//   cut at the end;
// - a second stop never makes the sound last longer;
// - a fade that cannot end, because the device stopped during it or the
//   engine was deinitialized, does not leave the future of stop() waiting;
// - a voice group; a voice beyond the active voice limit;
// - fadeVolume(thenStop: true) ends the voice at the end of the fade.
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

  // stop() gives up waiting for the voice to end 300 ms after the time it
  // should have ended, with a severe log: a future that completes that late
  // was left without its event.
  const withoutEvent = 250;

  /// Plays [sound] and waits until the mixer is reading it.
  Future<SoundHandle> playHeard({double volume = 1}) async {
    final handle = soloud.play(sound, volume: volume);
    final heard = await waitUntil(
      () => soloud.getPosition(handle) > const Duration(milliseconds: 100),
    );
    expect(heard, isTrue, reason: 'the voice does not advance');
    return handle;
  }

  /// The mixer output around [stop], which stops the voice of [sound] that
  /// is playing. A silent voice keeps the device mixing after it.
  Future<Float32List> outputAround(Future<void> Function() stop) async {
    final silence = await loadSilence();
    soloud.play(silence, looping: true);
    final capture = OutputRecorder();
    await capture.more(4096);
    await stop().timeout(timeout);
    await capture.more(8192);
    return capture.finish();
  }

  group('the output', () {
    test('stop() cuts the sound: a step of the whole level', () async {
      final handle = await playHeard();
      final out = await outputAround(() => soloud.stop(handle));
      final level = out.first.abs();
      expect(level, greaterThan(0.01), reason: 'the sound is not heard');
      expect(out.last, 0, reason: 'the sound still plays');
      expect(largestStep(out), greaterThan(level * 0.9));
    });

    test('stop() with fadeOut ramps to silence over the fade time', () async {
      final handle = await playHeard();
      final out = await outputAround(() => soloud.stop(handle, fadeOut: fade));
      final level = out.first.abs();
      expect(level, greaterThan(0.01), reason: 'the sound is not heard');
      expect(out.last, 0, reason: 'the sound still plays');

      final fadeFrames = fade.inMicroseconds * soloud.sampleRate ~/ 1000000;
      // A linear ramp changes by level / fadeFrames at each sample.
      expect(largestStep(out), lessThan(level * 2 / fadeFrames));
      final ramp = out.where((s) => s.abs() > level * 0.01 && s.abs() < level);
      expect(ramp.length, inInclusiveRange(fadeFrames * 0.9, fadeFrames));
    });

    test('setVolume() during the fade of stop() does not cut it', () async {
      final handle = await playHeard();
      const fadeOut = Duration(milliseconds: 200);
      final out = await outputAround(() async {
        final stopped = soloud.stop(handle, fadeOut: fadeOut);
        await Future<void>.delayed(const Duration(milliseconds: 50));
        expect(
          soloud.getVolume(handle),
          1,
          reason: 'the fade moved the volume of the voice',
        );
        soloud.setVolume(handle, 0.5);
        await stopped;
      });
      final level = out.first.abs();
      expect(level, greaterThan(0.01), reason: 'the sound is not heard');
      expect(out.last, 0, reason: 'the sound still plays');
      // The new volume is reached over one mix buffer, under a fade that
      // goes on to silence: a sound brought back to half its level and cut
      // there would step by half the level.
      expect(largestStep(out), lessThan(level * 0.05));
    });

    test('fadeVolume() with thenStop ramps to silence and stops', () async {
      final handle = await playHeard();
      final out = await outputAround(() async {
        soloud.fadeVolume(handle, 0, fade, thenStop: true);
        final ended = await waitUntil(
          () => !soloud.getIsValidVoiceHandle(handle),
        );
        expect(ended, isTrue, reason: 'the voice did not stop');
      });
      final level = out.first.abs();
      expect(level, greaterThan(0.01), reason: 'the sound is not heard');
      expect(out.last, 0, reason: 'the sound still plays');
      final fadeFrames = fade.inMicroseconds * soloud.sampleRate ~/ 1000000;
      expect(largestStep(out), lessThan(level * 2 / fadeFrames));
    });
  });

  group('stop() with fadeOut', () {
    test('completes when the fade has ended, with the event', () async {
      final handle = await playHeard();
      final events = <SoundEventType>[];
      final subscription = sound.soundEvents.listen((e) => events.add(e.event));

      const fadeOut = Duration(milliseconds: 300);
      final watch = Stopwatch()..start();
      final stopped = soloud.stop(handle, fadeOut: fadeOut);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      expect(sound.handles, {handle});
      await stopped.timeout(timeout);

      // The mixer runs ahead of the clock by the audio it has buffered.
      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(fadeOut.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
      expect(sound.handles, isEmpty);
      expect(events, [SoundEventType.handleIsNoMoreValid]);
      await subscription.cancel();
    });

    test('a negative fadeOut throws', () async {
      final handle = soloud.play(sound);
      expect(
        () => soloud.stop(handle, fadeOut: const Duration(milliseconds: -1)),
        throwsArgumentError,
      );
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });

    test('of a handle that has already ended completes', () async {
      final handle = soloud.play(sound);
      await soloud.stop(handle).timeout(timeout);
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: fade).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
    });

    const long = Duration(seconds: 3);

    test('a paused voice stops at once', () async {
      final handle = await playHeard();
      soloud.setPause(handle, true);
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: long).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice that has not started yet stops at once', () async {
      await playHeard();
      final handle = soloud.playScheduled(
        sound,
        soloud.getEngineTime() + const Duration(seconds: 5),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: long).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice at volume 0 stops at once', () async {
      final handle = await playHeard(volume: 0);
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: long).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice set to volume 0 while it plays stops at once', () async {
      final handle = await playHeard();
      soloud.setVolume(handle, 0);
      await Future<void>.delayed(const Duration(milliseconds: 100));
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: long).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a stop without fadeOut during the fade stops at once', () async {
      final handle = await playHeard();
      final watch = Stopwatch()..start();
      final first = soloud.stop(handle, fadeOut: long);
      await Future<void>.delayed(const Duration(milliseconds: 50));
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      final second = soloud.stop(handle);
      await Future.wait([first, second]).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(50 + withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
      expect(sound.handles, isEmpty);
    });

    test('a shorter fadeOut during the fade ends sooner', () async {
      final handle = await playHeard();
      final watch = Stopwatch()..start();
      final first = soloud.stop(handle, fadeOut: long);
      final second = soloud.stop(handle, fadeOut: fade);
      await Future.wait([first, second]).timeout(timeout);
      expect(
        watch.elapsedMilliseconds,
        lessThan(fade.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a longer fadeOut during the fade does not postpone', () async {
      final handle = await playHeard();
      const short = Duration(milliseconds: 100);
      final watch = Stopwatch()..start();
      final first = soloud.stop(handle, fadeOut: short);
      final second = soloud.stop(handle, fadeOut: long);
      await Future.wait([first, second]).timeout(timeout);
      expect(
        watch.elapsedMilliseconds,
        lessThan(short.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a scheduled stop is not postponed', () async {
      final handle = await playHeard();
      soloud.scheduleStop(handle, const Duration(milliseconds: 100));
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: long).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(100 + withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice group: each voice by its state', () async {
      final playing = [await playHeard(), await playHeard()];
      final paused = await playHeard();
      final other = await playHeard();
      soloud.setPause(paused, true);
      final group = soloud.createVoiceGroup();
      soloud.addVoicesToGroup(group, [...playing, paused]);

      const fadeOut = Duration(milliseconds: 300);
      final watch = Stopwatch()..start();
      final stopped = soloud.stop(group, fadeOut: fadeOut);
      expect(soloud.getIsValidVoiceHandle(paused), isFalse);
      expect(playing.every(soloud.getIsValidVoiceHandle), isTrue);
      await stopped.timeout(timeout);

      expect(watch.elapsedMilliseconds, greaterThan(150));
      expect(
        watch.elapsedMilliseconds,
        lessThan(fadeOut.inMilliseconds + withoutEvent),
      );
      expect(playing.any(soloud.getIsValidVoiceHandle), isFalse);
      // The voices it stopped are cleared from the sound; the one outside
      // the group plays on, at its volume.
      expect(sound.handles, {other});
      expect(soloud.getVolume(other), 1);

      // An empty group has nothing to wait for.
      watch.reset();
      await soloud.stop(group, fadeOut: fadeOut).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      soloud.destroyVoiceGroup(group);
    });

    test('the handle of a mixing bus', () async {
      final bus = soloud.createMixingBus();
      final busHandle = bus.playOnEngine();
      final voice = bus.play(sound);
      await waitUntil(
        () => soloud.getPosition(voice) > const Duration(milliseconds: 100),
      );

      final watch = Stopwatch()..start();
      await soloud.stop(busHandle, fadeOut: fade).timeout(timeout);
      expect(
        watch.elapsedMilliseconds,
        lessThan(fade.inMilliseconds + withoutEvent),
      );
      expect(soloud.getIsValidVoiceHandle(busHandle), isFalse);
      await soloud.stop(voice).timeout(timeout);
      await bus.dispose();
    });

    test('a voice beyond the active voice limit ends on time', () async {
      soloud.setMaxActiveVoiceCount(2);
      final handles = [
        for (var i = 0; i < 4; i++) soloud.play(sound, volume: 0.5),
      ];
      await waitUntil(
        () =>
            soloud.getPosition(handles.last) >
            const Duration(milliseconds: 100),
      );
      // Two voices are mixed and fade; the two beyond the limit are not
      // heard and end at once.
      const fadeOut = Duration(milliseconds: 200);
      final watch = Stopwatch()..start();
      await Future.wait([
        for (final handle in handles) soloud.stop(handle, fadeOut: fadeOut),
      ]).timeout(timeout);
      expect(
        watch.elapsedMilliseconds,
        lessThan(fadeOut.inMilliseconds + withoutEvent),
      );
      expect(handles.any(soloud.getIsValidVoiceHandle), isFalse);
    });
  });

  group('without a running device', () {
    test('stop() with fadeOut stops at once', () async {
      final handle = await playHeard();
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);

      final watch = Stopwatch()..start();
      await soloud
          .stop(handle, fadeOut: const Duration(seconds: 3))
          .timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(withoutEvent));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a fade the device stops during still ends the voice', () async {
      final handle = await playHeard();
      const fadeOut = Duration(milliseconds: 500);
      final watch = Stopwatch()..start();
      final stopped = soloud.stop(handle, fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);

      await stopped.timeout(timeout);
      expect(watch.elapsedMilliseconds, greaterThan(fadeOut.inMilliseconds));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
      expect(sound.handles, isEmpty);
    });

    test('a group fade the device stops during still ends', () async {
      final voices = [await playHeard(), await playHeard()];
      final group = soloud.createVoiceGroup();
      soloud.addVoicesToGroup(group, voices);
      const fadeOut = Duration(milliseconds: 500);
      final stopped = soloud.stop(group, fadeOut: fadeOut);
      await soloud.stopAudioDevice(force: true);
      expect(voices.every(soloud.getIsValidVoiceHandle), isTrue);

      await stopped.timeout(timeout);
      expect(voices.any(soloud.getIsValidVoiceHandle), isFalse);
      expect(sound.handles, isEmpty);
      soloud.destroyVoiceGroup(group);
    });
  });

  group('an engine deinitialized during the fade', () {
    // The voices end with the engine: nothing waits for the end of a fade
    // that will not come.
    const soon = Duration(seconds: 1);
    const fadeOut = Duration(seconds: 3);

    test('stop() with fadeOut completes', () async {
      final handle = await playHeard();
      final stopped = soloud.stop(handle, fadeOut: fadeOut);
      soloud.deinit();
      await stopped.timeout(soon);
    });

    test('stop() of a voice group with fadeOut completes', () async {
      final voices = [await playHeard(), await playHeard()];
      final group = soloud.createVoiceGroup();
      soloud.addVoicesToGroup(group, voices);
      final stopped = soloud.stop(group, fadeOut: fadeOut);
      soloud.deinit();
      await stopped.timeout(soon);
    });
  });

  group('fadeVolume() with thenStop', () {
    const fadeTime = Duration(milliseconds: 200);

    test(
      'stops the voice at the end of the fade, whatever the target',
      () async {
        for (final to in [0.0, 0.5]) {
          final handle = await playHeard();
          final watch = Stopwatch()..start();
          soloud.fadeVolume(handle, to, fadeTime, thenStop: true);
          expect(soloud.getIsValidVoiceHandle(handle), isTrue);
          final ended = await waitUntil(
            () => !soloud.getIsValidVoiceHandle(handle),
          );
          expect(ended, isTrue, reason: 'to $to: the voice did not stop');
          expect(watch.elapsedMilliseconds, greaterThan(100));
          expect(watch.elapsedMilliseconds, lessThan(1000));
          await waitUntil(() => sound.handles.isEmpty);
          expect(sound.handles, isEmpty);
        }
      },
    );

    test('without thenStop the voice plays on at the target', () async {
      final handle = await playHeard();
      soloud.fadeVolume(handle, 0, fadeTime);
      await waitUntil(() => soloud.getVolume(handle) == 0);
      expect(soloud.getVolume(handle), 0);
      await Future<void>.delayed(const Duration(milliseconds: 200));
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    });

    test('a fade time of zero stops at once', () async {
      final handle = await playHeard();
      soloud.fadeVolume(handle, 0, Duration.zero, thenStop: true);
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice group', () async {
      final voices = [await playHeard(), await playHeard()];
      final other = await playHeard();
      final group = soloud.createVoiceGroup();
      soloud
        ..addVoicesToGroup(group, voices)
        ..fadeVolume(group, 0, fadeTime, thenStop: true);
      final ended = await waitUntil(
        () => !voices.any(soloud.getIsValidVoiceHandle),
      );
      expect(ended, isTrue, reason: 'the voices did not stop');
      expect(soloud.getIsValidVoiceHandle(other), isTrue);
      soloud.destroyVoiceGroup(group);
    });

    test('a paused voice fades and stops after it resumes', () async {
      final handle = await playHeard();
      soloud
        ..setPause(handle, true)
        ..fadeVolume(handle, 0, fadeTime, thenStop: true);
      await Future<void>.delayed(const Duration(milliseconds: 500));
      expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      soloud.setPause(handle, false);
      final ended = await waitUntil(
        () => !soloud.getIsValidVoiceHandle(handle),
      );
      expect(ended, isTrue, reason: 'the voice did not stop');
    });

    test('a voice that has already ended is ignored', () async {
      final handle = soloud.play(sound);
      await soloud.stop(handle).timeout(timeout);
      soloud.fadeVolume(handle, 0, fadeTime, thenStop: true);
    });
  });
}
