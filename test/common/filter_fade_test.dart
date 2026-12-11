// A filter turned on or off without a click: the `fade` of
// FilterBase.activate() and FilterBase.deactivate(), with the real engine
// and generated sounds.
//
// A constant-level sound through a wave shaper comes out at another constant
// level, at once (the filter has no memory). The mixer output, read with
// startMixerOutputStream, is then the mix of the unfiltered and the filtered
// sound: a filter that is added or removed shows as a step between the two
// levels, and a fade as a ramp.
//
// - without fade both are a step, and deactivate() has removed the filter
//   when it returns;
// - with fade the output ramps between the two levels over the fade time,
//   the filter stays active during its fade out and is removed at the end,
//   when the future completes;
// - activate() during the fade out keeps the filter, and a deactivate()
//   during it does not remove the filter twice;
// - a fade that cannot be heard or cannot end (nothing plays through the
//   filter, the device is stopped, the sound, the bus or the engine is gone)
//   does not keep the filter or the future waiting.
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

/// The wave shaper of a scope and how its amount is set there.
class _Shaper {
  _Shaper(this.filter, this.setAmount, this.amount);

  final FilterBase filter;
  final void Function(double value) setAmount;
  final double Function() amount;
}

/// The amount that makes the filtered level differ from the unfiltered one.
const _amount = 0.9;

/// How long past its time a fade is waited for before the filter is removed
/// anyway (`_fadeOutTimeout` in filters.dart).
const _giveUp = Duration(milliseconds: 300);

const _webSingle = 'filters for single sounds are not supported on the web';

