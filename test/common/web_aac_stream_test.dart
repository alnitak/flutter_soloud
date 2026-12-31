// AAC (ADTS) in a buffer stream and in a pull stream on the web, where the
// browser decodes it (WebCodecs, src/audiobuffer/aac_stream_decoder_web.cpp).
// Its decoder works on its own and gives the audio later, on the main thread.
// What it had not given yet when the data ended was lost: the end of the
// sound, or all of it when the data had come at once.
//
// Checks: a buffer stream holds its whole sound, whether its data comes at
// once or in chunks, plays it to the end, and says that it is full; a pull
// stream plays to the end, asks for the data as it plays, seeks and loops;
// the browser's decoders are closed. Real WASM engine, fixture from
// example/assets/audio (sent by test/support/web_hybrid/asset_bytes.dart).
//
// Browser only: ./test/support/web_tests.sh test/common/web_aac_stream_test.dart [--wasm]
@TestOn('browser')
@Tags(['device'])
library;

import 'dart:js_interop';
import 'dart:js_interop_unsafe';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/sounds.dart';

@JS('Object.keys')
external JSArray<JSString> _keysOf(JSObject object);

/// The decoders of the browser that the engine has open.
int openDecoders() {
  final table = globalContext['_soloudWebDecoders'] as JSObject?;
  return table == null ? 0 : _keysOf(table).toDart.length;
}

