// A sound that starts without a click: the `fadeIn` of play() and play3d(),
// and of their Bus versions, with the real engine and generated sounds.
//
// A constant-level sound makes the mixer output equal to the gain of its
// voice, so a start shows in the captured output as a step of the whole
// level and a fade in as a ramp. The output is read with
// startMixerOutputStream.
//
// - without fadeIn the sound starts with a step; with it the output ramps
//   from silence to the level of the sound over the fade time;
// - the fade is not in the volume of the sound, and ends at the volume
//   asked;
// - a sound started paused fades in when it is resumed;
// - the fade is made once, not at every loop;
// - a stop with fadeOut during the fade in goes on from where the fade is.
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

void main() {
  setUpEngineTests();
  final soloud = SoLoud.instance;

  final severe = <LogRecord>[];
  late StreamSubscription<LogRecord> logs;
  late AudioSource sound;

  /// What every test needs after the engine has started: the sound, and a
  /// silent voice that keeps the device mixing before the sound starts.
  Future<void> prepare() async {
    sound = await loadTestSound(
      signal: TestSignal.dc,
      duration: const Duration(seconds: 10),
    );
    soloud.play(await loadSilence(), looping: true);
  }

  setUp(() async {
    severe.clear();
    logs = Logger.root.onRecord.listen((r) {
      if (r.level >= Level.SEVERE) severe.add(r);
    });
    await prepare();
  });

  tearDown(() async {
    await logs.cancel();
    expect(
      severe.map((r) => '[${r.level}] ${r.message}'),
      isEmpty,
      reason: 'severe logs',
    );
  });

  const fade = Duration(milliseconds: 400);
  const negative = Duration(milliseconds: -1);

  int framesOf(Duration time) =>
      time.inMicroseconds * soloud.sampleRate ~/ 1000000;

  /// The mixer output from before [act] until [wait] after it.
  Future<Float32List> around(
    FutureOr<void> Function() act, {
    Duration wait = Duration.zero,
  }) async {
    final capture = OutputRecorder();
    await capture.more(4096);
    await act();
    await capture.more(framesOf(wait) + 8192);
    return capture.finish();
  }

  /// The level in the mixer output of what [start] starts, when nothing
  /// fades it.
  Future<double> fullLevel(SoundHandle Function() start) async {
    late SoundHandle handle;
    final out = await around(() => handle = start());
    await soloud.stop(handle);
    // Let the mixer end it before the next recording.
    await Future<void>.delayed(const Duration(milliseconds: 100));
    expect(out.last, greaterThan(0.01), reason: 'the sound is not heard');
    return out.last;
  }

  /// The frames of [out] between silence and [level]: those of a fade.
  int rampFrames(Float32List out, double level) =>
      out.where((s) => s > level * 0.01 && s < level * 0.99).length;

  /// Expects [out] to go from silence to [level] without a step, over
  /// [over].
  void expectFadeIn(Float32List out, double level, {required Duration over}) {
    expect(out.first, 0, reason: 'the sound already plays');
    expect(out.last, closeTo(level, level * 0.02));
    final fadeFrames = framesOf(over);
    // A linear ramp changes by level / fadeFrames at each sample, and by
    // twice that at its start: the first sample of a voice is silent, the
    // second one is the second of the ramp.
    expect(largestStep(out), lessThan(level * 3 / fadeFrames));
    expect(
      rampFrames(out, level),
      inInclusiveRange(fadeFrames * 0.9, fadeFrames + 16),
    );
  }

  /// Expects [out] to go from silence to [level] at once.
  void expectStep(Float32List out, double level) {
    expect(out.first, 0, reason: 'the sound already plays');
    expect(out.last, closeTo(level, level * 0.02));
    expect(largestStep(out), greaterThan(level * 0.9));
    expect(rampFrames(out, level), lessThan(16));
  }

  group('play()', () {
    test('without fadeIn starts with a step of the whole level', () async {
      final level = await fullLevel(() => soloud.play(sound));
      final out = await around(() => soloud.play(sound));
      expectStep(out, level);
    });

    test('with fadeIn ramps from silence to the level of the sound', () async {
      final level = await fullLevel(() => soloud.play(sound));
      final out = await around(() {
        final handle = soloud.play(sound, fadeIn: fade);
        // The fade is not in the volume of the sound.
        expect(soloud.getVolume(handle), 1);
      }, wait: fade);
      expectFadeIn(out, level, over: fade);
    });

    test('the fade ends at the volume asked', () async {
      final level = await fullLevel(() => soloud.play(sound));
      late SoundHandle handle;
      final out = await around(() {
        handle = soloud.play(sound, volume: 0.5, fadeIn: fade);
        expect(soloud.getVolume(handle), 0.5);
      }, wait: fade);
      expectFadeIn(out, level * 0.5, over: fade);
      expect(soloud.getVolume(handle), 0.5);
    });

    test('a sound started paused fades in when it is resumed', () async {
      final level = await fullLevel(() => soloud.play(sound));
      final handle = soloud.play(sound, paused: true, fadeIn: fade);
      // Longer than the fade: a fade that ran while paused would be over.
      await Future<void>.delayed(fade * 1.5);
      expect(soloud.getPause(handle), isTrue);
      final out = await around(
        () => soloud.setPause(handle, false),
        wait: fade,
      );
      expectFadeIn(out, level, over: fade);
    });

    test('a sound started paused and moved fades in where it is', () async {
      final level = await fullLevel(() => soloud.play(sound));
      final handle = soloud.play(sound, paused: true, fadeIn: fade);
      await soloud.seek(handle, const Duration(seconds: 3));
      final out = await around(
        () => soloud.setPause(handle, false),
        wait: fade,
      );
      expectFadeIn(out, level, over: fade);
      expect(
        soloud.getPosition(handle),
        greaterThanOrEqualTo(const Duration(seconds: 3)),
      );
    });

    test('a looping sound fades in once, not at every loop', () async {
      final short = await loadTestSound(
        signal: TestSignal.dc,
        duration: const Duration(milliseconds: 200),
      );
      final level = await fullLevel(() => soloud.play(short, looping: true));
      const shortFade = Duration(milliseconds: 100);
      final out = await around(
        () => soloud.play(short, looping: true, fadeIn: shortFade),
        wait: const Duration(seconds: 1),
      );
      // Five loops in what was recorded, and the frames of one fade.
      expectFadeIn(out, level, over: shortFade);
    });

    test('with a loop region the sound fades in at its first sample', () async {
      final level = await fullLevel(() => soloud.play(sound));
      final out = await around(
        () => soloud.play(
          sound,
          looping: true,
          loopingStartAt: const Duration(seconds: 2),
          fadeIn: fade,
        ),
        wait: fade,
      );
      expectFadeIn(out, level, over: fade);
    });

    test('stop() with fadeOut during the fade in goes on from where the '
        'fade is', () async {
      final level = await fullLevel(() => soloud.play(sound));
      final out = await around(() async {
        final handle = soloud.play(sound, fadeIn: fade);
        await Future<void>.delayed(fade * 0.5);
        await soloud.stop(handle, fadeOut: fade);
      }, wait: fade);
      expect(out.first, 0);
      expect(out.last, 0, reason: 'the sound still plays');
      expect(largestStep(out), lessThan(level * 3 / framesOf(fade)));
      final highest = out.reduce((a, b) => a > b ? a : b);
      expect(highest, greaterThan(level * 0.2));
      expect(highest, lessThan(level * 0.9));
    });

    test('a negative fadeIn throws and plays nothing', () {
      expect(() => soloud.play(sound, fadeIn: negative), throwsArgumentError);
      expect(sound.handles, isEmpty);
    });

    test(
      'with the render-ahead ring the sound ramps from silence too',
      () async {
        soloud.deinit();
        await soloud.init(renderAheadFrames: 4096);
        soloud.setGlobalVolume(0.1);
        await prepare();
        final level = await fullLevel(() => soloud.play(sound));
        final out = await around(
          () => soloud.play(sound, fadeIn: fade),
          wait: fade + const Duration(milliseconds: 200),
        );
        expectFadeIn(out, level, over: fade);

        final paused = soloud.play(sound, paused: true, fadeIn: fade);
        // A resume may be placed at the end of the window already mixed.
        final resumed = await around(
          () => soloud.setPause(paused, false),
          wait: fade + const Duration(milliseconds: 200),
        );
        // The first voice still plays: the second one fades in over it.
        expect(resumed.first, closeTo(level, level * 0.02));
        expect(resumed.last, closeTo(level * 2, level * 0.04));
        expect(largestStep(resumed), lessThan(level * 3 / framesOf(fade)));
      },
      skip: kIsWeb ? 'the render-ahead ring is native only' : null,
    );
  });

  group('Bus.play()', () {
    late Bus bus;
    setUp(() => bus = soloud.createMixingBus()..playOnEngine());

    test('with fadeIn ramps from silence to the level of the sound', () async {
      final level = await fullLevel(() => bus.play(sound));
      final step = await around(() => bus.play(sound));
      expectStep(step, level);
      await soloud.stop(sound.handles.last);
      await Future<void>.delayed(const Duration(milliseconds: 100));

      final out = await around(() => bus.play(sound, fadeIn: fade), wait: fade);
      expectFadeIn(out, level, over: fade);
    });

    test('a negative fadeIn throws and plays nothing', () {
      expect(() => bus.play(sound, fadeIn: negative), throwsArgumentError);
      expect(sound.handles, isEmpty);
    });
  });

  group('play3d()', () {
    test('without fadeIn starts with a step of the whole level', () async {
      final level = await fullLevel(() => soloud.play3d(sound, 0, 0, 0));
      final out = await around(() => soloud.play3d(sound, 0, 0, 0));
      expectStep(out, level);
    });

    test('with fadeIn ramps from silence to the level of the sound', () async {
      final level = await fullLevel(() => soloud.play3d(sound, 0, 0, 0));
      final out = await around(() {
        final handle = soloud.play3d(sound, 0, 0, 0, fadeIn: fade);
        expect(soloud.getVolume(handle), 1);
      }, wait: fade);
      expectFadeIn(out, level, over: fade);
    });

    test('a sound started paused fades in when it is resumed', () async {
      final level = await fullLevel(() => soloud.play3d(sound, 0, 0, 0));
      final handle = soloud.play3d(sound, 0, 0, 0, paused: true, fadeIn: fade);
      await Future<void>.delayed(fade * 1.5);
      final out = await around(
        () => soloud.setPause(handle, false),
        wait: fade,
      );
      expectFadeIn(out, level, over: fade);
    });

    test('a negative fadeIn throws and plays nothing', () {
      expect(
        () => soloud.play3d(sound, 0, 0, 0, fadeIn: negative),
        throwsArgumentError,
      );
      expect(sound.handles, isEmpty);
    });

    test(
      'with the render-ahead ring the sound ramps from silence too',
      () async {
        soloud.deinit();
        await soloud.init(renderAheadFrames: 4096);
        soloud.setGlobalVolume(0.1);
        await prepare();
        final level = await fullLevel(() => soloud.play3d(sound, 0, 0, 0));
        final out = await around(
          () => soloud.play3d(sound, 0, 0, 0, fadeIn: fade),
          wait: fade + const Duration(milliseconds: 200),
        );
        expectFadeIn(out, level, over: fade);
      },
      skip: kIsWeb ? 'the render-ahead ring is native only' : null,
    );
  });

  group('Bus.play3d()', () {
    late Bus bus;
    setUp(() => bus = soloud.createMixingBus()..playOnEngine());

    test('with fadeIn ramps from silence to the level of the sound', () async {
      final level = await fullLevel(() => bus.play3d(sound, 0, 0, 0));
      final out = await around(
        () => bus.play3d(sound, 0, 0, 0, fadeIn: fade),
        wait: fade,
      );
      expectFadeIn(out, level, over: fade);
    });

    test('a negative fadeIn throws and plays nothing', () {
      expect(
        () => bus.play3d(sound, 0, 0, 0, fadeIn: negative),
        throwsArgumentError,
      );
      expect(sound.handles, isEmpty);
    });
  });
}
