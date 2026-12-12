// LoadMode.disk on the web: SoLoud.loadMem keeps the compressed bytes in the
// WASM heap and each voice decodes them while it plays (a WavStream, as on
// the other platforms), instead of holding every decoded sample as
// LoadMode.memory does. Real WASM engine; MP3, Ogg Vorbis, Ogg Opus and FLAC
// fixtures from example/assets/audio (sent by
// test/support/web_hybrid/asset_bytes.dart), since decoding those formats
// while playing is what this tests, and a generated WAV.
//
// Checks, for each format: the sound loads with its length and is heard on
// the mixer output; it is a stream and not a sound held decoded (repeatEvery
// refuses it, and takes the same bytes loaded with LoadMode.memory); a seek
// lands where asked and the voice goes on from there. A short looping sound
// keeps playing past its end. Voices of every format play together for some
// seconds and all advance, then the engine still plays a new sound: on the
// multi-threaded build the decoders run on the AudioWorklet thread.
//
// M4A/MP4, AAC and AC-3 with LoadMode.disk are in web_decoders_test.dart.
//
// Browser only: ./test/support/web_tests.sh test/common/web_disk_stream_test.dart [--wasm]
@TestOn('browser')
@Tags(['device'])
library;

import 'dart:typed_data';

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

const _fixtures = [
  'sample-MP3.mp3',
  'sample-vorbis.ogg',
  'sample-OPUS.opus',
  'sample-FLAC.flac',
];

void main() {
  setUpEngineTests();
  final soloud = SoLoud.instance;
  final files = <String, Uint8List>{};

  setUpAll(() async {
    final channel = spawnHybridUri('../support/web_hybrid/asset_bytes.dart');
    channel.sink.add(_fixtures);
    final map = (await channel.stream.first as Map).cast<String, Object?>();
    for (final e in map.entries) {
      files[e.key] = Uint8List.fromList([
        for (final v in e.value! as List) (v as num).toInt(),
      ]);
    }
    await channel.sink.close();
    files['generated.wav'] = wavBytes(
      duration: const Duration(seconds: 8),
      channels: 2,
    );
  });

  var loads = 0;
  Future<AudioSource> load(String name, LoadMode mode) =>
      soloud.loadMem('${mode.name}-${loads++}-$name', files[name]!, mode: mode);

  for (final name in [..._fixtures, 'generated.wav']) {
    group(name, () {
      test('loads with its length and is heard', () async {
        final disk = await load(name, LoadMode.disk);
        final memory = await load(name, LoadMode.memory);
        final length = soloud.getLength(disk);
        expect(length, greaterThan(const Duration(seconds: 4)));
        expect(
          (length - soloud.getLength(memory)).inMilliseconds.abs(),
          lessThan(100),
          reason: 'the same length as in memory mode',
        );

        final handle = soloud.play(disk);
        // Past a possible quiet start of the fixture.
        await soloud.seek(handle, const Duration(seconds: 1));
        final heard = await captureOutput();
        expect(heard.rms(0) + heard.rms(1), greaterThan(1e-4));
        expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      });

      test('is a stream, not a sound held decoded', () async {
        const every = Duration(seconds: 10);
        final disk = await load(name, LoadMode.disk);
        expect(
          () => soloud.playScheduled(disk, Duration.zero, repeatEvery: every),
          throwsA(isA<SoLoudNotImplementedException>()),
        );
        expect(disk.handles, isEmpty);

        final memory = await load(name, LoadMode.memory);
        final handle = soloud.playScheduled(
          memory,
          Duration.zero,
          repeatEvery: every,
        );
        expect(soloud.getIsValidVoiceHandle(handle), isTrue);
      });

      test('a seek lands where asked and the voice goes on', () async {
        final disk = await load(name, LoadMode.disk);
        final handle = soloud.play(disk);
        const target = Duration(seconds: 3);
        await soloud.seek(handle, target);
        await Future<void>.delayed(const Duration(milliseconds: 500));
        final position = soloud.getPosition(handle);
        expect(position, greaterThan(target));
        expect(position, lessThan(target + const Duration(seconds: 1)));
      });
    });
  }

  test('a short looping sound keeps playing past its end', () async {
    final sound = await loadTestSound(
      duration: const Duration(milliseconds: 200),
      mode: LoadMode.disk,
    );
    final handle = soloud.play(sound, looping: true);
    await Future<void>.delayed(const Duration(milliseconds: 700));
    expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    final heard = await captureOutput();
    expect(heard.rms(0), greaterThan(1e-4));
  });

  test('voices of every format play together', () async {
    final handles = <String, SoundHandle>{};
    for (final name in files.keys) {
      final sound = await load(name, LoadMode.disk);
      // Two voices of each sound: each has its own decoder.
      handles['$name #1'] = soloud.play(sound, volume: 0.2);
      handles['$name #2'] = soloud.play(sound, volume: 0.2);
    }
    await Future<void>.delayed(const Duration(seconds: 4));
    for (final e in handles.entries) {
      expect(soloud.getIsValidVoiceHandle(e.value), isTrue, reason: e.key);
      expect(
        soloud.getPosition(e.value),
        greaterThan(const Duration(seconds: 3)),
        reason: '${e.key} fell behind',
      );
    }

    // Disposing a sound stops its voices and frees their decoders.
    await soloud.disposeAllSources();
    final tone = await loadTestWaveform();
    final handle = soloud.play(tone);
    final heard = await captureOutput();
    expect(soloud.getIsValidVoiceHandle(handle), isTrue);
    expect(heard.rms(0), greaterThan(1e-4));
  }, tags: ['slow']);
}