void main() {
  setUpEngineTests(globalVolume: 0);
  final soloud = SoLoud.instance;

  late Uint8List file;
  // Where the frames of the file start, and where the last one ends.
  final frameAt = <int>[];
  late int sampleRate;
  late int channels;

  setUpAll(() async {
    final channel = spawnHybridUri('../support/web_hybrid/asset_bytes.dart');
    channel.sink.add(['sample-AAC.aac']);
    final map = (await channel.stream.first as Map).cast<String, Object?>();
    await channel.sink.close();
    file = Uint8List.fromList([
      for (final v in map['sample-AAC.aac']! as List) (v as num).toInt(),
    ]);
    var at = 0;
    while (at + 7 <= file.length) {
      expect(file[at], 0xff, reason: 'an ADTS frame at $at');
      frameAt.add(at);
      at += (file[at + 3] & 3) << 11 | file[at + 4] << 3 | file[at + 5] >> 5;
    }
    frameAt.add(at);
    const rates = [96000, 88200, 64000, 48000, 44100, 32000, 24000, 22050];
    sampleRate = rates[(file[2] & 0x3c) >> 2];
    channels = (file[2] & 1) << 2 | file[3] >> 6;
  });

  /// The first frames of the file, [seconds] of audio.
  Uint8List part(double seconds) => Uint8List.sublistView(
    file,
    0,
    frameAt[(seconds * sampleRate / 1024).round()],
  );

  double lengthOf(Uint8List data) =>
      frameAt.indexOf(data.length) * 1024 / sampleRate;

  double seconds(Duration d) => d.inMicroseconds / 1e6;

  Future<void> wait(int ms) => Future<void>.delayed(Duration(milliseconds: ms));

  /// Waits for [done], 12 s at most.
  Future<void> until(bool Function() done) async {
    final watch = Stopwatch()..start();
    while (!done() && watch.elapsed < const Duration(seconds: 12)) {
      await wait(20);
    }
  }

  group('a buffer stream', () {
    void feedInChunks(AudioSource s, Uint8List data) {
      for (var at = 0; at < data.length; at += 8192) {
        final end = math.min(at + 8192, data.length);
        soloud.addAudioDataStream(s, Uint8List.sublistView(data, at, end));
      }
    }

    /// The length of [s] once it holds the audio of [data], or stays short.
    Future<double> settledLength(AudioSource s, Uint8List data) async {
      await until(() => seconds(soloud.getLength(s)) > lengthOf(data) - 0.05);
      await wait(300);
      return seconds(soloud.getLength(s));
    }

    test('holds the whole sound, with its data all at once', () async {
      final s = soloud.setBufferStream(format: BufferType.auto);
      soloud
        ..addAudioDataStream(s, file)
        ..setDataIsEnded(s);
      expect(await settledLength(s, file), closeTo(lengthOf(file), 0.1));
      final whole = await soloud.loadMem('whole.aac', file);
      expect(
        seconds(soloud.getLength(s)),
        closeTo(seconds(soloud.getLength(whole)), 0.1),
      );
    });

    test('holds the whole sound, with its data in chunks', () async {
      final s = soloud.setBufferStream(format: BufferType.auto);
      feedInChunks(s, file);
      soloud.setDataIsEnded(s);
      expect(await settledLength(s, file), closeTo(lengthOf(file), 0.1));
    });

    test('decodes what it has while more is to come', () async {
      final s = soloud.setBufferStream(format: BufferType.auto);
      final data = part(3);
      soloud.addAudioDataStream(s, data);
      // The decoder may keep the last frames until it knows what follows.
      expect(await settledLength(s, data), closeTo(lengthOf(data), 0.2));
      soloud.setDataIsEnded(s);
      expect(await settledLength(s, data), closeTo(lengthOf(data), 0.1));
    });

    test('drops a frame cut by the end of the data', () async {
      final s = soloud.setBufferStream(format: BufferType.auto);
      final data = part(2);
      final cut = Uint8List.sublistView(file, 0, data.length + 50);
      soloud
        ..addAudioDataStream(s, cut)
        ..setDataIsEnded(s);
      expect(await settledLength(s, data), closeTo(lengthOf(data), 0.1));
    });

    for (final type in BufferingType.values) {
      test('${type.name}: plays to the end', () async {
        final data = part(1.5);
        final s = soloud.setBufferStream(
          format: BufferType.auto,
          bufferingType: type,
        );
        final h = soloud.play(s);
        await wait(100);
        soloud
          ..addAudioDataStream(s, data)
          ..setDataIsEnded(s);
        final watch = Stopwatch()..start();
        await until(() => !soloud.getIsValidVoiceHandle(h));
        expect(soloud.getIsValidVoiceHandle(h), isFalse, reason: 'ends');
        expect(
          seconds(watch.elapsed),
          inInclusiveRange(lengthOf(data) - 0.15, lengthOf(data) + 1.5),
          reason: 'played whole',
        );
      });
    }

    test('released: plays whole what it cannot hold at once', () async {
      final data = part(3);
      final s = soloud.setBufferStream(
        format: BufferType.auto,
        bufferingType: BufferingType.released,
        maxBufferSizeBytes: sampleRate * channels * 4, // One second.
      );
      soloud
        ..addAudioDataStream(s, data)
        ..setDataIsEnded(s);
      final h = soloud.play(s);
      await until(() => !soloud.getIsValidVoiceHandle(h));
      expect(soloud.getIsValidVoiceHandle(h), isFalse, reason: 'ends');
      expect(
        seconds(soloud.getStreamTimeConsumed(s)),
        closeTo(lengthOf(data), 0.1),
      );
    });

    test('says that it is full', () async {
      final s = soloud.setBufferStream(
        format: BufferType.auto,
        maxBufferSizeBytes: sampleRate * channels * 4, // One second.
      );
      soloud.addAudioDataStream(s, part(3));
      await until(() => seconds(soloud.getLength(s)) > 0.99);
      await wait(100);
      expect(seconds(soloud.getLength(s)), closeTo(1, 0.01));
      expect(
        () => soloud.addAudioDataStream(s, part(1)),
        throwsA(isA<SoLoudPcmBufferFullCppException>()),
      );
      expect(
        () => soloud.addAudioDataStream(s, part(1)),
        throwsA(isA<SoLoudStreamEndedAlreadyCppException>()),
      );
    });
  });

  group('a pull stream', () {
    late AudioSource s;
    // Where the data asked for starts.
    final requests = <int>[];

    /// Makes [s] a pull stream of [data], each request answered at once.
    void pull(Uint8List data, {int? bufferSizeBytes, int chunk = 16384}) {
      requests.clear();
      s = soloud.setPullBufferStream(
        bufferSizeBytes: bufferSizeBytes ?? 10 * 1024 * 1024,
        audioSizeBytes: data.length,
        onMoreDataIsNeeded: (offset) {
          requests.add(offset);
          if (offset >= data.length) return;
          final end = math.min(offset + chunk, data.length);
          final bytes = Uint8List.sublistView(data, offset, end);
          soloud.addPullBufferDataStream(s, bytes, offset: offset);
        },
      );
    }

    /// Plays [s] until it ends, and returns the position it ends at.
    Future<double> playToTheEnd([void Function(SoundHandle h)? then]) async {
      final events = <StreamSoundEvent>[];
      final sub = s.soundEvents.listen(events.add);
      final h = soloud.play(s);
      then?.call(h);
      await until(() => !soloud.getIsValidVoiceHandle(h));
      expect(soloud.getIsValidVoiceHandle(h), isFalse, reason: 'ends');
      await until(() => events.isNotEmpty);
      await sub.cancel();
      return seconds(events.first.position);
    }

    test('plays to the end', () async {
      final data = part(2);
      pull(data);
      final watch = Stopwatch()..start();
      expect(await playToTheEnd(), closeTo(lengthOf(data), 0.1));
      expect(seconds(watch.elapsed), greaterThan(lengthOf(data) - 0.15));
    });

    test('plays to the end when a chunk gives more than it holds', () async {
      final data = part(3);
      pull(
        data,
        bufferSizeBytes: sampleRate * channels * 4 ~/ 2, // Half a second.
        chunk: part(2).length,
      );
      expect(await playToTheEnd(), closeTo(lengthOf(data), 0.1));
    });

    test('asks for the data as it plays', () async {
      // Two seconds.
      pull(file, bufferSizeBytes: 2 * sampleRate * channels * 4);
      await wait(700);
      final before = requests.length;
      expect(before, greaterThan(0));
      expect(before * 16384, lessThan(file.length / 2), reason: '$requests');
      soloud.play(s);
      await until(() => requests.length > before + 1);
      expect(requests.length, greaterThan(before + 1), reason: '$requests');
      expect(requests, [
        for (var i = 0; i < requests.length; i++) i * 16384,
      ], reason: 'each part once, in order');
    });

    test('seeks', () async {
      pull(file);
      await wait(200);
      final target = lengthOf(file) - 1;
      final watch = Stopwatch()..start();
      final end = await playToTheEnd(
        (h) => soloud.seek(h, Duration(microseconds: (target * 1e6).round())),
      );
      expect(end, closeTo(lengthOf(file), 0.15));
      expect(seconds(watch.elapsed), inInclusiveRange(0.8, 6));
    });

    test('loops', () async {
      pull(part(1));
      final h = soloud.play(s, looping: true);
      int passes() => requests.where((offset) => offset == 0).length;
      await until(() => passes() > 3);
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      expect(passes(), greaterThan(3), reason: '$requests');
      // Each pass takes a new decoder, and closes the one of the pass before.
      await wait(100);
      expect(openDecoders(), lessThanOrEqualTo(2));
    });
  });

  test('no decoder is left open', () async {
    expect(openDecoders(), 0, reason: 'of the tests before');
    final s = soloud.setBufferStream(format: BufferType.auto);
    soloud.addAudioDataStream(s, part(2));
    expect(openDecoders(), 1);
    // Disposed while the browser still decodes.
    await soloud.disposeSource(s);
    expect(openDecoders(), 0);
    await wait(300);
    expect(openDecoders(), 0);
  });
}
