// ignore_for_file: avoid_redundant_argument_values

import 'dart:async';
import 'dart:math' as math;
import 'dart:typed_data';

import 'package:flutter/foundation.dart' show kIsWeb;
import 'package:flutter/services.dart';
import 'package:flutter_soloud/flutter_soloud.dart';

import 'common.dart';

// ignore_for_file: experimental_member_use

/// Latency test for retroactive re-mixing when the engine is initialized with
/// a large buffer size (8192 frames) and using [SoLoud.playScheduled].
///
/// In this configuration:
/// - `bufferSize`: 8192 frames (~185.8 ms at 44.1 kHz)
/// - `renderAheadFrames`: 8192 frames
/// - `devicePeriodFrames`: 512 frames (~11.6 ms at 44.1 kHz)
/// - Sound source: `assets/audio/tic-1.wav` loaded into a `BufferStream` with
///   [BufferingType.preserved].
///
/// With retroactive re-mixing, calling `playScheduled(sound, Duration.zero)`
/// plays immediately in the current audio buffer window at the playhead
/// (bounded by `devicePeriodFrames`), rather than waiting for the entire
/// 8192-frame buffer window to complete.
///
/// The test captures the output in memory via [SoLoud.startMixerOutputStream],
/// and checks there that every sound comes right after the place where the
/// output device was at its call.
Future<OutputBuffer> testLatency() async {
  final output = OutputBuffer();
  if (kIsWeb) {
    output.writeln('Skipped on the web: the render-ahead ring is native only.');
    return output;
  }

  const bufferSize = 8192;
  const renderAhead = 8192;
  const devicePeriod = 512;
  const sampleRate = 44100;
  const playCount = 30;
  const intervalMs =
      60; // 60 ms spacing: multiple plays fall inside one 185.8 ms window

  output.writeln('Initializing SoLoud engine with bufferSize=$bufferSize, '
      'renderAheadFrames=$renderAhead, devicePeriodFrames=$devicePeriod');

  await SoLoud.instance.init(
    bufferSize: bufferSize,
    renderAheadFrames: renderAhead,
    devicePeriodFrames: devicePeriod,
    channels: Channels.mono,
    sampleRate: sampleRate,
  );
  SoLoud.instance.setMaxActiveVoiceCount(64);

  try {
    // 1. Load tic-1.wav into a BufferStream with BufferingType.preserved
    output
        .writeln('Loading assets/audio/tic-1.wav into preserved BufferStream');
    final wavBytes =
        (await rootBundle.load('assets/audio/tic-1.wav')).buffer.asUint8List();
    assert(wavBytes.isNotEmpty, 'Failed to load tic-1.wav from assets');

    final sound = SoLoud.instance.setBufferStream(
      format: BufferType.auto,
      bufferingType: BufferingType.preserved,
      bufferingTimeNeeds: 0,
      maxBufferSizeBytes: 1024 * 1024,
    );
    assert(sound.soundHash.isValid, 'Failed to create BufferStream');

    SoLoud.instance.addAudioDataStream(sound, wavBytes);

    // Let the buffer stream finish decoding
    await delay(100);

    // 2. Start mixer output capture
    final pcmChunks = <Uint8List>[];
    final stream = SoLoud.instance.startMixerOutputStream(
      format: MixerOutputFormat.pcmF32le,
      channels: 1,
      sampleRate: sampleRate,
    );
    final subscription = stream.listen(
      pcmChunks.add,
      onError: (Object e) => output.writeln('Mixer stream error: $e'),
    );

    // Let the output device start. The first sound is played soon after the
    // engine is set up, as an app may do.
    await delay(100);

    // 3. Play the sound multiple times with playScheduled(sound, Duration.zero)
    output
        .writeln('Playing $playCount sounds spaced $intervalMs ms apart using '
            'playScheduled(sound, Duration.zero)...');

    final playheadsMs = <double>[];
    // In a debug build the first call of a method can take more than 100 ms:
    // not between a play and the time read after it.
    SoLoud.instance.getPlayheadTime();

    for (var i = 0; i < playCount; i++) {
      final handle = SoLoud.instance.playScheduled(sound, Duration.zero);
      final playhead = SoLoud.instance.getPlayheadTime();
      playheadsMs.add(playhead.inMicroseconds / 1000);
      output.writeln(
        'Iteration $i: played with the device at '
        '${playheadsMs[i].toStringAsFixed(1)} ms, handle=$handle',
      );
      assert(!handle.isError, 'playScheduled failed on iteration $i');

      if (i < playCount - 1) {
        await delay(intervalMs);
      }
    }

    // Wait for the final sound to finish playing and be captured
    await delay(500);

    // 4. Stop mixer output capture
    SoLoud.instance.stopMixerOutputStream();
    await subscription.cancel();

    // Combine all chunks into a Float32List in memory
    final totalBytes = pcmChunks.fold<int>(0, (sum, c) => sum + c.length);
    output.writeln('Captured $totalBytes bytes of PCM audio');
    assert(totalBytes > 0, 'No PCM audio captured');

    final combinedPcm = Uint8List(totalBytes);
    var byteOffset = 0;
    for (final chunk in pcmChunks) {
      combinedPcm.setRange(byteOffset, byteOffset + chunk.length, chunk);
      byteOffset += chunk.length;
    }

    final floatSamples = Float32List.view(
      combinedPcm.buffer,
      combinedPcm.offsetInBytes,
      combinedPcm.lengthInBytes ~/ 4,
    );
    final durationSec = floatSamples.length / sampleRate;
    output.writeln(
      'Read ${floatSamples.length} samples '
      '(${durationSec.toStringAsFixed(3)} s) from in-memory capture',
    );

    // 5. In-memory peak detection
    final peaks = _detectPeaks(floatSamples, sampleRate: sampleRate);
    output.writeln('Detected ${peaks.length} peak(s):');
    for (var idx = 0; idx < peaks.length; idx++) {
      final p = peaks[idx];
      output.writeln(
        '  Peak #${idx + 1}: sample ${p.sampleIndex} at '
        '${p.timeMs.toStringAsFixed(2)} ms '
        '(amp=${p.amplitude.toStringAsFixed(3)})',
      );
    }

    assert(
      peaks.length == playCount,
      'Detected ${peaks.length} peaks, but expected $playCount',
    );

    // 6. How far each sound comes from where the device was at its call. The
    // capture did not begin with the engine's clock, so only the differences
    // between the sounds count.
    //
    // Both are places in the audio that the device takes, not times of a
    // stopwatch: no device takes it at an even pace, and the sound card of a
    // virtual machine can run 10% faster than the time for a second.
    //
    // A sound is heard with the next audio the device takes, a period (11.6 ms)
    // or two at a time. One that is not placed at the playhead waits for the
    // rest of the ring, 186 ms or more, and in the list of peaks it takes the
    // place of another, 60 ms off.
    const maxAllowedSpreadMs = 40.0;
    final delaysMs = [
      for (var i = 0; i < playCount; i++) peaks[i].timeMs - playheadsMs[i],
    ];
    final earliest = delaysMs.reduce(math.min);
    final spread = delaysMs.reduce(math.max) - earliest;
    output.writeln('\nDelay of each sound over the quickest one (ms):');
    for (var i = 0; i < playCount; i++) {
      output.writeln(
        '  Sound ${i + 1}: ${(delaysMs[i] - earliest).toStringAsFixed(2)}',
      );
    }
    output.writeln(
      'Spread: ${spread.toStringAsFixed(2)} ms '
      '(threshold: ${maxAllowedSpreadMs.toStringAsFixed(2)} ms)',
    );

    assert(
      spread <= maxAllowedSpreadMs,
      'The delay of a sound from its call varies by '
      '${spread.toStringAsFixed(2)} ms, more than the tolerance '
      '(${maxAllowedSpreadMs.toStringAsFixed(2)} ms). '
      'Retroactive re-mixing latency test failed!',
    );

    output.writeln(
      'SUCCESS: every sound comes right after its call!',
    );
    // ignore: avoid_print
    print(output);

    // Cleanup
    await SoLoud.instance.disposeSource(sound);
    deinit();
    output.writeln('Latency test PASSED!');
    return output;
  } catch (e) {
    // ignore: avoid_print
    print(output);
    deinit();
    rethrow;
  }
}

