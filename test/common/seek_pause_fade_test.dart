// A seek and a pause without a click: seek(), setPause() and pauseSwitch()
// with `fade`, with the real engine and generated sounds.
//
// The sound is a level that rises in a straight line over ten seconds, so
// the mixer output tells where the voice is: a seek shows as a step between
// the levels of the two positions, a pause as a step down to silence, and a
// fade as a ramp. The output is read with startMixerOutputStream.
//
// - seek() cuts (the click); with fade the output ramps to silence, the
//   sound is moved and it ramps back; the future completes when the sound
//   has been moved, and getPosition() keeps the old position until then;
// - seeks that arrive during the fade out move the sound once, to the last
//   position; a sound that is not heard is moved at once; one that ends or
//   is stopped during the fade out is not moved, and the future says so;
// - a fade out that cannot end, because the device stopped during it, does
//   not leave the future of seek() waiting;
// - setPause() with fade ramps to silence before the pause and back from it
//   at the resume; getPause() is the state asked for; a resume during the
//   fade turns it back; pauseSwitch() does the same;
// - a seek of a sound that is fading to its pause waits for the pause;
// - a sound at another rate than the engine's, which a seek or a pause
//   finds in the middle of a block of its source, fades the same.
@Tags(['device'])
library;

import 'dart:async';
import 'dart:math' as math;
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

  const length = Duration(seconds: 10);
  const amplitude = 0.5;
  const globalVolume = 0.1;

  /// The output level of [sound] at [position]: a mono sound in the middle
  /// of a stereo output is at the square root of one half in each channel.
  double levelAt(Duration position) =>
      amplitude *
      globalVolume *
      math.sqrt1_2 *
      position.inMicroseconds /
      length.inMicroseconds;

  setUp(() async {
    severe.clear();
    logs = Logger.root.onRecord.listen((r) {
      if (r.level >= Level.SEVERE) severe.add(r);
    });
    sound = await loadTestSound(signal: TestSignal.ramp, duration: length);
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
  const longFade = Duration(milliseconds: 300);
  const early = Duration(seconds: 4);
  const late_ = Duration(seconds: 8);

  // The largest step a fade may make at these levels: a cut between two of
  // the positions used here is more than ten times as large.
  final rampStep = levelAt(late_) * 0.05;

  // seek() gives up waiting for a fade out 300 ms after it should have
  // ended.
  const giveUp = 300;

  /// Plays [of] ([sound] when omitted) from [from] and waits until the mixer
  /// is reading it.
  Future<SoundHandle> playHeard({
    Duration from = early,
    AudioSource? of,
  }) async {
    final handle = soloud.play(of ?? sound, paused: true);
    await soloud.seek(handle, from);
    soloud.setPause(handle, false);
    final heard = await waitUntil(
      () =>
          soloud.getPosition(handle) > from + const Duration(milliseconds: 100),
    );
    expect(heard, isTrue, reason: 'the voice does not advance');
    return handle;
  }

  /// [moved] fails as a seek of a sound that has ended does.
  Future<void> expectNotMoved(Future<void> moved) => expectLater(
    moved.timeout(timeout),
    throwsA(isA<SoLoudInvalidParameterException>()),
  );

  /// The mixer output around [action]. A silent voice keeps the device
  /// mixing whatever [action] does to the others.
  Future<Float32List> outputAround(Future<void> Function() action) async {
    final silence = await loadSilence();
    soloud.play(silence, looping: true);
    final recorder = OutputRecorder();
    await recorder.more(4096);
    await action().timeout(timeout);
    await recorder.more(8192);
    return recorder.finish();
  }

  /// [position] is [expected], give or take what plays in [within].
  void expectAt(
    Duration position,
    Duration expected, {
    Duration within = const Duration(milliseconds: 400),
    String? reason,
  }) {
    expect(
      position.inMilliseconds,
      inInclusiveRange(
        expected.inMilliseconds - 5,
        expected.inMilliseconds + within.inMilliseconds,
      ),
      reason: reason,
    );
  }

  group('the output', () {
    test('seek() cuts the sound: a step between the two levels', () async {
      final handle = await playHeard();
      final out = await outputAround(() => soloud.seek(handle, late_));
      expect(
        largestStep(out),
        greaterThan((levelAt(late_) - levelAt(early)) * 0.8),
      );
    });

    test('seek() with fade ramps to silence, moves and ramps back', () async {
      final handle = await playHeard();
      final out = await outputAround(
        () => soloud.seek(handle, late_, fade: fade),
      );
      expect(largestStep(out), lessThan(rampStep));
      expect(out.first, closeTo(levelAt(early), levelAt(early) * 0.2));
      expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
      expect(
        out.where((s) => s == 0).length,
        greaterThan(0),
        reason: 'the sound was not silent when it was moved',
      );
      expectAt(soloud.getPosition(handle), late_, within: timeout);
    });

    test('setPause() cuts the sound: a step of the level', () async {
      final handle = await playHeard(from: late_);
      final out = await outputAround(() async {
        soloud.setPause(handle, true);
      });
      expect(largestStep(out), greaterThan(levelAt(late_) * 0.8));
    });

    test('setPause() with fade ramps to silence and back', () async {
      final handle = await playHeard(from: late_);
      final out = await outputAround(() async {
        soloud.setPause(handle, true, fade: fade);
        await Future<void>.delayed(const Duration(milliseconds: 150));
        soloud.setPause(handle, false, fade: fade);
      });
      expect(largestStep(out), lessThan(rampStep));
      expect(out.where((s) => s == 0).length, greaterThan(1000));
      expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
    });
  });

  // The mixer reads a source 512 frames at a time. A sound at the rate of
  // the engine is at the end of a block whenever a mix call ends, with the
  // buffer sizes of these tests; one at another rate is in the middle of a
  // block nearly always. What is left of that block is audio from before a
  // seek, and what a paused voice has still to play. The native declick
  // test places the seek and the pause frame by frame.
  group('a sound at another rate than the engine', () {
    const shortFade = Duration(milliseconds: 5);
    late AudioSource other;

    setUp(() async {
      other = await loadTestSound(
        signal: TestSignal.ramp,
        duration: length,
        sampleRate: 48000,
      );
    });

    test('seek() with fade: only the new position fades in', () async {
      final handle = await playHeard(of: other);
      final out = await outputAround(
        () => soloud.seek(handle, late_, fade: shortFade),
      );
      expect(largestStep(out), lessThan(rampStep));
      expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
    });

    test('setPause() with fade: the resume fades in from silence', () async {
      final handle = await playHeard(from: late_, of: other);
      final out = await outputAround(() async {
        soloud.setPause(handle, true, fade: shortFade);
        // Long enough for the mixer to take the paused voice out of the
        // mix.
        await Future<void>.delayed(const Duration(milliseconds: 500));
        soloud.setPause(handle, false, fade: shortFade);
      });
      expect(largestStep(out), lessThan(rampStep));
      expect(out.where((s) => s == 0).length, greaterThan(1000));
      expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
    });
  });

  group('seek() with fade', () {
    test('completes when the sound has been moved', () async {
      final handle = await playHeard();
      final watch = Stopwatch()..start();
      final moved = soloud.seek(handle, late_, fade: longFade);
      // Still where it was, moving on.
      expectAt(soloud.getPosition(handle), early, reason: 'moved at once');
      await moved.timeout(timeout);
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + giveUp),
      );
      expectAt(soloud.getPosition(handle), late_);
      expect(soloud.getPause(handle), isFalse);
      expect(soloud.getVolume(handle), 1);
    });

    test('without fade the sound is moved before seek() returns', () async {
      final handle = await playHeard();
      final moved = soloud.seek(handle, late_);
      expectAt(soloud.getPosition(handle), late_);
      await moved.timeout(const Duration(milliseconds: 50));
    });

    test('a negative fade throws', () async {
      final handle = soloud.play(sound);
      expect(
        () =>
            soloud.seek(handle, late_, fade: const Duration(milliseconds: -1)),
        throwsArgumentError,
      );
    });

    test('a handle that cannot be seeked throws at once', () async {
      expect(
        () => soloud.seek(const SoundHandle.error(), late_, fade: fade),
        throwsA(isA<SoLoudInvalidParameterException>()),
      );
      final waveform = await soloud.loadWaveform(WaveForm.sin, false, 0.25, 0);
      final handle = soloud.play(waveform);
      expect(
        () => soloud.seek(handle, late_, fade: fade),
        throwsA(isA<SoLoudInvalidParameterException>()),
      );
      severe.clear();
    });

    test(
      'seeks during the fade out move the sound once, to the last',
      () async {
        final handle = await playHeard();
        const first = Duration(seconds: 6);
        const second = Duration(seconds: 2);
        final out = await outputAround(() async {
          final a = soloud.seek(handle, first, fade: longFade);
          await Future<void>.delayed(const Duration(milliseconds: 30));
          final b = soloud.seek(handle, second, fade: longFade);
          final c = soloud.seek(handle, late_);
          expectAt(soloud.getPosition(handle), early, reason: 'moved at once');
          await Future.wait([a, b, c]);
          expectAt(soloud.getPosition(handle), late_);
          // The fade back in.
          await Future<void>.delayed(longFade);
        });
        expect(largestStep(out), lessThan(rampStep));
        expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
      },
    );

    test('a seek during the fade in turns it back', () async {
      final handle = await playHeard();
      final out = await outputAround(() async {
        await soloud.seek(handle, late_, fade: longFade);
        await Future<void>.delayed(const Duration(milliseconds: 100));
        await soloud.seek(handle, early, fade: longFade);
        expectAt(soloud.getPosition(handle), early);
      });
      expect(largestStep(out), lessThan(rampStep));
    });

    test(
      'a paused sound is moved at once and fades in when it resumes',
      () async {
        final handle = await playHeard();
        soloud.setPause(handle, true);
        final out = await outputAround(() async {
          final moved = soloud.seek(handle, late_, fade: fade);
          expect(soloud.getPosition(handle), late_);
          await moved;
          soloud.setPause(handle, false);
        });
        expect(largestStep(out), lessThan(rampStep));
        expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
      },
    );

    test('a sound at volume 0 is moved at once', () async {
      final handle = await playHeard();
      soloud.setVolume(handle, 0);
      await Future<void>.delayed(const Duration(milliseconds: 100));
      final moved = soloud.seek(handle, late_, fade: longFade);
      expectAt(soloud.getPosition(handle), late_);
      await moved.timeout(const Duration(milliseconds: 50));
    });

    test('a sound that ends during the fade out is not moved', () async {
      final handle = await playHeard(
        from: length - const Duration(milliseconds: 250),
      );
      final first = soloud.seek(handle, late_, fade: longFade);
      final last = soloud.seek(handle, early, fade: longFade);
      await Future.wait([expectNotMoved(first), expectNotMoved(last)]);
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a seek nobody waits for fails quietly', () async {
      final handle = await playHeard();
      unawaited(soloud.seek(handle, late_, fade: longFade));
      await soloud.stop(handle);
      // An error that nobody handles fails the test.
      await Future<void>.delayed(longFade * 2);
    });

    test('a sound stopped during the fade out is not moved', () async {
      final handle = await playHeard();
      final moved = soloud.seek(handle, late_, fade: longFade);
      await soloud.stop(handle);
      await expectNotMoved(moved);
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('stop() with fadeOut during the fade out keeps its end', () async {
      final handle = await playHeard();
      // Long enough for the sound to have stopped, also on a busy machine.
      final moved = soloud.seek(handle, late_, fade: longFade * 3);
      final watch = Stopwatch()..start();
      await soloud.stop(handle, fadeOut: fade).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(fade.inMilliseconds + giveUp));
      await expectNotMoved(moved);
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('a voice group', () async {
      final voices = [await playHeard(), await playHeard()];
      final group = soloud.createVoiceGroup();
      soloud.addVoicesToGroup(group, voices);
      final out = await outputAround(
        () => soloud.seek(group, late_, fade: fade),
      );
      expect(largestStep(out), lessThan(rampStep * 2));
      for (final voice in voices) {
        expectAt(soloud.getPosition(voice), late_, within: timeout);
      }
      soloud.destroyVoiceGroup(group);
    });

    test('deinit() during the fade out completes the future', () async {
      final handle = await playHeard();
      final moved = soloud.seek(handle, late_, fade: longFade);
      soloud.deinit();
      await moved.timeout(timeout);
    });
  });

  group('seek() without a running device', () {
    test('with fade the sound is moved at once', () async {
      final handle = await playHeard();
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      final moved = soloud.seek(handle, late_, fade: longFade);
      expect(soloud.getPosition(handle), late_);
      await moved.timeout(const Duration(milliseconds: 50));
    });

    test('a fade out the device stops during still moves the sound', () async {
      final handle = await playHeard();
      final watch = Stopwatch()..start();
      final moved = soloud.seek(handle, late_, fade: longFade);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      await moved.timeout(timeout);
      expect(
        watch.elapsedMilliseconds,
        lessThan(longFade.inMilliseconds + giveUp + 250),
      );
      expect(soloud.getPosition(handle), late_);
    });
  });

  group('setPause() with fade', () {
    test(
      'getPause() is true at once, the sound stops after the fade',
      () async {
        final handle = await playHeard();
        final before = soloud.getPosition(handle);
        soloud.setPause(handle, true, fade: longFade);
        expect(soloud.getPause(handle), isTrue);
        await Future<void>.delayed(const Duration(milliseconds: 100));
        expect(
          soloud.getPosition(handle),
          greaterThan(before),
          reason: 'the sound does not play during its fade',
        );

        await Future<void>.delayed(
          longFade + const Duration(milliseconds: 200),
        );
        final paused = soloud.getPosition(handle);
        await Future<void>.delayed(const Duration(milliseconds: 150));
        expect(soloud.getPosition(handle), paused, reason: 'not paused');
        expect(soloud.getPause(handle), isTrue);
        expect(soloud.getIsValidVoiceHandle(handle), isTrue);
        expect(soloud.getVolume(handle), 1);

        soloud.setPause(handle, false, fade: fade);
        expect(soloud.getPause(handle), isFalse);
        final resumed = await waitUntil(
          () => soloud.getPosition(handle) > paused,
        );
        expect(resumed, isTrue, reason: 'the sound did not resume');
      },
    );

    test('a negative fade throws', () async {
      final handle = soloud.play(sound);
      const negative = Duration(milliseconds: -1);
      expect(
        () => soloud.setPause(handle, true, fade: negative),
        throwsArgumentError,
      );
      expect(
        () => soloud.pauseSwitch(handle, fade: negative),
        throwsArgumentError,
      );
    });

    test('a handle that is not valid throws', () async {
      expect(
        () => soloud.setPause(const SoundHandle.error(), true, fade: fade),
        throwsA(isA<SoLoudSoundHandleNotFoundCppException>()),
      );
      expect(
        () => soloud.pauseSwitch(const SoundHandle.error(), fade: fade),
        throwsA(isA<SoLoudSoundHandleNotFoundCppException>()),
      );
      severe.clear();
    });

    test('a resume during the fade turns it back: no pause', () async {
      final handle = await playHeard(from: late_);
      final out = await outputAround(() async {
        soloud.setPause(handle, true, fade: longFade);
        await Future<void>.delayed(const Duration(milliseconds: 100));
        soloud.setPause(handle, false, fade: longFade);
        expect(soloud.getPause(handle), isFalse);
        await Future<void>.delayed(longFade);
      });
      expect(largestStep(out), lessThan(rampStep));
      expect(
        out.where((s) => s == 0).length,
        0,
        reason: 'the sound went silent',
      );
      expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
    });

    test('a pause without fade during the fade pauses at once', () async {
      final handle = await playHeard();
      soloud.setPause(handle, true, fade: const Duration(seconds: 3));
      await Future<void>.delayed(const Duration(milliseconds: 100));
      soloud.setPause(handle, true);
      await Future<void>.delayed(const Duration(milliseconds: 100));
      final paused = soloud.getPosition(handle);
      await Future<void>.delayed(const Duration(milliseconds: 150));
      expect(soloud.getPosition(handle), paused, reason: 'not paused');
    });

    test('a sound at volume 0 is paused at once', () async {
      final handle = await playHeard();
      soloud.setVolume(handle, 0);
      await Future<void>.delayed(const Duration(milliseconds: 100));
      soloud.setPause(handle, true, fade: const Duration(seconds: 3));
      await Future<void>.delayed(const Duration(milliseconds: 100));
      final paused = soloud.getPosition(handle);
      await Future<void>.delayed(const Duration(milliseconds: 150));
      expect(soloud.getPosition(handle), paused, reason: 'not paused');
    });

    test('without a running device the pause is immediate', () async {
      final handle = await playHeard();
      await soloud.stopAudioDevice(force: true);
      soloud.setPause(handle, true, fade: const Duration(seconds: 3));
      expect(soloud.getPause(handle), isTrue);
      // Nothing is left fading: a seek without fade is not made to wait.
      await soloud.seek(handle, late_);
      expect(soloud.getPosition(handle), late_);
    });

    test('pauseSwitch() with fade pauses, and resumes', () async {
      final handle = await playHeard(from: late_);
      final out = await outputAround(() async {
        soloud.pauseSwitch(handle, fade: fade);
        expect(soloud.getPause(handle), isTrue);
        await Future<void>.delayed(const Duration(milliseconds: 250));
        final paused = soloud.getPosition(handle);
        await Future<void>.delayed(const Duration(milliseconds: 100));
        expect(soloud.getPosition(handle), paused, reason: 'not paused');
        soloud.pauseSwitch(handle, fade: fade);
        expect(soloud.getPause(handle), isFalse);
      });
      expect(largestStep(out), lessThan(rampStep));
      expect(out.last, closeTo(levelAt(late_), levelAt(late_) * 0.2));
    });

    test('a voice group', () async {
      final voices = [
        await playHeard(from: late_),
        await playHeard(from: late_),
      ];
      final group = soloud.createVoiceGroup();
      soloud.addVoicesToGroup(group, voices);
      final out = await outputAround(() async {
        soloud.setPause(group, true, fade: fade);
        expect(voices.every(soloud.getPause), isTrue);
        await Future<void>.delayed(const Duration(milliseconds: 250));
        soloud.setPause(group, false, fade: fade);
        expect(voices.any(soloud.getPause), isFalse);
      });
      expect(largestStep(out), lessThan(rampStep * 2));
      soloud.destroyVoiceGroup(group);
    });

    test('the handle of a mixing bus, as a pause menu does', () async {
      final bus = soloud.createMixingBus()..playOnEngine();
      final busHandle = bus.soundHandle!;
      final handle = bus.play(sound, paused: true);
      await soloud.seek(handle, late_);
      soloud.setPause(handle, false);
      final heard = await waitUntil(
        () =>
            soloud.getPosition(handle) >
            late_ + const Duration(milliseconds: 100),
      );
      expect(heard, isTrue, reason: 'the voice of the bus does not advance');

      final out = await outputAround(() async {
        soloud.setPause(busHandle, true, fade: fade);
        expect(soloud.getPause(busHandle), isTrue);
        await Future<void>.delayed(const Duration(milliseconds: 150));
        final paused = soloud.getPosition(handle);
        await Future<void>.delayed(const Duration(milliseconds: 100));
        expect(
          soloud.getPosition(handle),
          paused,
          reason: 'the voice of a paused bus moves on',
        );
        soloud.setPause(busHandle, false, fade: fade);
        expect(soloud.getPause(busHandle), isFalse);
      });
      final level = levelAt(late_);
      expect(largestStep(out), lessThan(rampStep));
      expect(out.first, closeTo(level, level * 0.2));
      expect(out.last, closeTo(level, level * 0.2));
      expect(out.reduce(math.min), lessThan(level * 0.01));
      await bus.dispose();
    });

    test('stop() during the fade ends the sound', () async {
      final handle = await playHeard();
      soloud.setPause(handle, true, fade: longFade);
      await soloud.stop(handle, fadeOut: fade).timeout(timeout);
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });
  });

  // A buffer stream that runs out of data is paused by the mixer until more
  // arrives. When that happens during the fade of a pause the user asked
  // for, the pause is the user's: new data must not resume the sound.
  test('a buffer stream that runs dry during the fade stays paused', () async {
    Uint8List pcm(double seconds) {
      final frames = (24000 * seconds).toInt();
      final bytes = ByteData(frames * 2);
      for (var i = 0; i < frames; i++) {
        bytes.setInt16(i * 2, 8000, Endian.little);
      }
      return bytes.buffer.asUint8List();
    }

    final stream = soloud.setBufferStream(bufferingTimeNeeds: 0.2);
    soloud.addAudioDataStream(stream, pcm(0.6));
    final handle = soloud.play(stream);
    final heard = await waitUntil(
      () => soloud.getPosition(handle) > const Duration(milliseconds: 150),
    );
    expect(heard, isTrue, reason: 'the stream does not play');

    // The data ends before this fade does.
    soloud.setPause(handle, true, fade: const Duration(seconds: 2));
    expect(soloud.getPause(handle), isTrue);
    await Future<void>.delayed(const Duration(milliseconds: 700));
    soloud.addAudioDataStream(stream, pcm(2));
    await Future<void>.delayed(const Duration(milliseconds: 300));
    final position = soloud.getPosition(handle);
    await Future<void>.delayed(const Duration(milliseconds: 200));
    expect(
      soloud.getPosition(handle),
      position,
      reason: 'new data resumed a sound the user paused',
    );
    expect(soloud.getPause(handle), isTrue);

    soloud.setPause(handle, false, fade: fade);
    final resumed = await waitUntil(
      () => soloud.getPosition(handle) > position,
    );
    expect(resumed, isTrue, reason: 'the stream did not resume');
  });

  group('a seek of a sound that is fading to its pause', () {
    test('without fade waits for the pause', () async {
      final handle = await playHeard(from: late_);
      final out = await outputAround(() async {
        soloud.setPause(handle, true, fade: longFade);
        final moved = soloud.seek(handle, Duration.zero);
        expectAt(soloud.getPosition(handle), late_, reason: 'moved at once');
        await moved;
        expect(soloud.getPosition(handle), Duration.zero);
        expect(soloud.getPause(handle), isTrue);
      });
      // Moved during the fade, the sound would go on from the level of its
      // start: silence, a step.
      expect(largestStep(out), lessThan(rampStep));
    });

    test('a sound that ends before its pause is not moved', () async {
      final handle = await playHeard(
        from: length - const Duration(milliseconds: 250),
      );
      soloud.setPause(handle, true, fade: longFade);
      await expectNotMoved(soloud.seek(handle, early));
      expect(soloud.getIsValidVoiceHandle(handle), isFalse);
    });

    test('does not wait once a pause without fade has cut it', () async {
      final handle = await playHeard();
      soloud.setPause(handle, true, fade: const Duration(seconds: 3));
      // Nothing is mixed from here on, so nothing but the pause can end the
      // fade.
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      soloud.setPause(handle, true);
      final moved = soloud.seek(handle, late_);
      expect(soloud.getPosition(handle), late_);
      await moved.timeout(const Duration(milliseconds: 50));
      expect(soloud.getPause(handle), isTrue);
    });

    test('with a shorter fade brings the pause nearer', () async {
      final handle = await playHeard(from: late_);
      soloud.setPause(handle, true, fade: const Duration(seconds: 3));
      final watch = Stopwatch()..start();
      await soloud.seek(handle, early, fade: fade).timeout(timeout);
      expect(watch.elapsedMilliseconds, lessThan(fade.inMilliseconds + giveUp));
      expect(soloud.getPosition(handle), early);
      expect(soloud.getPause(handle), isTrue);
    });
  });
}
