// A stream whose data runs out does not click: the sound fades out before
// the gap and in after it, with the real engine and PCM made in memory.
//
// The streams carry a constant level, so the mixer output is the gain of
// the voice: a cut shows as a step of the whole level, a fade as a ramp of
// small steps. The output is read with startMixerOutputStream.
//
// - a buffer stream (preserved and released) that runs out of data fades
//   out, pauses to buffer, and fades in when it resumes;
// - a pull stream that runs out of data fades out, pauses to buffer, and
//   fades in when data arrives;
// - so does one with a filter on it that plays its input late, once the filter
//   has played what it holds;
// - a pull stream that pauses to buffer while it still plays fades out
//   first, and fades in when it resumes;
// - a seek with a fade to a part that is not buffered fades in when the
//   data arrives, not while the stream waits for it in silence.
@Tags(['device'])
library;

import 'dart:async';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:flutter/foundation.dart' show kIsWeb;
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:logging/logging.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

// ignore_for_file: experimental_member_use

const _rate = 44100;
const _amplitude = 0.5;
const _globalVolume = 0.1;

/// The output level of the streams: mono, in the middle of a stereo output.
const _level = _amplitude * _globalVolume * math.sqrt1_2;

/// The largest step a fade may make: those of this file last 5 ms or more
/// (220 frames), a cut is a step of the whole level.
const _fadeStep = _level / 50;

/// [frames] frames of mono 32-bit float PCM at [_amplitude].
Uint8List _pcm(int frames) {
  final samples = Float32List(frames)..fillRange(0, frames, _amplitude);
  return samples.buffer.asUint8List();
}

/// The frames the mixer reads from a source at a time.
const _block = 512;