void main() {
  setUpEngineTests();
  final soloud = SoLoud.instance;

  final severe = <LogRecord>[];
  late StreamSubscription<LogRecord> logs;
  late AudioSource sound;
  late SoundHandle voice;

  setUp(() async {
    severe.clear();
    logs = Logger.root.onRecord.listen((r) {
      if (r.level >= Level.SEVERE) severe.add(r);
    });
    sound = await loadTestSound(
      signal: TestSignal.dc,
      duration: const Duration(seconds: 30),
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

  const fade = Duration(milliseconds: 400);
  const longFade = Duration(seconds: 2);
  const negative = Duration(milliseconds: -1);
  const timeout = Duration(seconds: 5);

  int framesOf(Duration time) =>
      time.inMicroseconds * soloud.sampleRate ~/ 1000000;

  /// Waits until the mixer is reading [handle].
  Future<void> heard(SoundHandle handle) async {
    final advanced = await waitUntil(
      () => soloud.getPosition(handle) > const Duration(milliseconds: 100),
    );
    expect(advanced, isTrue, reason: 'the voice does not advance');
  }

  /// The sound played on the engine, and the wave shaper of the engine.
  Future<_Shaper> global() async {
    voice = soloud.play(sound);
    await heard(voice);
    final filter = soloud.filters.waveShaperFilter;
    return _Shaper(
      filter,
      (v) => filter.amount.value = v,
      () => filter.amount.value,
    );
  }

  late Bus bus;

  /// The sound played through a bus, and the wave shaper of the bus.
  Future<_Shaper> onBus() async {
    bus = soloud.createMixingBus()..playOnEngine();
    voice = bus.play(sound);
    await heard(voice);
    final filter = bus.filters.waveShaperFilter;
    return _Shaper(
      filter,
      (v) => filter.amount().value = v,
      () => filter.amount().value,
    );
  }

  /// The sound played on the engine, and its own wave shaper.
  Future<_Shaper> single() async {
    voice = soloud.play(sound);
    await heard(voice);
    final filter = sound.filters.waveShaperFilter;
    return _Shaper(
      filter,
      (v) => filter.amount(soundHandle: voice).value = v,
      () => filter.amount(soundHandle: voice).value,
    );
  }

  /// The mean of [samples].
  double mean(Iterable<double> samples) {
    var sum = 0.0;
    var count = 0;
    for (final s in samples) {
      sum += s;
      count++;
    }
    return sum / count;
  }

  /// The level of the mixer output now.
  Future<double> level() async {
    final capture = OutputRecorder();
    await capture.more(2048);
    final out = await capture.finish();
    return mean(out.skip(out.length - 256));
  }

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

  /// The frames of [out] between the levels [from] and [to]: those of a
  /// fade.
  int rampFrames(Float32List out, double from, double to) {
    final low = from < to ? from : to;
    final high = from < to ? to : from;
    final margin = (high - low) * 0.01;
    return out.where((s) => s > low + margin && s < high - margin).length;
  }

  /// Expects [out] to go from the level [from] to the level [to] without a
  /// step, over [over].
  void expectRamp(
    Float32List out,
    double from,
    double to, {
    required Duration over,
  }) {
    final change = (to - from).abs();
    expect(mean(out.take(256)), closeTo(from, change * 0.02));
    expect(mean(out.skip(out.length - 256)), closeTo(to, change * 0.02));
    final fadeFrames = framesOf(over);
    // A linear ramp changes by change / fadeFrames at each sample.
    expect(largestStep(out), lessThan(change * 2 / fadeFrames));
    expect(
      rampFrames(out, from, to),
      inInclusiveRange(fadeFrames * 0.9, fadeFrames + 16),
    );
  }

  /// Expects [out] to go from the level [from] to the level [to] at once.
  void expectStep(Float32List out, double from, double to) {
    final change = (to - from).abs();
    expect(mean(out.take(256)), closeTo(from, change * 0.02));
    expect(mean(out.skip(out.length - 256)), closeTo(to, change * 0.02));
    expect(largestStep(out), greaterThan(change * 0.9));
    expect(rampFrames(out, from, to), lessThan(16));
  }

  /// Activates [shaper] and returns the two levels of the output: without
  /// the filter and with it.
  Future<({double dry, double wet})> activated(_Shaper shaper) async {
    final dry = await level();
    shaper.filter.activate();
    shaper.setAmount(_amount);
    final wet = await level();
    expect(dry.abs(), greaterThan(0.01), reason: 'the sound is not heard');
    expect(
      (wet - dry).abs(),
      greaterThan(dry.abs() * 0.5),
      reason: 'the filter is not heard',
    );
    return (dry: dry, wet: wet);
  }

  /// Removes the filter of [shaper] and waits until the mixer has done it:
  /// the output changes in the first block mixed after the call, which
  /// would be the first one of an output recorded right after it.
  Future<void> removedAndMixed(_Shaper shaper) async {
    await shaper.filter.deactivate();
    await Future<void>.delayed(const Duration(milliseconds: 100));
  }

  /// The tests that hold in every scope.
  void everyScope(Future<_Shaper> Function() scope) {
    test('deactivate() without fade is a step, and the filter is gone when '
        'it returns', () async {
      final shaper = await scope();
      final levels = await activated(shaper);
      late Future<void> removed;
      final out = await around(() {
        removed = shaper.filter.deactivate();
        expect(shaper.filter.isActive, isFalse);
      });
      expectStep(out, levels.wet, levels.dry);
      await removed.timeout(const Duration(milliseconds: 50));
    });

    test('deactivate(fade:) ramps to the unfiltered sound and then removes '
        'the filter', () async {
      final shaper = await scope();
      final levels = await activated(shaper);
      final index = shaper.filter.index;
      final watch = Stopwatch();
      var removedAfter = Duration.zero;
      final out = await around(() {
        watch.start();
        unawaited(
          shaper.filter.deactivate(fade: fade).then((_) {
            removedAfter = watch.elapsed;
            expect(shaper.filter.isActive, isFalse);
          }),
        );
        // Still there, at its place, with its values.
        expect(shaper.filter.isActive, isTrue);
        expect(shaper.filter.index, index);
        expect(shaper.amount(), closeTo(_amount, 1e-6));
      }, wait: fade);
      expectRamp(out, levels.wet, levels.dry, over: fade);
      expect(shaper.filter.isActive, isFalse);
      expect(removedAfter, greaterThan(fade * 0.8));
      expect(removedAfter, lessThan(fade + _giveUp));
    });

    test('activate() without fade is a step', () async {
      final shaper = await scope();
      final levels = await activated(shaper);
      await removedAndMixed(shaper);
      final out = await around(() {
        shaper.filter.activate();
        shaper.setAmount(_amount);
      });
      expectStep(out, levels.dry, levels.wet);
    });

    test('activate(fade:) ramps to the filtered sound', () async {
      final shaper = await scope();
      final levels = await activated(shaper);
      await removedAndMixed(shaper);
      final out = await around(() {
        shaper.filter.activate(fade: fade);
        expect(shaper.filter.isActive, isTrue);
        shaper.setAmount(_amount);
      }, wait: fade);
      expectRamp(out, levels.dry, levels.wet, over: fade);
      expect(shaper.filter.isActive, isTrue);
    });
  }

  group('a global filter', () {
    everyScope(global);

    test('activate(fade:) during the fade out keeps the filter and fades it '
        'back in', () async {
      final shaper = await global();
      final levels = await activated(shaper);
      late Future<void> deactivated;
      final out = await around(() async {
        deactivated = shaper.filter.deactivate(fade: fade);
        await Future<void>.delayed(fade * 0.5);
        shaper.filter.activate(fade: fade);
      }, wait: fade);
      await deactivated.timeout(timeout);
      expect(shaper.filter.isActive, isTrue);
      expect(shaper.amount(), closeTo(_amount, 1e-6));

      final change = (levels.wet - levels.dry).abs();
      // From the filtered sound part of the way to the unfiltered one, and
      // back: never a step, and never the whole way.
      expect(mean(out.take(256)), closeTo(levels.wet, change * 0.02));
      expect(
        mean(out.skip(out.length - 256)),
        closeTo(levels.wet, change * 0.02),
      );
      expect(largestStep(out), lessThan(change * 2 / framesOf(fade)));
      final farthest = out
          .map((s) => (s - levels.wet).abs())
          .reduce((a, b) => a > b ? a : b);
      expect(farthest, greaterThan(change * 0.2));
      expect(farthest, lessThan(change * 0.9));

      // The filter is not removed later either.
      await Future<void>.delayed(fade + _giveUp);
      expect(shaper.filter.isActive, isTrue);
    });

    test('activate() without fade during the fade out brings the filter '
        'back at once', () async {
      final shaper = await global();
      final levels = await activated(shaper);
      final deactivated = shaper.filter.deactivate(fade: longFade);
      shaper.filter.activate();
      expect(shaper.filter.isActive, isTrue);
      await deactivated.timeout(timeout);
      expect(shaper.filter.isActive, isTrue);
      expect(shaper.amount(), closeTo(_amount, 1e-6));
      final change = (levels.wet - levels.dry).abs();
      expect(await level(), closeTo(levels.wet, change * 0.02));
    });

    test('deactivate() without fade during the fade out removes the filter '
        'at once', () async {
      final shaper = await global();
      await activated(shaper);
      final faded = shaper.filter.deactivate(fade: longFade);
      final watch = Stopwatch()..start();
      await shaper.filter.deactivate();
      expect(shaper.filter.isActive, isFalse);
      await faded.timeout(timeout);
      expect(watch.elapsed, lessThan(const Duration(milliseconds: 500)));
    });

    test('deactivate(fade:) during the fade out does not remove the filter '
        'twice', () async {
      final shaper = await global();
      await activated(shaper);
      final first = shaper.filter.deactivate(fade: fade);
      await Future<void>.delayed(const Duration(milliseconds: 50));
      final second = shaper.filter.deactivate(fade: fade);
      expect(shaper.filter.isActive, isTrue);
      await Future.wait([first, second]).timeout(timeout);
      expect(shaper.filter.isActive, isFalse);
      // A second removal would have failed, and logged it.
      await Future<void>.delayed(fade + _giveUp);
    });

    test('a shorter fade asked during the fade out ends it sooner', () async {
      final shaper = await global();
      await activated(shaper);
      final watch = Stopwatch()..start();
      final first = shaper.filter.deactivate(fade: longFade);
      await shaper.filter
          .deactivate(fade: const Duration(milliseconds: 50))
          .timeout(timeout);
      expect(watch.elapsed, lessThan(longFade * 0.5));
      expect(shaper.filter.isActive, isFalse);
      await first.timeout(timeout);
    });

    test('a longer fade asked during the fade out is waited for', () async {
      final shaper = await global();
      await activated(shaper);
      const short = Duration(milliseconds: 200);
      const long = Duration(milliseconds: 1500);
      final first = shaper.filter.deactivate(fade: short);
      await Future<void>.delayed(const Duration(milliseconds: 50));
      final watch = Stopwatch()..start();
      final second = shaper.filter.deactivate(fade: long);
      // Past the end of the first fade, and past the time it is waited for.
      await Future<void>.delayed(
        short + _giveUp + const Duration(milliseconds: 200),
      );
      expect(shaper.filter.isActive, isTrue);
      await Future.wait([first, second]).timeout(timeout);
      expect(shaper.filter.isActive, isFalse);
      expect(watch.elapsed, greaterThan(long * 0.5));
    });

    test('a filter activated again after its fade out fades as the first '
        'time', () async {
      final shaper = await global();
      final levels = await activated(shaper);
      await shaper.filter.deactivate(fade: fade).timeout(timeout);
      shaper.filter.activate();
      shaper.setAmount(_amount);
      final change = (levels.wet - levels.dry).abs();
      expect(await level(), closeTo(levels.wet, change * 0.02));
      final out = await around(() {
        unawaited(shaper.filter.deactivate(fade: fade));
      }, wait: fade);
      expectRamp(out, levels.wet, levels.dry, over: fade);
    });

    test('a negative fade throws and changes nothing', () async {
      final shaper = await global();
      expect(() => shaper.filter.activate(fade: negative), throwsArgumentError);
      expect(shaper.filter.isActive, isFalse);
      shaper.filter.activate();
      expect(
        () => shaper.filter.deactivate(fade: negative),
        throwsArgumentError,
      );
      expect(shaper.filter.isActive, isTrue);
    });

    test('deactivate(fade:) of a filter that is not active throws at once, '
        'as without fade', () async {
      final shaper = await global();
      expect(
        () => shaper.filter.deactivate(fade: fade),
        throwsA(isA<SoLoudCppException>()),
      );
      expect(shaper.filter.deactivate, throwsA(isA<SoLoudCppException>()));
      expect(severe, hasLength(2));
      severe.clear();
    });

    test('the fade does not move the wet parameter', () async {
      final shaper = await global();
      await activated(shaper);
      final filter = soloud.filters.waveShaperFilter;
      filter.wet.value = 0.75;
      final removed = filter.deactivate(fade: fade);
      await Future<void>.delayed(fade * 0.5);
      expect(filter.isActive, isTrue);
      expect(filter.wet.value, closeTo(0.75, 1e-6));
      await removed.timeout(timeout);
    });

    test('without a running device the filter is removed at once', () async {
      final shaper = await global();
      await activated(shaper);
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      final removed = shaper.filter.deactivate(fade: longFade);
      expect(shaper.filter.isActive, isFalse);
      await removed.timeout(const Duration(milliseconds: 50));
    });

    test(
      'a fade out the device stops during still removes the filter',
      () async {
        final shaper = await global();
        await activated(shaper);
        final watch = Stopwatch()..start();
        final removed = shaper.filter.deactivate(fade: longFade);
        await soloud.stopAudioDevice(force: true);
        expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
        await removed.timeout(timeout);
        expect(watch.elapsed, lessThan(longFade + _giveUp + fade));
        expect(shaper.filter.isActive, isFalse);
      },
    );

    test('deinit() during the fade out completes the future', () async {
      final shaper = await global();
      await activated(shaper);
      final removed = shaper.filter.deactivate(fade: longFade);
      soloud.deinit();
      await removed.timeout(timeout);
    });

    test('a custom filter slot fades as the other filters', () async {
      await global();
      final slot = soloud.filters.customFilter(0)
        ..activate(fade: const Duration(milliseconds: 50));
      expect(slot.isActive, isTrue);
      // Faded in: a filter that is not heard yet has nothing to fade out.
      await Future<void>.delayed(const Duration(milliseconds: 250));
      final watch = Stopwatch()..start();
      final removed = slot.deactivate(fade: fade);
      expect(slot.isActive, isTrue);
      await removed.timeout(timeout);
      expect(watch.elapsed, greaterThan(fade * 0.8));
      expect(slot.isActive, isFalse);

      expect(() => slot.activate(fade: negative), throwsArgumentError);
      slot.activate();
      expect(() => slot.deactivate(fade: negative), throwsArgumentError);
      expect(slot.isActive, isTrue);
      await slot.deactivate();
      expect(slot.isActive, isFalse);
    });
  });

  group('a bus filter', () {
    everyScope(onBus);

    test('a bus that does not play has nothing to fade: the filter is '
        'removed at once', () async {
      final idle = soloud.createMixingBus();
      final filter = idle.filters.waveShaperFilter..activate();
      final removed = filter.deactivate(fade: longFade);
      expect(filter.isActive, isFalse);
      await removed.timeout(const Duration(milliseconds: 50));
    });

    test('the bus disposed during the fade out completes the future', () async {
      final shaper = await onBus();
      await activated(shaper);
      final removed = shaper.filter.deactivate(fade: longFade);
      await bus.dispose();
      await removed.timeout(timeout);
    });
  });

  group('a filter of a sound', skip: kIsWeb ? _webSingle : null, () {
    everyScope(single);

    test('a sound that does not play has nothing to fade: the filter is '
        'removed at once', () async {
      final filter = sound.filters.waveShaperFilter..activate();
      final removed = filter.deactivate(fade: longFade);
      expect(filter.isActive, isFalse);
      await removed.timeout(const Duration(milliseconds: 50));
    });

    test('a voice that starts during the fade out does not have the '
        'filter', () async {
      final shaper = await single();
      final levels = await activated(shaper);
      final removed = shaper.filter.deactivate(fade: longFade);
      // The first voice is paused: what is heard is the new one alone.
      soloud.setPause(voice, true);
      final other = soloud.play(sound);
      await heard(other);
      final change = (levels.wet - levels.dry).abs();
      expect(await level(), closeTo(levels.dry, change * 0.02));
      await removed.timeout(timeout);
      expect(shaper.filter.isActive, isFalse);
    });

    test('the sound disposed during the fade out completes the '
        'future', () async {
      final shaper = await single();
      await activated(shaper);
      final removed = shaper.filter.deactivate(fade: longFade);
      await soloud.disposeSource(sound);
      await removed.timeout(timeout);
    });
  });
}