/// Represents a detected audio pulse peak in the PCM capture.
class _DetectedPeak {
  const _DetectedPeak({
    required this.sampleIndex,
    required this.amplitude,
    required this.timeMs,
  });

  final int sampleIndex;
  final double amplitude;
  final double timeMs;
}

/// Detects sound pulse peaks in a mono Float32List audio buffer in memory.
List<_DetectedPeak> _detectPeaks(
  Float32List samples, {
  int sampleRate = 44100,
  double threshold = 0.15,
  int minDistanceSamples = 1000,
  int localWindowSamples = 500,
}) {
  final peaks = <_DetectedPeak>[];
  var i = 0;
  final n = samples.length;

  while (i < n) {
    final sample = samples[i].abs();
    if (sample >= threshold) {
      final windowEnd =
          (i + localWindowSamples < n) ? i + localWindowSamples : n;
      var maxIdx = i;
      var maxVal = sample;
      for (var j = i; j < windowEnd; j++) {
        final val = samples[j].abs();
        if (val > maxVal) {
          maxVal = val;
          maxIdx = j;
        }
      }
      peaks.add(
        _DetectedPeak(
          sampleIndex: maxIdx,
          amplitude: maxVal,
          timeMs: (maxIdx / sampleRate) * 1000,
        ),
      );
      i = maxIdx + minDistanceSamples;
    } else {
      i++;
    }
  }

  return peaks;
}