void main() {
  // The engine runs at the global volume the levels of this file assume
  // (_globalVolume).
  setUpEngineTests();
  final soloud = SoLoud.instance;

  final severe = <LogRecord>[];
  late StreamSubscription<LogRecord> logs;

  setUp(() {
    severe.clear();
    logs = Logger.root.onRecord.listen((r) {
      if (r.level >= Level.SEVERE) severe.add(r);
    });
  });

  tearDown(() async {
    await logs.cancel();
    expect(
      severe.map((r) => '[${r.level}] ${r.message}'),
      isEmpty,
      reason: 'severe logs',
    );
  });

  /// Starts reading the output once [handle] is heard at its level. A silent
  /// voice keeps the device mixing while the stream waits for data.
  ///
  /// [played] gives how much of the stream has played when its position
  /// does not (a released buffer stream is always at its start).
  Future<OutputRecorder> recordWhenHeard(
    SoundHandle handle, {
    Duration Function()? played,
  }) async {
    soloud.play(await loadSilence(), looping: true);
    played ??= () => soloud.getPosition(handle);
    final heard = await waitUntil(
      () => played!() > const Duration(milliseconds: 100),
    );
    expect(heard, isTrue, reason: 'the stream does not play');
    final recorder = OutputRecorder();
    await recorder.more(2048);
    return recorder;
  }

  /// What every case expects of the output: the level at both ends, silence
  /// in between, and no step that a fade does not make.
  void expectFadesAroundTheGap(Float32List out) {
    expect(out.first, closeTo(_level, _level * 0.02), reason: 'at the start');
    expect(out.last, closeTo(_level, _level * 0.02), reason: 'at the end');
    expect(
      out.reduce(math.min).abs(),
      lessThan(_level * 0.001),
      reason: 'there was no gap',
    );
    expect(
      out.reduce(math.max),
      lessThan(_level * 1.02),
      reason: 'louder than the stream',
    );
    var at = 1;
    for (var i = 2; i < out.length; i++) {
      if ((out[i] - out[i - 1]).abs() > (out[at] - out[at - 1]).abs()) at = i;
    }
    String percent(int i) => i < 0 || i >= out.length
        ? '-'
        : (out[i] / _level * 100).toStringAsFixed(1);
    expect(
      largestStep(out),
      lessThan(_fadeStep),
      reason:
          'a cut at sample $at of ${out.length}, in % of the level: '
          '${[for (var i = at - 4; i < at + 4; i++) percent(i)].join(' ')}',
    );
  }

  group('a buffer stream that runs out of data', () {
    for (final type in BufferingType.values) {
      test('fades out, and in when it resumes (${type.name})', () async {
        final buffering = <bool>[];
        final stream = soloud.setBufferStream(
          bufferingType: type,
          bufferingTimeNeeds: 0.2,
          sampleRate: _rate,
          format: BufferType.f32le,
          onBuffering: (isBuffering, _, _) => buffering.add(isBuffering),
        );
        // The data ends 300 frames into a block of the mixer: these are the
        // frames that fade.
        soloud.addAudioDataStream(stream, _pcm(60 * _block + 300));
        final handle = soloud.play(stream);
        final recorder = await recordWhenHeard(
          handle,
          played: type == BufferingType.released
              ? () => soloud.getStreamTimeConsumed(stream)
              : null,
        );

        final paused = await waitUntil(() => soloud.getPause(handle));
        expect(paused, isTrue, reason: 'the stream did not pause to buffer');
        await recorder.more(4096);

        soloud.addAudioDataStream(stream, _pcm(_rate * 2));
        final resumed = await waitUntil(() => !soloud.getPause(handle));
        expect(resumed, isTrue, reason: 'the stream did not resume');
        await recorder.more(8192);

        expectFadesAroundTheGap(await recorder.finish());
        expect(buffering, containsAllInOrder([true, false]));
        await soloud.disposeSource(stream);
      });
    }
  });

  group('a pull stream', () {
    // Four seconds of audio in a buffer that holds one.
    const totalFrames = _rate * 4;
    const bufferBytes = _rate * 4;
    final bytes = _pcm(totalFrames);

    /// A pull stream over [bytes] whose requests [answer] gets.
    AudioSource pullStream(
      void Function(int offset) answer, {
      void Function(bool isBuffering)? onBuffering,
    }) => soloud.setPullBufferStream(
      bufferSizeBytes: bufferBytes,
      channels: Channels.mono,
      format: BufferType.f32le,
      audioSizeBytes: bytes.length,
      onBuffering: (isBuffering, _, _) => onBuffering?.call(isBuffering),
      onMoreDataIsNeeded: answer,
    );

    void feed(AudioSource stream, int fromFrame, int frames) {
      final start = fromFrame * 4;
      final end = math.min(bytes.length, start + frames * 4);
      soloud.addPullBufferDataStream(
        stream,
        Uint8List.sublistView(bytes, start, end),
        offset: start,
      );
    }

    Future<void> runOutOfData({required bool filtered}) async {
      late final AudioSource stream;
      final buffering = <bool>[];
      // Only the first request is answered: the data ends 300 frames into a
      // block of the mixer.
      const first = 60 * _block + 300;
      var requests = 0;
      stream = pullStream((offset) {
        if (requests++ == 0) feed(stream, 0, first);
      }, onBuffering: buffering.add);
      // A parametric EQ with flat bands leaves the level as it is, up to a
      // window (4096 frames, 93 ms) late.
      final equalizer = stream.filters.parametricEqFilter;
      if (filtered) equalizer.activate();
      final handle = soloud.play(stream, paused: filtered);
      if (filtered) {
        equalizer.stftWindowSize(soundHandle: handle).value = 4096;
        soloud.setPause(handle, false);
      }
      final recorder = await recordWhenHeard(handle);

      final dry = await waitUntil(
        () =>
            soloud.getPosition(handle) >=
            const Duration(microseconds: first * 1000000 ~/ _rate - 1000),
      );
      expect(dry, isTrue, reason: 'the stream did not play its data');
      final paused = await waitUntil(() => soloud.getPause(handle));
      expect(paused, isTrue, reason: 'the stream did not pause to buffer');
      await recorder.more(4096);

      // Half a second: what the stream needs to resume.
      feed(stream, first, _rate ~/ 2);
      final resumed = await waitUntil(() => !soloud.getPause(handle));
      expect(resumed, isTrue, reason: 'the stream did not resume');
      await recorder.more(8192);

      expectFadesAroundTheGap(await recorder.finish());
      expect(buffering, containsAllInOrder([true, false]));
      await soloud.disposeSource(stream);
    }

    test(
      'that runs out of data fades out, pauses to buffer, and fades in when '
      'data comes',
      () => runOutOfData(filtered: false),
    );

    test(
      'that runs out of data with a filter that plays late does the same',
      () => runOutOfData(filtered: true),
      skip: kIsWeb ? 'no filters on a single sound on the web' : null,
    );

    test('that pauses to buffer while it plays fades out, and in when it '
        'resumes', () async {
      late final AudioSource stream;
      final buffering = <bool>[];
      const first = _rate ~/ 2;
      var requests = 0;
      stream = pullStream((offset) {
        if (requests++ == 0) feed(stream, 0, first);
      }, onBuffering: buffering.add);
      final handle = soloud.play(stream);
      final recorder = await recordWhenHeard(handle);

      // Slowed down, the stream takes a second to play its last 50 ms: the
      // delivery below finds it playing, with less left than it pauses at.
      soloud.setRelativePlaySpeed(handle, 0.05);
      const left = Duration(milliseconds: 35);
      final nearlyDry = await waitUntil(
        () =>
            soloud.getPosition(handle) >=
            const Duration(microseconds: first * 1000000 ~/ _rate) - left,
        timeout: const Duration(seconds: 20),
        interval: const Duration(milliseconds: 2),
      );
      expect(nearlyDry, isTrue, reason: 'the stream did not play its data');
      expect(soloud.getPause(handle), isFalse);
      await recorder.more(2048);

      // 5 ms more: too little to play on.
      feed(stream, first, _rate ~/ 200);
      expect(soloud.getPause(handle), isTrue, reason: 'no pause to buffer');
      // Long enough for the mixer to end the fade, pause the voice and take
      // it out of the mix, in the middle of a block of its source: a voice
      // that is still in the mix resumes as if it had never left.
      await recorder.more(16384);
      soloud.setRelativePlaySpeed(handle, 1);

      feed(stream, first + _rate ~/ 200, _rate);
      expect(soloud.getPause(handle), isFalse, reason: 'no resume');
      await recorder.more(8192);

      expectFadesAroundTheGap(await recorder.finish());
      expect(buffering, containsAllInOrder([true, false]));
      await soloud.disposeSource(stream);
    });

    test('moved with a fade to a part that is not buffered fades in when the '
        'data comes', () async {
      late final AudioSource stream;
      final asked = <int>[];
      var answering = true;
      stream = pullStream((offset) {
        asked.add(offset);
        if (answering) feed(stream, offset ~/ 4, _rate ~/ 2);
      });
      final handle = soloud.play(stream);
      final recorder = await recordWhenHeard(handle);

      // The data at the new position comes long after the fade of the seek
      // is over.
      answering = false;
      asked.clear();
      const target = Duration(seconds: 3);
      await soloud
          .seek(handle, target, fade: const Duration(milliseconds: 20))
          .timeout(const Duration(seconds: 5));
      await recorder.more(8192);
      expect(asked, isNotEmpty, reason: 'the seek asked for no data');
      expect(asked.last, greaterThan(bufferBytes), reason: 'in the buffer');

      answering = true;
      feed(stream, asked.last ~/ 4, _rate ~/ 2);
      final moved = await waitUntil(
        () =>
            soloud.getPosition(handle) >
            target + const Duration(milliseconds: 100),
      );
      expect(moved, isTrue, reason: 'the stream does not play from the seek');
      await recorder.more(4096);

      expectFadesAroundTheGap(await recorder.finish());
      await soloud.disposeSource(stream);
    });
  });
}
