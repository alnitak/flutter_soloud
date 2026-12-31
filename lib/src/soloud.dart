// ignore_for_file: require_trailing_commas, avoid_positional_boolean_parameters

import 'dart:async';
import 'dart:math' as math;

import 'package:flutter/foundation.dart';
import 'package:flutter/services.dart';
import 'package:flutter_soloud/src/audio_source.dart';
import 'package:flutter_soloud/src/audio_visualization_data.dart';
import 'package:flutter_soloud/src/bindings/android_engine_lifecycle.dart';
import 'package:flutter_soloud/src/bindings/bindings_player.dart';
import 'package:flutter_soloud/src/bindings/native_metadata_ffi.dart'
    if (dart.library.js_interop) 'package:flutter_soloud/src/bindings/native_metadata_web.dart';
import 'package:flutter_soloud/src/bindings/soloud_controller.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_soloud/src/exceptions/exceptions.dart';
import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/helpers/argument_checks.dart';
import 'package:flutter_soloud/src/helpers/looping_region.dart';
import 'package:flutter_soloud/src/helpers/native_library_load_error.dart';
import 'package:flutter_soloud/src/helpers/playback_device.dart';
import 'package:flutter_soloud/src/metadata.dart';
import 'package:flutter_soloud/src/mixer_output_stream_manager.dart';
import 'package:flutter_soloud/src/mixing_bus.dart';
import 'package:flutter_soloud/src/realtime_stream.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:flutter_soloud/src/utils/loader.dart';
import 'package:http/http.dart' as http;
import 'package:logging/logging.dart';
import 'package:meta/meta.dart';

@pragma('vm:entry-point')
void _loadFile(Map<String, dynamic> args) {
  SoLoudController().soLoudFFI.loadFile(
    args['path'] as String,
    LoadMode.values[args['mode'] as int],
    args['counter'] as int,
  );
}

@pragma('vm:entry-point')
({PlayerErrors error, SoundHash soundHash}) _loadMem(
  Map<String, dynamic> args,
) {
  return SoLoudController().soLoudFFI.loadMem(
    args['path'] as String,
    args['buffer'] as Uint8List,
    LoadMode.values[args['mode'] as int],
  );
}

@pragma('vm:entry-point')
({PlayerErrors error, SoundHash soundHash}) _joinTwoSources(
  Map<String, dynamic> args,
) {
  return SoLoudController().soLoudFFI.joinTwoSources(
    args['path'] as String,
    args['bufferLeft'] as Uint8List,
    args['bufferRight'] as Uint8List,
  );
}

/// Whether [buffer] is an ISO BMFF container (M4A / MP4).
bool _isM4aOrMp4(Uint8List buffer) =>
    buffer.length >= 8 &&
    buffer[4] == 0x66 && // 'f'
    buffer[5] == 0x74 && // 't'
    buffer[6] == 0x79 && // 'y'
    buffer[7] == 0x70; // 'p'

/// Whether [buffer] is a raw AAC stream (ADTS or ADIF).
bool _isAac(Uint8List buffer) =>
    buffer.length >= 4 &&
    ((buffer[0] == 0xFF && (buffer[1] & 0xF6) == 0xF0) || // ADTS (layer 00)
        (buffer[0] == 0x41 &&
            buffer[1] == 0x44 &&
            buffer[2] == 0x49 &&
            buffer[3] == 0x46)); // ADIF

/// Whether [buffer] is a raw AC-3 or E-AC-3 stream.
bool _isAc3OrEac3(Uint8List buffer) =>
    buffer.length >= 2 &&
    ((buffer[0] == 0x0B && buffer[1] == 0x77) ||
        (buffer[0] == 0x77 && buffer[1] == 0x0B));

/// Whether [buffer] is in a format the engine has no decoder for on the Web:
/// M4A / MP4 and AAC, which [_loadMemWeb] hands to the browser's decoder, and
/// AC-3 / E-AC-3, which it refuses. The engine cannot stream these, so they
/// go through [_loadMemWeb] also with [LoadMode.disk].
bool _needsWebLoader(Uint8List buffer) =>
    _isM4aOrMp4(buffer) || _isAac(buffer) || _isAc3OrEac3(buffer);

/// Web-specific loader that uses `setBufferStream` with chunked
/// `addAudioDataStream` calls to avoid blocking the UI thread.
///
/// The audio data is added in chunks with yields to the event loop
/// between each chunk, allowing the browser to process UI events.
Future<({PlayerErrors error, SoundHash soundHash})> _loadMemWeb({
  required String path,
  required Uint8List buffer,
  required int sampleRate,
  required Channels channels,
}) async {
  // The more the size of the chunk, the less often we yield, but the more
  // glitches on the UI. The less the size of the chunk, the more often
  // we yield, but the more time it takes to load the sound. 128 KB seems
  // to be a good balance.
  const chunkSize = 128 * 1024; // 128 KB chunks

  // Check if the memory buffer is an ISO BMFF container (M4A / MP4) or
  // AAC / AC-3 / E-AC-3.
  // Using decodeAudioDataWeb decodes standard formats via the browser's native
  // audio decoder without requiring chunk-by-chunk streaming latency.
  final isM4aOrMp4 = _isM4aOrMp4(buffer);
  final isAac = _isAac(buffer);

  if (_isAc3OrEac3(buffer)) {
    SoLoud._log.severe(
      'AC-3 and E-AC-3 audio formats are not supported on Web '
      '(Chrome/Firefox lack Dolby licensing; Safari WebCodecs fails on '
      'raw AC-3 frames). Use AAC, Opus, MP3, FLAC, or WAV.',
    );
    return (
      error: PlayerErrors.audioFormatNotSupported,
      soundHash: const SoundHash.invalid(),
    );
  }

  if (isM4aOrMp4 || isAac) {
    final decoded = await SoLoudController().soLoudFFI.decodeAudioDataWeb(
      buffer,
    );
    if (decoded != null) {
      final ret = SoLoudController().soLoudFFI.setBufferStream(
        1024 * 1024 * 200,
        BufferingType.preserved,
        0.5,
        decoded.sampleRate,
        decoded.channels,
        BufferType.f32le.value,
        null,
        null,
      );

      if (ret.error != PlayerErrors.noError) {
        return ret;
      }

      final pcmBytes = decoded.samples.buffer.asUint8List();
      for (var offset = 0; offset < pcmBytes.length; offset += chunkSize) {
        final end = (offset + chunkSize < pcmBytes.length)
            ? offset + chunkSize
            : pcmBytes.length;
        final chunk = Uint8List.sublistView(pcmBytes, offset, end);

        final error = SoLoudController().soLoudFFI.addAudioDataStream(
          ret.soundHash.hash,
          chunk,
        );

        if (error != PlayerErrors.noError) {
          SoLoudController().soLoudFFI.disposeSound(ret.soundHash);
          return (error: error, soundHash: const SoundHash.invalid());
        }

        if (end < pcmBytes.length) {
          await Future<void>.delayed(Duration.zero);
        }
      }

      final endError = SoLoudController().soLoudFFI.setDataIsEnded(
        ret.soundHash,
      );
      if (endError != PlayerErrors.noError) {
        SoLoudController().soLoudFFI.disposeSound(ret.soundHash);
        return (error: endError, soundHash: const SoundHash.invalid());
      }

      return ret;
    }
  }

  // Create a buffer stream with auto-detection and preserved buffering.
  final ret = SoLoudController().soLoudFFI.setBufferStream(
    // 200 MB max buffer size, not allocated, just a limit for the stream
    1024 * 1024 * 200,
    BufferingType.preserved,
    0.5,
    sampleRate,
    channels.count,
    BufferType.auto.value,
    null,
    null,
  );

  if (ret.error != PlayerErrors.noError) {
    return ret;
  }

  // Add audio data in chunks, yielding between each chunk.
  for (var offset = 0; offset < buffer.length; offset += chunkSize) {
    final end = (offset + chunkSize < buffer.length)
        ? offset + chunkSize
        : buffer.length;
    final chunk = Uint8List.sublistView(buffer, offset, end);

    final error = SoLoudController().soLoudFFI.addAudioDataStream(
      ret.soundHash.hash,
      chunk,
    );

    if (error != PlayerErrors.noError) {
      // Clean up the partially created stream on error.
      SoLoudController().soLoudFFI.disposeSound(ret.soundHash);
      return (error: error, soundHash: const SoundHash.invalid());
    }

    // Yield to the event loop every chunk to keep UI responsive.
    if (end < buffer.length) {
      await Future<void>.delayed(Duration.zero);
    }
  }

  // Mark the stream as ended.
  final endError = SoLoudController().soLoudFFI.setDataIsEnded(ret.soundHash);
  if (endError != PlayerErrors.noError) {
    SoLoudController().soLoudFFI.disposeSound(ret.soundHash);
    return (error: endError, soundHash: const SoundHash.invalid());
  }

  // Ending the data decodes everything still buffered, so a stream that
  // holds no audio now never will: the bytes are empty or not a format the
  // stream decoders understand. Fail like the native loaders do instead of
  // returning a silent source.
  final size = SoLoudController().soLoudFFI.getBufferSize(ret.soundHash);
  if (size.error != PlayerErrors.noError || size.sizeInBytes == 0) {
    SoLoudController().soLoudFFI.disposeSound(ret.soundHash);
    return (
      error: PlayerErrors.fileLoadFailed,
      soundHash: const SoundHash.invalid(),
    );
  }

  return ret;
}

@pragma('vm:entry-point')
Float32List _readSamplesFromFile(Map<String, dynamic> args) {
  return SoLoudController().soLoudFFI.readSamplesFromFile(
    args['completeFileName'] as String,
    args['numSamplesNeeded'] as int,
    startTime: args['startTime'] as double,
    endTime: args['endTime'] as double,
    average: args['average'] as bool,
  );
}

@pragma('vm:entry-point')
Float32List _readSamplesFromMem(Map<String, dynamic> args) {
  return SoLoudController().soLoudFFI.readSamplesFromMem(
    args['buffer'] as Uint8List,
    args['numSamplesNeeded'] as int,
    startTime: args['startTime'] as double,
    endTime: args['endTime'] as double,
    average: args['average'] as bool,
  );
}

/// How SoLoud sets the Android (AAudio) stream's `AudioAttributes` when
/// low-latency is disabled. See [SoLoud.init]'s `androidAAudioAttributes`.
enum AndroidAAudioAttributes {
  /// Tag the stream as `usage = media` / `contentType = music` (default).
  /// Sensible for a media app and capturable by system screen recorders.
  mediaMusic(1),

  /// Leave usage/contentType unset so the app can manage `AudioAttributes`
  /// externally (e.g. via the `audio_session` plugin) without SoLoud
  /// overriding them. The screen-record capture policy is still applied.
  unmanaged(0),

  /// Tag the stream as `usage = voiceCommunication` / `contentType = speech`,
  /// the attributes of a call's far end. Android's own voice processing (the
  /// echo canceller of an input opened with the voice-communication preset,
  /// e.g. flutter_recorder's `AndroidInputPreset.voiceCommunication`) then
  /// takes what SoLoud plays as the other side of the call and removes it from
  /// the microphone. For voice chat and voice assistants on a loudspeaker.
  /// Pair it with the in-communication audio mode, and route to the speaker.
  voiceCommunication(2);

  const AndroidAAudioAttributes(this.value);

  /// The value the native backend takes.
  final int value;
}

/// The main class to call all the audio methods that play sounds.
///
/// This class has a singleton [instance] which represents the (also singleton)
/// instance of the SoLoud (C++) engine.
interface class SoLoud {
  /// The private constructor of [SoLoud]. This prevents developers from
  /// instantiating new instances.
  SoLoud._();

  static final Logger _log = Logger('flutter_soloud.SoLoud');

  /// The controller.
  final _controller = SoLoudController();

  /// This can be used to access all the available filter functionalities
  /// for the player output (formerly called global filters).
  ///
  /// ```dart
  /// await SoLoud.instance.init();
  /// ...
  /// /// activate the filter.
  /// SoLoud.instance.filters.echoFilter.activate();
  ///
  /// /// Later on, deactivate it.
  /// SoLoud.instance.filters.echoFilter.deactivate();
  /// ```
  ///
  /// It's possible to get and set filter parameters:
  /// ```dart
  /// /// Set
  /// SoLoud.instance.filters.echoFilter.delay.value = 0.6;
  /// /// Get
  /// final delayValue = SoLoud.instance.filters.echoFilter.delay.value;
  /// ```
  /// or fade/oscillate a parameter:
  /// ```dart
  /// /// Fade
  /// SoLoud.instance.filters.echoFilter.delay
  ///     .fadeFilterParameter(
  ///       to: 3,
  ///       time: const Duration(milliseconds: 2500),
  ///     );
  /// /// Oscillate
  /// SoLoud.instance.filters.echoFilter.delay
  ///     .oscillateFilterParameter(
  ///       from: 0.4,
  ///       to: 1.8,
  ///       time: const Duration(milliseconds: 2500),
  ///     );
  /// ```
  ///
  /// It's possible to query filter parameters:
  /// ```dart
  /// final delayParams = SoLoud.instance.filters.echoFilter.queryDelay;
  /// ```
  ///
  /// Now with "delayParams" you have access to:
  /// - `toString()` gives the "human readable" parameter name.
  /// - `min` which represent the "shift" minimum accepted value.
  /// - `max` which represent the "shift" maximum accepted value.
  /// - `def` which represent the "shift" default value.
  ///
  late final filters = const FiltersGlobal();

  /// The singleton instance of [SoLoud]. Only one SoLoud instance
  /// can exist in C++ land, so – for consistency and to avoid confusion
  /// – only one instance can exist in Dart land.
  ///
  /// Using this static field, you can get a hold of the single instance
  /// of this class from anywhere. This ability to access global state
  /// from anywhere can lead to hard-to-debug bugs, though, so it is
  /// preferable to encapsulate this and provide it through a facade.
  /// For example:
  ///
  /// ```dart
  /// final audioController = MyAudioController(SoLoud.instance);
  ///
  /// // Now provide the audio controller to parts of the app that need it.
  /// // No other part of the codebase need import `package:flutter_soloud`.
  /// ```
  ///
  /// Alternatively, at least create a field with the single instance
  /// of [SoLoud], and provide that (without the facade, but also without
  /// accessing [SoLoud.instance] from different places of the app).
  /// For example:
  ///
  /// ```dart
  /// class _MyWidgetState extends State<MyWidget> {
  ///   SoLoud? _soloud;
  ///
  ///   void _initializeSound() async {
  ///     // The only place in the codebase that accesses SoLoud.instance
  ///     // directly.
  ///     final soloud = SoLoud.instance;
  ///     await soloud.init();
  ///
  ///     setState(() {
  ///       _soloud = soloud;
  ///     });
  ///   }
  ///
  ///   // ...
  /// }
  /// ```
  static final SoLoud instance = SoLoud._();

  /// A helper for loading files that aren't on disk.
  final SoLoudLoader _loader = SoLoudLoader();

  /// Whether or not is it possible to ask for wave and FFT data.
  bool _isVisualizationEnabled = false;

  /// Controller that emits audio visualization data packets.
  final StreamController<AudioVisualizationData>
  _audioVisualizationEventsController =
      StreamController<AudioVisualizationData>.broadcast();

  /// Stream of audio visualization data packets (wave and/or FFT) of the
  /// engine output, emitted when visualization is enabled with
  /// [setVisualizationEnabled].
  ///
  /// Each mixing bus has its own, see [Bus.audioVisualizationEvents].
  Stream<AudioVisualizationData> get audioVisualizationEvents =>
      _audioVisualizationEventsController.stream;

  /// Whether this Dart isolate has registered native callbacks.
  ///
  /// After a Flutter hot restart, the native engine can survive while the old
  /// isolate's callback bindings are gone. Until callbacks are rebound, the
  /// engine must be treated as not ready from Dart.
  bool _nativeCallbacksInitialized = false;

  /// Invalidates initialization continuations after deinitialization starts.
  int _lifecycleGeneration = 0;

  /// The single in-flight asynchronous native teardown, if any.
  Future<void>? _pendingAsyncDeinit;

  /// Serializes init calls while preserving reinitialization behavior.
  Future<void>? _pendingInitialization;

  /// The current status of the engine. This is `true` when the engine
  /// has been initialized and is immediately ready.
  ///
  /// The result will be `false` in all the following cases:
  ///
  /// - the engine was never initialized
  /// - it's being initialized right now (but not finished yet)
  /// - its most recent initialization failed
  /// - it's being shut down right now
  /// - it has been shut down
  ///
  /// Use [isInitialized] only if you want to check the current status of
  /// the engine synchronously and you don't care that it might be ready soon.
  bool get isInitialized =>
      _nativeCallbacksInitialized &&
      _controller.soLoudFFI.isInited() &&
      _loader.isInitialized;

  /// Backing of [activeSounds], by sound hash and in loading order. Every
  /// `play*()` looks its sound up here, so this is a map and not a list.
  final Map<SoundHash, AudioSource> _activeSounds = {};

  /// The sounds that are _currently being loaded_.
  Iterable<AudioSource> get activeSounds => _activeSounds.values;

  /// The current load counter to build a unique loading key
  int _currentLoadCounter = 0;

  /// Completers for the [loadFile] method
  @internal
  final Map<String, Completer<AudioSource>> loadedFileCompleters = {};

  /// Completers for the [stop] method
  @internal
  final Map<SoundHandle, Completer<void>> voiceEndedCompleters = {};

  /// The sounds that fade out before [disposeSource] disposes them: they
  /// cannot be played meanwhile.
  final Set<SoundHash> _fadingToDispose = {};

  /// How many [disposeAllSources] are fading the sounds out: no sound can be
  /// played meanwhile.
  int _fadingToDisposeAll = 0;

  /// Counts the times all the sounds have been disposed, by
  /// [disposeAllSources] or with the engine. What waits for a fade out
  /// compares it with the value it started with, to know that its sounds and
  /// its voices are gone: their hashes and their handles may by then belong
  /// to other sounds and voices.
  int _soundsEpoch = 0;

  /// The sample rate the engine was initialized with.
  int _sampleRate = 44100;

  /// The sample rate the engine was initialized with.
  int get sampleRate => _sampleRate;

  /// The channels the engine was initialized with.
  Channels _channels = Channels.stereo;

  /// The mix quantum (`bufferSize`) the engine was initialized with.
  int _bufferSize = 2048;

  /// Initializes the audio engine.
  ///
  /// Run this before anything else, and `await` its result in a try/catch.
  /// Only when this method returns without throwing exceptions will the engine
  /// be ready.
  ///
  /// If you call any other methods (such as [play]) before initialization
  /// completes, those calls will be ignored and you will get
  /// a [SoLoudNotInitializedException] exception.
  /// Could throw [SoLoudNoPlaybackDevicesFoundCppException] if there is not a
  /// playback device available or if the given [device] is not found.
  ///
  /// NOTE: Calling this method while the engine is already initialized will
  /// first deinitialize the engine and then reinitialize it. This means
  /// that all sounds will be stopped, and all sound files will be unloaded.
  ///
  /// If [automaticCleanup] is `true`, the temporary directory that
  /// the engine uses for storing sound files will be purged occasionally
  /// (e.g. on shutdown, and on startup in case shutdown never has the chance
  /// to properly finish).
  /// This is especially important when the program plays a lot of
  /// different files during its lifetime (e.g. a music player
  /// loading tracks from the network). For applications and games
  /// that play sounds from assets or from the file system, this is probably
  /// unnecessary, as the amount of data will be finite.
  /// The default is `false`.
  ///
  /// [sampleRate] The sample rate represents the number of samples used, per
  /// second. Typical sample rates are 8000Hz, 22050Hz, 44100Hz and 48000Hz.
  /// Higher the sample rates mean clearer sound, but also bigger files, more
  /// memory and higher processing power requirements.
  /// When the output device works at another rate, the output is converted to
  /// it: [getPlaybackDeviceSampleRate] gives the rate of the device, also
  /// before the engine is initialized.
  ///
  /// [bufferSize] Audio latency generally means the time it takes from
  /// triggering a sound to the sound actually coming out of the speakers.
  /// The smaller the latency, the better.
  ///
  /// Unfortunately, there's always some latency. The primary source of
  /// latency (that a programmer can have any control over) is the size of
  /// audio buffer. Generally speaking, the smaller the buffer, the lower the
  /// latency, but at the same time, the smaller the buffer, the more likely the
  /// system hits buffer underruns (ie, the play head marches on but there's no
  /// data ready to be played) and the sound breaks down horribly.
  /// The default value is 2048.
  ///
  /// [channels] mono, stereo, quad, 5.1, 7.1.
  ///
  /// [lowLatency] selects the audio backend's performance profile and defaults
  /// to `true` (the historical behavior). On Android the low-latency profile
  /// uses AAudio's MMAP path, which cannot be captured by system screen
  /// recorders and leaves little CPU headroom for heavy filters (e.g. the FFT
  /// pitch shift). Pass `false` to use the conservative (legacy mixer) profile
  /// instead: the output becomes capturable by screen recording and gains
  /// callback headroom for DSP, at the cost of higher output latency. Only the
  /// native (miniaudio) backends honor this; the Web backend ignores it.
  ///
  /// [androidAAudioAttributes] (Android, native, `lowLatency: false` only)
  /// controls the AAudio stream's `AudioAttributes`. The default
  /// [AndroidAAudioAttributes.mediaMusic] tags the stream as `usage = media` /
  /// `contentType = music` — sensible for a media app and capturable by screen
  /// recorders. Pass [AndroidAAudioAttributes.unmanaged] if you set the app's
  /// attributes/focus yourself (e.g. via the `audio_session` plugin): SoLoud
  /// then leaves usage/contentType unset so they don't fight your
  /// configuration. Pass [AndroidAAudioAttributes.voiceCommunication] for
  /// voice chat: the platform's echo canceller then removes what SoLoud plays
  /// from a voice-communication microphone. Either way the choice is preserved
  /// across output-device changes. (Note these are the *stream's* attributes;
  /// `audio_session` controls the *focus request* — for correct ducking they
  /// should match.)
  /// Ignored when `lowLatency` is true, on non-Android platforms, and on web.
  ///
  /// [devicePeriodFrames] (native only) the output device period in frames
  /// used when [renderAheadFrames] enables the render-ahead ring. Smaller
  /// values reduce the output-path jitter and the granularity at which new
  /// audio reaches the device, at the cost of more frequent device callbacks.
  /// Defaults to 512 when omitted. Ignored when [renderAheadFrames] is not
  /// set and on web.
  ///
  /// [renderAheadFrames] (native only) enables the render-ahead ring: the
  /// engine mixes this many frames ahead of the output device into an
  /// engine-owned ring buffer, decoupling the device period from
  /// [bufferSize]. This is the prerequisite for low-latency reactive playback
  /// with large mix buffers. When null or 0 (the default) the engine mixes
  /// directly into the device callback as before. Ignored on web.
  /// With the ring enabled the mixing runs on a dedicated render thread and
  /// the device callback only reads the ring, so a slow mix or a busy engine
  /// call does not interrupt the output. Changing a playing voice in a way
  /// the engine cannot replay (its loop region, a seek, unpausing it, its
  /// filters or their parameters) makes events in the next
  /// [renderAheadFrames] fall back to being placed at the end of the ring
  /// instead of at the playhead. So do the end of a voice of a streamed sound
  /// ([LoadMode.disk], a buffer stream), and [setMaxActiveVoiceCount] with
  /// fewer voices than are playing.
  /// With the ring enabled, global filters run at the device playhead on the
  /// frames read from the ring, and the output is clipped after them, as
  /// without the ring. The one difference is that the global volume is
  /// applied when mixing into the ring, so it comes before the global filters
  /// rather than after them (only noticeable with non-linear filters such as
  /// a limiter or compressor).
  Future<void> init({
    PlaybackDevice? device,
    bool automaticCleanup = false,
    int sampleRate = 44100,
    int bufferSize = 2048,
    Channels channels = Channels.stereo,
    bool lowLatency = true,
    AndroidAAudioAttributes androidAAudioAttributes =
        AndroidAAudioAttributes.mediaMusic,
    LinuxAudioBackend linuxAudioBackend = LinuxAudioBackend.auto,
    int? devicePeriodFrames,
    int? renderAheadFrames,
  }) {
    final requestGeneration = _lifecycleGeneration;
    final previous = _pendingInitialization;
    final initialization = _runQueuedInitialization(
      previous: previous,
      requestGeneration: requestGeneration,
      device: device,
      automaticCleanup: automaticCleanup,
      sampleRate: sampleRate,
      bufferSize: bufferSize,
      channels: channels,
      lowLatency: lowLatency,
      androidAAudioAttributes: androidAAudioAttributes,
      linuxAudioBackend: linuxAudioBackend,
      devicePeriodFrames: devicePeriodFrames,
      renderAheadFrames: renderAheadFrames,
    );
    _pendingInitialization = initialization;
    return initialization.whenComplete(() {
      if (identical(_pendingInitialization, initialization)) {
        _pendingInitialization = null;
      }
    });
  }

  Future<void> _runQueuedInitialization({
    required Future<void>? previous,
    required int requestGeneration,
    required PlaybackDevice? device,
    required bool automaticCleanup,
    required int sampleRate,
    required int bufferSize,
    required Channels channels,
    required bool lowLatency,
    required AndroidAAudioAttributes androidAAudioAttributes,
    required LinuxAudioBackend linuxAudioBackend,
    required int? devicePeriodFrames,
    required int? renderAheadFrames,
  }) async {
    if (previous != null) {
      try {
        await previous;
      } catch (_) {
        // A failed initialization must not permanently block a retry.
      }
    }

    if (requestGeneration != _lifecycleGeneration) {
      await _waitForInitializationTeardownAndThrow();
    }
    await _initialize(
      initializationGeneration: requestGeneration,
      device: device,
      automaticCleanup: automaticCleanup,
      sampleRate: sampleRate,
      bufferSize: bufferSize,
      channels: channels,
      lowLatency: lowLatency,
      androidAAudioAttributes: androidAAudioAttributes,
      linuxAudioBackend: linuxAudioBackend,
      devicePeriodFrames: devicePeriodFrames,
      renderAheadFrames: renderAheadFrames,
    );
  }

  Future<void> _initialize({
    required int initializationGeneration,
    PlaybackDevice? device,
    bool automaticCleanup = false,
    int sampleRate = 44100,
    int bufferSize = 2048,
    Channels channels = Channels.stereo,
    bool lowLatency = true,
    AndroidAAudioAttributes androidAAudioAttributes =
        AndroidAAudioAttributes.mediaMusic,
    LinuxAudioBackend linuxAudioBackend = LinuxAudioBackend.auto,
    int? devicePeriodFrames,
    int? renderAheadFrames,
  }) async {
    _log.finest('init() called');

    final pendingDeinit = _pendingAsyncDeinit;
    if (pendingDeinit != null) {
      await pendingDeinit;
    }

    if (initializationGeneration != _lifecycleGeneration) {
      await _waitForInitializationTeardownAndThrow();
    }

    // Do not expose a previous callback registration as ready while this
    // initialization is replacing the native engine and callbacks.
    _nativeCallbacksInitialized = false;
    final bool nativeIsInitialized;
    try {
      nativeIsInitialized = _controller.soLoudFFI.isInited();
    } catch (e) {
      _logNativeLibraryLoadError(e);
      rethrow;
    }

    // Removing these asserts because they could not be true after a
    // hot restart or after calling deinit(). Discussed in #452.
    // Making extra sure no state is dangling after a hot-restart.
    // assert(
    //   voiceEndedCompleters.isEmpty,
    //   'voiceEndedCompleters is not empty. '
    //   'Probably the developer forgot to call deinit().',
    // );
    // assert(
    //   loadedFileCompleters.isEmpty,
    //   'loadedFileCompleters is not empty. '
    //   'Probably the developer forgot to call deinit().',
    // );
    // assert(
    //   _activeSounds.isEmpty,
    //   '_activeSounds is not empty. '
    //   'Probably the developer forgot to call deinit().',
    // );
    voiceEndedCompleters.clear();
    loadedFileCompleters.clear();
    _activeSounds.clear();

    // if `!isInitialized` but the engine is initialized in native, therefore
    // the developer may have carried out a hot reload which does not imply
    // the release of the native player.
    // Just deinit the engine to be re-inited later.
    if (nativeIsInitialized) {
      _log.warning(
        'init() called when the native player is already '
        'initialized. This is expected after a hot restart but not '
        "otherwise. If you see this in production logs, there's probably "
        'a bug in your code. You may have neglected to deinit() SoLoud '
        'during the current lifetime of the app.',
      );
      _controller.soLoudFFI.clearDartCallbackRegistrations();
      await _deinitAsync(invalidateInitialization: false);
      if (initializationGeneration != _lifecycleGeneration) {
        await _waitForInitializationTeardownAndThrow();
      }
    }

    // Android only: tell the plugin this isolate uses the native library, so
    // its engine-teardown hooks never skip the claim and the callbacks about
    // to be created. Sent here: isInited() above has loaded the library, so
    // the plugin's later load is a refcount bump, and nothing that a teardown
    // must undo exists yet. Once acknowledged on this isolate, or found to
    // have no plugin to go to (as under flutter test), it is not sent again,
    // and off Android it never is, so none of those suspends here.
    if (AndroidEngineLifecycle.isPending) {
      await const AndroidEngineLifecycle().markNativeLibraryInUse();
      if (initializationGeneration != _lifecycleGeneration) {
        await _waitForInitializationTeardownAndThrow();
      }
    }

    // Claims the native engine for this FlutterEngine before the device open is
    // dispatched. Only iOS has to go through the platform to do it, and only
    // there does this become a suspension point -- everywhere else the claim is
    // taken with no window for a deinit() to interleave.
    if (_controller.soLoudFFI.usesAsyncEnginePrepare) {
      await _controller.soLoudFFI.prepareEngineInitAsync();
      if (initializationGeneration != _lifecycleGeneration) {
        await _waitForInitializationTeardownAndThrow();
      }
    } else {
      _controller.soLoudFFI.prepareEngineInit();
    }

    // Must be set before the engine opens the device so the backend picks it
    // up at stream creation (and re-applies it on device changes).
    _controller.soLoudFFI.setAndroidAAudioAttributes(
      androidAAudioAttributes.value,
    );
    _log.info('Setting Linux audio backend to $linuxAudioBackend');
    await _controller.soLoudFFI.setLinuxAudioBackend(linuxAudioBackend);

    // The blocking native engine/device initialization runs off the UI thread
    // (via a worker isolate inside the binding) so it no longer freezes the app
    // during startup — the ANR reported in #481.
    final error = await _controller.soLoudFFI.initEngine(
      device?.id ?? -1,
      sampleRate,
      bufferSize,
      channels,
      lowLatency,
      devicePeriodFrames: devicePeriodFrames ?? 0,
      renderAheadFrames: renderAheadFrames ?? 0,
    );
    if (initializationGeneration != _lifecycleGeneration) {
      await _waitForInitializationTeardownAndThrow();
    }
    _logPlayerError(error, from: 'initialize() result');
    if (error == PlayerErrors.noError) {
      /// get the visualization flag from the player on C side.
      /// Eventually we can set this as a parameter during the
      /// initialization with some other parameters like `sampleRate`
      _isVisualizationEnabled = _controller.soLoudFFI.getVisualizationEnabled();

      // Store the initialization parameters for later use.
      _sampleRate = sampleRate;
      _channels = channels;
      _bufferSize = bufferSize;

      // Initialize [SoLoudLoader]
      _loader.automaticCleanup = automaticCleanup;

      try {
        // Register fresh Dart callbacks only after the native player has been
        // reset and re-initialized.
        await _initializeNativeCallbacks();
        if (initializationGeneration != _lifecycleGeneration) {
          await _waitForInitializationTeardownAndThrow();
        }

        await _loader.initialize();
        if (initializationGeneration != _lifecycleGeneration) {
          await _waitForInitializationTeardownAndThrow();
        }
        // Publish Dart readiness only after callbacks, loader state, and the
        // native lifecycle coordinator are all ready.
        _nativeCallbacksInitialized = true;
      } catch (_) {
        // Callback/loader setup is part of initialization. If it fails, tear
        // the native engine back down so no scheduler or device remains alive
        // behind an initialization Future that completed with an error.
        if (_controller.soLoudFFI.isInited()) {
          await deinitAsync();
        }
        rethrow;
      }
    } else {
      _nativeCallbacksInitialized = false;
      _log.severe('initialize() failed with error: $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Changes the output audio device to the one specified in the [newDevice].
  ///
  /// When [newDevice] is omitted, the current system default output device
  /// is selected.
  ///
  /// Note: Android and Web only support one output device, which is the
  /// default device. On iOS the output follows the system audio route:
  /// [listPlaybackDevices] reports only the outputs of the current route, so
  /// there is no other device to switch to from here. macOS, Windows and
  /// Linux can list and select several output devices.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudNoPlaybackDevicesFoundCppException] if the explicitly
  /// selected [newDevice] is no longer present.
  ///
  /// Throws [SoLoudAudioDeviceFailedToStartCppException] if the replacement
  /// output device could not be initialized or started. The engine stays
  /// initialized, but its output device is unavailable.
  ///
  /// Device enumeration and replacement can block, so native platforms run
  /// the operation off the UI isolate. The returned future completes after
  /// replacement and any lifecycle-required restart have finished.
  Future<void> changeDevice({PlaybackDevice? newDevice}) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final deviceId = newDevice?.id ?? -1;
    // Both bindings complete asynchronously now: the native binding runs the
    // device swap in a worker isolate, and on web the multi-threaded
    // (AudioWorklet) WASM build must go through an async ccall (miniaudio
    // spin-waits on emscripten_sleep while the worklet thread starts up).
    final error = await _controller.soLoudFFI.changeDevice(deviceId);
    _logPlayerError(error, from: 'changeDevice() result');
    if (error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Changes the Android AAudio stream's [AndroidAAudioAttributes] while the
  /// engine runs: the output device is reopened with them, keeping loaded
  /// sounds and playing voices, as [changeDevice] does.
  ///
  /// For an app that plays as media and, during voice chat, as a call's far
  /// end ([AndroidAAudioAttributes.voiceCommunication]). Applies only with
  /// `lowLatency: false` (see [init]); does nothing off Android and on web.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Future<void> setAndroidAAudioAttributes(
    AndroidAAudioAttributes attributes,
  ) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (kIsWeb || defaultTargetPlatform != TargetPlatform.android) return;
    _controller.soLoudFFI.setAndroidAAudioAttributes(attributes.value);
    await changeDevice();
  }

  /// Sets the Linux audio backend ([LinuxAudioBackend.auto],
  /// [LinuxAudioBackend.alsa], [LinuxAudioBackend.pulseAudio], or
  /// [LinuxAudioBackend.jack]).
  ///
  /// When called before [init], sets the backend that will be used when
  /// initialized. When called while the engine is running, dynamically
  /// switches the output device. Has no effect on non-Linux platforms.
  Future<void> setLinuxAudioBackend(LinuxAudioBackend backend) async {
    _log.info('Setting Linux audio backend to $backend');
    final error = await _controller.soLoudFFI.setLinuxAudioBackend(backend);
    _logPlayerError(error, from: 'setLinuxAudioBackend() result');
    if (error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Stops the audio output device without deinitializing the engine.
  ///
  /// Only the underlying audio device is stopped. Loaded [AudioSource]s, active
  /// voices, filters and the [isInitialized] state are all left untouched, so
  /// playback resumes exactly where it left off once [startAudioDevice] is
  /// called.
  ///
  /// By default this is a successful no-op while any active, unpaused voice
  /// exists. Set [force] to `true` to stop the device during active playback. A
  /// forced stop does not pause or otherwise mutate voices; a later play,
  /// unpause, or [startAudioDevice] call can start the device normally.
  ///
  /// This is different from [setPause]: stopping the device changes output
  /// availability, while pausing a handle changes that voice's authoritative
  /// state inside SoLoud.
  ///
  /// This is idempotent: calling it while the device is already stopped does
  /// nothing.
  ///
  /// The blocking native device operation runs off the UI thread, so this does
  /// not freeze the app; await the returned future to know when it completed.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Future<void> stopAudioDevice({bool force = false}) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final error = await _controller.soLoudFFI.stopAudioDevice(force: force);
    _logPlayerError(error, from: 'stopAudioDevice() result');
    if (error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Starts or prewarms the audio output device without changing any voice or
  /// loaded [AudioSource]. This uses the same serialized lifecycle path as
  /// automatic startup.
  ///
  /// This is idempotent: calling it while the device is already started does
  /// nothing. It cancels an obsolete pending idle stop, but does not enable a
  /// sticky or permanent keep-alive mode. If the engine remains idle after
  /// startup, the current timeout configured by [setAudioDeviceIdleTimeout]
  /// starts again. Pass `null` to that method for indefinite keep-alive.
  ///
  /// The blocking native device operation runs off the UI thread, so this does
  /// not freeze the app; await the returned future to know when the device is
  /// running again.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Future<void> startAudioDevice() async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final error = await _controller.soLoudFFI.startAudioDevice();
    _logPlayerError(error, from: 'startAudioDevice() result');
    if (error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Logs why the native library could not be loaded, when [e] says so.
  void _logNativeLibraryLoadError(Object e) {
    if (kIsWeb) return;
    final message = nativeLibraryLoadErrorMessage(e, defaultTargetPlatform);
    if (message == null) return;
    debugPrint(message);
    _log.severe(message);
  }

  /// Gets the current state of the audio output device.
  ///
  /// This reports miniaudio's actual current device state, not a pending
  /// scheduler request or the last requested operation. Use it to check
  /// whether the device is currently
  /// [AudioDeviceState.started] (actively delivering audio),
  /// [AudioDeviceState.stopped] (for example after [stopAudioDevice]), or in a
  /// transitional state. Returns [AudioDeviceState.uninitialized] if the engine
  /// has not been initialized.
  ///
  /// This is a cheap, synchronous read and is safe to call at any time,
  /// including before the engine is initialized.
  AudioDeviceState getAudioDeviceState() {
    return _controller.soLoudFFI.getAudioDeviceState();
  }

  /// Lists all OS available playback devices.
  /// Could be called safely even if the engin has not been initialized yet.
  List<PlaybackDevice> listPlaybackDevices() {
    try {
      return _controller.soLoudFFI.listPlaybackDevices();
    } catch (e) {
      _logNativeLibraryLoadError(e);
      rethrow;
    }
  }

  /// The sample rate, in Hz, an output device works at now, or `null` when
  /// the system does not tell.
  ///
  /// [device] is one of [listPlaybackDevices]. When omitted, it is the system
  /// default output device.
  ///
  /// The engine mixes at the `sampleRate` given to [init]. When the device
  /// works at another rate, everything the engine plays is converted to it,
  /// which costs some CPU and a little of the sound's quality. Initializing
  /// the engine at the rate of the device avoids the conversion, and this
  /// method can be called before [init] for that purpose:
  ///
  /// ```dart
  /// final deviceRate = await SoLoud.instance.getPlaybackDeviceSampleRate();
  /// await SoLoud.instance.init(
  ///   sampleRate: deviceRate == 48000 ? 48000 : 44100,
  /// );
  /// ```
  ///
  /// Choose among the rates the app is made for, as above, rather than
  /// passing on whatever the device reports:
  /// - a device can work at 96000 or 192000 Hz. An engine at that rate mixes
  ///   two or four times the samples, and the same `bufferSize` lasts half or
  ///   a quarter of the time.
  /// - a sound whose rate is not the engine's is resampled while it plays,
  ///   one voice at a time. With sounds made at 44100 Hz, an engine at 48000
  ///   Hz moves the conversion from the output to every voice.
  /// - the rate of the device can change later, when the output moves to
  ///   another device or the user changes it in the system settings. The
  ///   engine keeps the rate it was initialized with and converts again.
  ///
  /// It is `null` when the device is not found and where the system opens
  /// the device at whatever rate is asked for: on Linux with ALSA, and on
  /// Android 10 and older.
  ///
  /// On Android and on the web the rate is read by opening an output for a
  /// moment, so call this once, not repeatedly. On Android that takes more
  /// than 100 milliseconds, which is why the call runs off the UI thread on
  /// the native platforms and returns a future.
  Future<int?> getPlaybackDeviceSampleRate({PlaybackDevice? device}) async {
    try {
      final sampleRate = await _controller.soLoudFFI
          .getPlaybackDeviceSampleRate(device?.id ?? -1);
      return sampleRate > 0 ? sampleRate : null;
    } catch (e) {
      _logNativeLibraryLoadError(e);
      rethrow;
    }
  }

  /// Stops the engine and disposes of all resources, including sounds.
  ///
  /// This method is meant to be called when exiting the app. For example
  /// within the `dispose()` of the uppermost widget in the tree
  /// or inside "AppLifecycleListener.onExitRequested".
  ///
  /// This is synchronous: the native teardown (which uninitializes the audio
  /// device) runs on the calling thread. Use [deinitAsync] to run that teardown
  /// off the UI thread when you can await it.
  void deinit() {
    _log.finest('deinit() called');
    _predeinit();
    _controller.soLoudFFI.deinit();
    _postdeinit();
  }

  /// Stops the engine and disposes native resources without blocking the UI
  /// isolate while the native audio device is being stopped.
  Future<void> deinitAsync() async {
    await _deinitAsync(invalidateInitialization: true);
  }

  Future<void> _deinitAsync({required bool invalidateInitialization}) async {
    final existing = _pendingAsyncDeinit;
    if (existing != null) {
      if (invalidateInitialization) {
        _predeinit();
      }
      await existing;
      return;
    }

    _predeinit(invalidateInitialization: invalidateInitialization);
    final teardown = _deinitNativeAsync();
    _pendingAsyncDeinit = teardown;
    try {
      await teardown;
    } finally {
      if (identical(_pendingAsyncDeinit, teardown)) {
        _pendingAsyncDeinit = null;
      }
    }
  }

  void _predeinit({bool invalidateInitialization = true}) {
    _controller.soLoudFFI.requestEngineShutdown();
    if (invalidateInitialization) {
      _lifecycleGeneration++;
    }
    _nativeCallbacksInitialized = false;
    // Ends this isolate's stream with what its capture still owed it.
    if (_mixerOutputStreamManager.hasStream) {
      _mixerOutputStreamManager.stop();
    }
    // A capture still running is another isolate's, or was started without
    // the stream manager, and ends with the engine. Another isolate's stream
    // closes when that isolate stops it or starts again.
    if (_controller.soLoudFFI.isMixerOutputCaptureRunning()) {
      _controller.soLoudFFI.stopMixerOutputCapture();
    }
    if (_isVisualizationEnabled) {
      _controller.soLoudFFI.setVisualizationEnabled(false);
      _isVisualizationEnabled = false;
    }
  }

  Future<void> _deinitNativeAsync() async {
    await _controller.soLoudFFI.deinitAsync();
    _postdeinit();
  }

  void _postdeinit() {
    // Native teardown has completed before this runs, so no native thread can
    // invoke a callback while its owning NativeCallable is being closed.
    _controller.soLoudFFI.disposeNativeCallables();
    _activeSounds.clear();
    _soundsEpoch++;
    _fadingToDispose.clear();
    // The voices ended with the engine, and their voice-ended events will
    // not come: the stops that wait for them are done.
    final pendingStops = voiceEndedCompleters.values.toList();
    voiceEndedCompleters.clear();
    for (final completer in pendingStops) {
      if (!completer.isCompleted) completer.complete();
    }
    // Their sounds are gone: each one completes when its wait ends.
    _pendingSeeks.clear();
    // The native buses died with the engine.
    Buses().invalidateAll();

    // Loads still in flight can no longer receive their file-loaded callback;
    // fail them instead of leaving their futures pending forever.
    final pendingLoads = loadedFileCompleters.values.toList();
    loadedFileCompleters.clear();
    for (final completer in pendingLoads) {
      if (!completer.isCompleted) {
        completer.completeError(
          const SoLoudNotInitializedException(
            'The engine was deinitialized while the sound was loading.',
          ),
        );
      }
    }
  }

  Future<void> _waitForInitializationTeardownAndThrow() async {
    final pendingDeinit = _pendingAsyncDeinit;
    if (pendingDeinit != null) {
      await pendingDeinit;
    }
    throw const SoLoudInitializationStoppedByDeinitException();
  }

  /// Adds [handle] to the playing instances of [sound] after a `play*()`.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if [sound] is not loaded.
  void _registerHandle(
    AudioSource sound,
    SoundHandle handle, {
    required String from,
  }) {
    final activeSound = _activeSounds[sound.soundHash];
    if (activeSound == null) {
      _log.severe(() => '$from: soundHash ${sound.soundHash} not found');
      throw SoLoudSoundHashNotFoundDartException(sound.soundHash);
    }
    // At the voice limit the engine can return a handle that addresses no
    // voice: do not register it.
    if (_controller.soLoudFFI.getIsValidVoiceHandle(handle)) {
      activeSound.handlesInternal.add(handle);
    }
  }

  /// Find the [AudioSource] which owns the given [handle].
  AudioSource? findAudioSourceByHandle(SoundHandle handle) {
    for (final sound in _activeSounds.values) {
      if (sound.handlesInternal.contains(handle)) return sound;
    }
    return null;
  }

  /// Initialize native callbacks.
  /// Here, we are listening for voice handles becoming invalid
  /// when they are stopped/ended from anywhere or when a file has been loaded.
  ///
  /// Currently available:
  ///   - [SoLoudController().soLoudFFI.voiceEndedEvents]
  ///   - [SoLoudController().soLoudFFI.fileLoadedEvents]
  ///
  /// These events are coming from `FlutterSoLoudFfi`. The callbacks
  /// `_voiceEndedCallback` and `_fileLoadedCallback` are called from CPP.
  /// From within these callbacks a new stream event is added and listened here.
  Future<void> _initializeNativeCallbacks() async {
    // Initialize callbacks.
    await _controller.soLoudFFI.setDartEventCallbacks();

    _controller.soLoudFFI.setVisualizationCallback((sourceId, data) {
      // 0 is the engine output, anything else the id of a mixing bus.
      if (sourceId != 0) {
        Buses().dispatchVisualizationData(sourceId, data);
      } else if (_audioVisualizationEventsController.hasListener) {
        _audioVisualizationEventsController.add(data);
      }
    });

    // Listen when a handle becomes invalid because has been stopped/ended.
    if (!_controller.soLoudFFI.voiceEndedEventController.hasListener) {
      _controller.soLoudFFI.voiceEndedEvents.listen((ended) {
        final (:handle, :position) = ended;
        _log.finest('Voice ended event received. Handle: $handle');
        // Removing this UNIQUE [handle] from the `AudioSource` that owns it.

        final soundHandleFound = findAudioSourceByHandle(SoundHandle(handle));

        if (soundHandleFound != null) {
          soundHandleFound.soundEventsController.add((
            event: SoundEventType.handleIsNoMoreValid,
            sound: soundHandleFound,
            handle: SoundHandle(handle),
            position: position,
          ));

          /// Remove this handle from the list
          soundHandleFound.handlesInternal.removeWhere((element) {
            _log.finest('Voice ended event received. Removing handle $handle');
            return element.id == handle;
          });

          if (soundHandleFound.handles.isEmpty) {
            // All instances of the sound have finished.
            soundHandleFound.allInstancesFinishedController.add(null);
          }
          final voiceEndedCompleter = voiceEndedCompleters[SoundHandle(handle)];
          if (voiceEndedCompleter != null && !voiceEndedCompleter.isCompleted) {
            voiceEndedCompleter.complete();
          }

          // if there are no more handles palying and the "autoDispose"
          // parameter has been set, dispose the sound.
          if (soundHandleFound.autoDispose &&
              soundHandleFound.handlesInternal.isEmpty) {
            disposeSource(soundHandleFound);
          }
        } else {
          // A voice that no sound owns, such as the one of a mixing bus
          // (`Bus.playOnEngine`): there is nothing to clear, but a [stop]
          // may be waiting for it.
          final voiceEndedCompleter = voiceEndedCompleters[SoundHandle(handle)];
          if (voiceEndedCompleter != null && !voiceEndedCompleter.isCompleted) {
            voiceEndedCompleter.complete();
          }
        }
      });
    }

    // Listen when a file has been loaded.
    if (!_controller.soLoudFFI.fileLoadedEventsController.hasListener) {
      _controller.soLoudFFI.fileLoadedEvents.listen((result) {
        final error = PlayerErrors.values[result['error'] as int];
        final completeFileName = result['completeFileName'] as String;
        final hash = result['hash'] as int;
        final counter = result['counter'] as int;
        final key = '$completeFileName-$counter';

        final exists = loadedFileCompleters.containsKey(key);
        if (exists) {
          final loadedFileCompleter = loadedFileCompleters[key]!;
          if (hash == 0) {
            loadedFileCompleter.completeError(
              SoLoudCppException.fromPlayerError(error),
            );
            return;
          }

          final newSound = AudioSource(
            SoundHash(hash),
            soundPath: completeFileName,
          );
          _logPlayerError(error, from: 'loadFile() result');
          if (error == PlayerErrors.noError) {
            _activeSounds[newSound.soundHash] = newSound;
          } else if (error == PlayerErrors.fileAlreadyLoaded) {
            // If we are here, the file has been already loaded on C++ side.
            // Add it anyway and display the warning.
            _log.warning(
              () =>
                  "Sound '$completeFileName' was already "
                  'loaded. Prefer loading only once, and reusing the loaded '
                  'sound when playing.',
            );
            _activeSounds[newSound.soundHash] = newSound;
          } else {
            // Other errors are not recoverable. `completeError()` is the only
            // channel that reaches the caller: this runs in a stream listener,
            // and an exception thrown from `onData` bypasses the
            // subscription's `onError` and escapes to the zone, where nobody
            // can catch it. Throwing here would also report the very same
            // failure twice.
            loadedFileCompleter.completeError(
              SoLoudCppException.fromPlayerError(error),
            );
            return;
          }
          if (!loadedFileCompleter.isCompleted) {
            loadedFileCompleter.complete(newSound);
          }
        }
      });
    }

    // Listen player state changes. Most of these are OS notifications and
    // do not work on Android -- see "ma_device_notification_proc" in
    // miniaudio.h, where only `started` and `stopped` are reliable.
    // `audioDeviceStartFailed` is different: the plugin's own lifecycle
    // scheduler emits it, so it is reliable everywhere and is republished on
    // the public [audioDeviceStartFailures] stream.
    if (!_controller.soLoudFFI.stateChangedController.hasListener) {
      _controller.soLoudFFI.stateChangedEvents.listen((newState) {
        _log.fine(() => 'Audio engine state changed: $newState');
        if (_audioDeviceNotificationsController.hasListener) {
          _audioDeviceNotificationsController.add(switch (newState) {
            PlayerStateNotification.started => AudioDeviceNotification.started,
            PlayerStateNotification.stopped => AudioDeviceNotification.stopped,
            PlayerStateNotification.rerouted =>
              AudioDeviceNotification.rerouted,
            PlayerStateNotification.interruptionBegan =>
              AudioDeviceNotification.interruptionBegan,
            PlayerStateNotification.interruptionEnded =>
              AudioDeviceNotification.interruptionEnded,
            PlayerStateNotification.unlocked =>
              AudioDeviceNotification.unlocked,
            PlayerStateNotification.audioDeviceStartFailed =>
              AudioDeviceNotification.startFailed,
          });
        }
        if (newState == PlayerStateNotification.audioDeviceStartFailed) {
          _log.severe(
            'The audio output device could not be started. Playback state is '
            'unchanged, but no audio is being produced until the device can be '
            'started again.',
          );
          if (!_audioDeviceStartFailuresController.isClosed) {
            _audioDeviceStartFailuresController.add(
              AudioDeviceStartFailure.deviceUnavailable,
            );
          }
        }
      });
    }
  }

  final StreamController<AudioDeviceStartFailure>
  _audioDeviceStartFailuresController = StreamController.broadcast();

  /// Reports failures of *automatic* output-device startup.
  ///
  /// Every synchronous playback and unpause API delegates its device start to
  /// the background scheduler: [play], [play3d], [playClocked],
  /// [play3dClocked], [playScheduled], [play3dScheduled], [setPause],
  /// [pauseSwitch], [speechText] and `Bus.playOnEngine`. They create the voice
  /// and return before the start has been attempted, so none of them can throw
  /// when it fails. The backend already rebuilds the device against the current
  /// default output and retries once; this stream reports what is left when
  /// that has also failed.
  ///
  /// Without listening to this, a failed start leaves the engine looking
  /// healthy — valid handles, voices unpaused, [getAudioDeviceState] reporting
  /// [AudioDeviceState.stopped] — while producing silence.
  ///
  /// Voice state is untouched, so recovery is usually:
  ///
  /// ```dart
  /// SoLoud.instance.audioDeviceStartFailures.listen((_) async {
  ///   try {
  ///     await SoLoud.instance.startAudioDevice();
  ///   } on SoLoudAudioDeviceFailedToStartCppException {
  ///     // Still unavailable: tell the user, or back off and retry later.
  ///   }
  /// });
  /// ```
  ///
  /// [startAudioDevice] and [changeDevice] are the exceptions: they await their
  /// device operation and report failures directly to their caller, so they do
  /// not emit here.
  Stream<AudioDeviceStartFailure> get audioDeviceStartFailures =>
      _audioDeviceStartFailuresController.stream;

  final StreamController<AudioDeviceNotification>
  _audioDeviceNotificationsController = StreamController.broadcast();

  /// Every notification the backend sends about the output device, as it
  /// arrives: starts and stops (an idle stop, an automatic start from a play
  /// or unpause, one the OS made), reroutes, interruptions and start
  /// failures. For diagnostics: most come from the OS, and on Android only
  /// [AudioDeviceNotification.started] and [AudioDeviceNotification.stopped]
  /// are reliable (see `ma_device_notification_proc` in miniaudio.h).
  ///
  /// It covers the device between [init] and [deinit] (or [deinitAsync]).
  /// [init] starts the device before it hooks up the notifications, so a
  /// listener may miss the [AudioDeviceNotification.started] of that start,
  /// or may get it: on a backend whose device runs on a thread of its own
  /// (ALSA on Linux, for one), that thread can send it after the hook-up.
  /// Rely on neither: ask [getAudioDeviceState] for the state after [init].
  /// The first notification may also be the
  /// [AudioDeviceNotification.stopped] of an idle stop. [deinit] unhooks the
  /// notifications before it stops the device, so the last one comes before
  /// that stop. Listening before [init] doesn't change any of this. The
  /// stream stays open across [deinit] and the next [init].
  ///
  /// Listening asks nothing of the engine: the notifications arrive whether
  /// or not anything listens, and are dropped while nothing does. Never
  /// emitted on the web.
  Stream<AudioDeviceNotification> get audioDeviceNotifications =>
      _audioDeviceNotificationsController.stream;

  /// Registers a freshly loaded sound, or throws if [error] says it did not
  /// load.
  ///
  /// NOTE: this throws, so it may only be called from a synchronous context
  /// where the exception reaches the caller. Do not use it (or copy its body)
  /// inside a stream listener or another callback invoked by the event loop:
  /// the exception would escape to the zone instead, where it cannot be
  /// caught. Complete a completer with the error there.
  AudioSource _addNewSound(
    PlayerErrors error,
    String completeFileName,
    int hash,
  ) {
    if (hash <= 0 ||
        (error != PlayerErrors.noError &&
            error != PlayerErrors.fileAlreadyLoaded)) {
      throw SoLoudCppException.fromPlayerError(error);
    }
    final newSound = AudioSource(SoundHash(hash), soundPath: completeFileName);
    _logPlayerError(error, from: 'loadFile() result');
    if (error == PlayerErrors.noError) {
      _activeSounds[newSound.soundHash] = newSound;
    } else if (error == PlayerErrors.fileAlreadyLoaded) {
      // If we are here, the file has been already loaded on C++ side.
      // Add it anyway and display the warning.
      _log.warning(
        () =>
            "Sound '$completeFileName' was already "
            'loaded. Prefer loading only once, and reusing the loaded '
            'sound when playing.',
      );
      _activeSounds[newSound.soundHash] = newSound;
    }
    return newSound;
  }

  // ////////////////////////////////////////////////
  // Below all the methods implemented with FFI for the player
  // ////////////////////////////////////////////////

  /// Load a new sound to be played once or multiple times later, from
  /// the file system.
  /// NOTE: this is not available on Web. Use [loadMem] instead.
  ///
  /// Provide the complete [path] of the file to be played.
  ///
  /// When [mode] is [LoadMode.memory], the whole uncompressed RAW PCM
  /// audio is loaded into memory. Used to prevent gaps or lags
  /// when seeking/starting a sound (less CPU, more memory allocated).
  /// If [LoadMode.disk] is used instead, the audio data is loaded
  /// from the given file when needed (more CPU, less memory allocated).
  /// See the [seek] note problem when using [LoadMode.disk].
  ///
  /// The default is [LoadMode.memory].
  ///
  /// [autoDispose] if set to true, this source will be automatically disposed
  /// when all its handles have finished playing. There will be no need to call
  /// [disposeSource] manually.
  ///
  /// Returns the new sound as [AudioSource].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudFileLoadFailedException] if the file could not be loaded.
  ///
  /// If the file is already loaded, it is loaded again as a second,
  /// independent sound with its own memory (and a warning is produced in the
  /// log). Prefer loading it once and reusing the returned [AudioSource].
  Future<AudioSource> loadFile(
    String path, {
    LoadMode mode = LoadMode.memory,
    bool autoDispose = false,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final completer = Completer<AudioSource>();
    final counter = _currentLoadCounter++;
    // Use the path and the counter as a key to avoid collisions.
    // Happens when the same file is loaded multiple times like:
    // ```dart
    // final s1 = SoLoud.instance.loadAsset(path);
    // final s2 = SoLoud.instance.loadAsset(path);
    // await [s1, s2].wait;
    // ```
    //
    // In this case, the second call overwrites the first key in
    // the `loadedFileCompleters` Map because they use the same key (file path).
    // Adding an unique key fixes #247.
    // Also on Windows the DateTime.now().microsecondsSinceEpoch' doesn't have
    // a microsecond precision and could cause collisions when loading the same
    // file multiple times in a short span of time #376, so, instead of that,
    // we use a counter.
    loadedFileCompleters.addAll({'$path-$counter': completer});

    // Build the result chain *before* awaiting the load below: the native
    // file-loaded callback can fire while `compute()` is still awaited, so the
    // completer may already carry an error by the time this method returns.
    //
    // The trailing `ignore()` matters: a future that receives an error while
    // nothing is listening to it yet is reported to the zone as an unhandled
    // async error, which callers cannot catch — so a failed load surfaced
    // twice, once that way and once from the `await` of the returned future.
    // `ignore()` marks it as handled without consuming it, so the caller
    // still gets the exception.
    final result =
        completer.future
            .whenComplete(() {
              loadedFileCompleters.removeWhere(
                (key, __) => key.compareTo('$path-$counter') == 0,
              );
            })
            .then((source) {
              source.autoDispose = autoDispose;
              return source;
            })
          ..ignore();

    await compute(_loadFile, {
      'path': path,
      'mode': mode.index,
      'counter': counter,
    });

    return result;
  }

  /// Load a new sound to be played once or multiple times later, from
  /// a buffer, as [loadFile] loads one from a file. Its [mode] decides
  /// whether it is decoded whole when loaded or as it plays.
  ///
  /// Provide a [path] of the file to be used as a reference to distinguis
  /// this [buffer].
  ///
  /// The [buffer] represents the bytes of a supported audio file (not
  /// RAW data).
  /// It could be also a simple WAV format sequence of manually generated bytes.
  ///
  /// When [mode] is [LoadMode.memory], the audio is decoded whole into
  /// memory as PCM. Used to prevent gaps or lags when seeking/starting a
  /// sound (less CPU, more memory allocated).
  ///
  /// If [LoadMode.disk] is used instead, a copy of the compressed [buffer]
  /// is kept and decoded as the sound plays; the disk is never read (more
  /// CPU, less memory allocated). A format with no decoder that streams it
  /// (M4A/MP4, AAC, AC-3) is decoded whole, as with [LoadMode.memory].
  /// See the [seek] note problem when using [LoadMode.disk].
  /// The default is [LoadMode.memory].
  ///
  /// NOTE: on Web, [LoadMode.memory] feeds the audio data to the engine in
  /// chunks, yielding to the event loop between each chunk to keep the UI
  /// responsive, and keeps every decoded sample. [LoadMode.disk] keeps the
  /// compressed data and decodes it as it plays, as on the other platforms:
  /// the load is quick and takes little memory, and each playing voice
  /// decodes in the audio callback, which runs on the main thread unless the
  /// page is cross-origin isolated. M4A/MP4 and AAC are decoded by the
  /// browser when loaded and are held decoded in memory with either [mode].
  ///
  /// This is the only choice to load a file when using this plugin on the Web
  /// because browsers cannot read directly files from the loal storage.
  ///
  /// [autoDispose] if set to true, this source will be automatically disposed
  /// when all its handles have finished playing. There will be no need to call
  /// [disposeSource] manually.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Future<AudioSource> loadMem(
    String path,
    Uint8List buffer, {
    LoadMode mode = LoadMode.memory,
    bool autoDispose = false,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final completer = Completer<AudioSource>();
    final counter = _currentLoadCounter++;
    loadedFileCompleters.addAll({'$path-$counter': completer});

    // Listen to the completer before awaiting the load below: deinit() can
    // fail it meanwhile, and an error on a future nobody listens to yet is
    // also reported as an uncaught async error. See loadFile().
    final result =
        completer.future
            .whenComplete(() {
              loadedFileCompleters.removeWhere(
                (key, __) => key.compareTo('$path-$counter') == 0,
              );
            })
            .then((source) {
              source.autoDispose = autoDispose;
              return source;
            })
          ..ignore();

    final ({PlayerErrors error, SoundHash soundHash}) ret;
    if (!kIsWeb) {
      ret = await compute(_loadMem, {
        'path': path,
        'buffer': buffer,
        'mode': mode.index,
      });
    } else if (mode == LoadMode.disk && !_needsWebLoader(buffer)) {
      // A stream keeps the compressed bytes and decodes as it plays.
      ret = _controller.soLoudFFI.loadMem(path, buffer, mode);
    } else {
      ret = await _loadMemWeb(
        path: path,
        buffer: buffer,
        sampleRate: _sampleRate,
        channels: _channels,
      );
    }

    /// There is not a callback in cpp that is supposed to add the
    /// "load file event". Manually send this event to have only one
    /// place to do this "loaded" job.
    _controller.soLoudFFI.fileLoadedEventsController.add({
      'error': ret.error.index,
      'completeFileName': path,
      'hash': ret.soundHash.hash,
      'counter': counter,
    });

    return result;
  }

  /// Loads 2 audio buffers and joins them into a single stereo [AudioSource]
  /// (left and right channels).
  ///
  /// Always uses [LoadMode.memory].
  ///
  /// Provide a [path] to be used as a reference to distinguish these buffers.
  ///
  /// The [bufferLeft] and [bufferRight] represent the bytes of supported audio
  /// files (e.g. WAV, MP3, FLAC, OGG).
  /// If the buffers contain non-mono channels, the audio is converted to mono
  /// on the native side before joining.
  /// Both audios are automatically resampled to the player engine's sample
  /// rate so that no real-time resampling is required in the mixer during
  /// playback.
  /// If the lengths are different, the resulting audio length is the max of the
  /// two and the shorter sound is padded with silence.
  ///
  /// [autoDispose] if set to true, this source will be automatically disposed
  /// when all its handles have finished playing. There will be no need to call
  /// [disposeSource] manually.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Future<AudioSource> joinTwoSources(
    String path,
    Uint8List bufferLeft,
    Uint8List bufferRight, {
    bool autoDispose = false,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final completer = Completer<AudioSource>();
    final counter = _currentLoadCounter++;
    loadedFileCompleters.addAll({'$path-$counter': completer});

    // Listen to the completer before awaiting the load below: deinit() can
    // fail it meanwhile, and an error on a future nobody listens to yet is
    // also reported as an uncaught async error. See loadFile().
    final result =
        completer.future
            .whenComplete(() {
              loadedFileCompleters.removeWhere(
                (key, __) => key.compareTo('$path-$counter') == 0,
              );
            })
            .then((source) {
              source.autoDispose = autoDispose;
              return source;
            })
          ..ignore();

    final ret = kIsWeb
        ? _controller.soLoudFFI.joinTwoSources(path, bufferLeft, bufferRight)
        : await compute(_joinTwoSources, {
            'path': path,
            'bufferLeft': bufferLeft,
            'bufferRight': bufferRight,
          });

    /// There is not a callback in cpp that is supposed to add the
    /// "load file event". Manually send this event to have only one
    /// place to do this "loaded" job.
    _controller.soLoudFFI.fileLoadedEventsController.add({
      'error': ret.error.index,
      'completeFileName': path,
      'hash': ret.soundHash.hash,
      'counter': counter,
    });

    return result;
  }

  /// Manager for the mixer output capture stream. It is intentionally separate
  /// from the public API so that the same logic can be reused by
  /// SoLoudIsolate from non-main isolates.
  late final _mixerOutputStreamManager = MixerOutputStreamManager(
    bindings: _controller.soLoudFFI,
    isReady: () => isInitialized,
  );

  ////////////////////////////////////////////////////////////////////
  // Mixer output capture
  ////////////////////////////////////////////////////////////////////

  /// Captures the master mixer output as a [Stream] of [Uint8List] chunks.
  ///
  /// [format] the desired output format. PCM and WAV are supported on all
  /// platforms. The compressed formats (Opus, Vorbis, FLAC) are available when
  /// the plugin is built with the Xiph libraries. The default is PCM F32LE and
  /// it is the only format that doesn't require sample conversion on the
  /// native side, so it is the most efficient and preferred on mobile. Every
  /// format uses the engine sample rate and channel count.
  ///
  /// **WAV caveat:** When [format] is [MixerOutputFormat.wav], the stream emits
  /// a 44-byte header followed by PCM chunks incrementally, just like the other
  /// formats. However, the header size fields are placeholders until capture
  /// stops. To produce a valid WAV file, call [getMixerOutputWavHeader] after
  /// [stopMixerOutputStream] and overwrite the first 44 bytes of the saved file
  /// with the returned header.
  ///
  /// [sampleRate] must be the engine sample rate, or -1 to follow it. Capture
  /// does not resample: another rate throws
  /// [SoLoudInvalidParameterException].
  ///
  /// [channels] must be the engine channel count, or -1 to follow it. Capture
  /// does not remix channels: another count throws
  /// [SoLoudInvalidParameterException].
  ///
  /// [bufferSizeBytes] total size of the circular capture buffer.
  ///
  /// [notificationThresholdBytes] bytes that must be available before a chunk
  /// is emitted. Used for compressed formats and for PCM when
  /// [chunkPCMFrames] is -1; ignored when [chunkPCMFrames] is set.
  ///
  /// [chunkPCMFrames] when set, the stream emits fixed-size chunks containing
  /// exactly this many PCM frames. Only valid for PCM formats; must be at least
  /// 2048. Set to -1 to disable fixed-size chunking and use
  /// [notificationThresholdBytes] instead.
  ///
  /// Returns a [Stream] that yields captured audio data. The stream is closed
  /// when [stopMixerOutputStream] is called or when the engine is deinited.
  Stream<Uint8List> startMixerOutputStream({
    MixerOutputFormat format = MixerOutputFormat.pcmF32le,
    int sampleRate = -1,
    int channels = -1,
    int bufferSizeBytes = 1024 * 1024,
    int notificationThresholdBytes = 4096,
    int chunkPCMFrames = -1,
  }) => _mixerOutputStreamManager.start(
    format: format,
    sampleRate: sampleRate,
    channels: channels,
    bufferSizeBytes: bufferSizeBytes,
    notificationThresholdBytes: notificationThresholdBytes,
    chunkPCMFrames: chunkPCMFrames,
  );

  /// Stops the mixer output capture stream and releases associated resources.
  ///
  /// It stops only a capture this isolate started: one started from a worker
  /// isolate with `SoLoudIsolate.startMixerOutputStream` keeps running.
  void stopMixerOutputStream() => _mixerOutputStreamManager.stop();

  /// Whether mixer output capture is currently active.
  bool get isMixerOutputStreamRunning => _mixerOutputStreamManager.isRunning;

  /// Returns the current 44-byte WAV header for the active mixer output
  /// capture.
  ///
  /// This is only meaningful when the capture format is
  /// [MixerOutputFormat.wav].
  /// Because the WAV container stores the total PCM size in its header, the
  /// header emitted at the start of the stream has placeholder size values.
  /// The stream emits PCM bytes incrementally like the other formats, but the
  /// file is not fully valid until the caller overwrites the first 44 bytes
  /// with the header returned by this method after [stopMixerOutputStream] is
  /// called.
  ///
  /// Returns an empty [Uint8List] if WAV capture is not active or the header
  /// is unavailable.
  Uint8List getMixerOutputWavHeader() {
    return _mixerOutputStreamManager.getWavHeader();
  }

  /// Set up an audio stream.
  ///
  /// [maxBufferSizeBytes] the max buffer size in **bytes**. When adding audio
  /// data using [addAudioDataStream] and this values is reached, the stream
  /// will be considered ended (likewise we called [setDataIsEnded]). This
  /// means that when playing it, it will stop at that point (if loop is
  /// not set). Note that the engine store floats internally, so even if you
  /// add data as `s8`, it will be converted to `f32` internally.
  /// Default is 100 MB (1024 * 1024 * 100).
  ///
  /// [maxBufferSizeDuration] same as [maxBufferSizeBytes] but the size is
  /// calculated based on the [sampleRate] and [channels] parameters.
  /// <br/>**Note:** these parameters don't allocate any memory, but it is just
  /// a limitation on the amount of data that can be added.
  ///
  /// [bufferingType] enum to choose how the buffering will work while playing
  /// the stream. Using [BufferingType.preserved] will preserve the data already
  /// in the buffer while playing it and adding new data.
  /// Using [BufferingType.released] the buffer will free the memory of the
  /// already played data. With this type only one instance (handle) of the
  /// stream can be played at the same time. When it ends, the [AudioSource]
  /// is empty and manually disposed.
  ///
  /// [bufferingTimeNeeds] the buffering time needed in seconds. If a handle
  /// reaches the current buffer length, it will start to buffer pausing it and
  /// waiting until the buffer will have enough data to cover this time.
  /// <br/>**Note:** when using [BufferingType.released], the position of the
  /// stream is always 0: [getPosition] will always return 0.
  ///
  /// [sampleRate] the sample rate. Usually is 22050 or 44100 (CD quality).
  /// When using [format] as `opus`, the sample rate can be 48000, 24000,
  /// 16000, 12000 or 8000. Whatever the sample rate of the incoming data is,
  /// it will be resampled to this value. So, if you are adding Opus data at
  /// 48 KHz, and you set this to 24000, the data will be resampled to 24 KHz.
  ///
  /// [channels] enum to choose the number of channels. The `opus` format
  /// supports only mono and stereo.
  ///
  /// [format] Audio data format. Options: `f32le`, `s8`, `s16le`, `s32le`, or
  /// `auto`, which detects MP3, WAV, FLAC, Ogg (Opus, Vorbis or FLAC), AAC
  /// (ADTS), AC-3 and E-AC-3 from the data. MP4/M4A containers cannot be
  /// streamed. With `auto` the samplerate and channels parameters are
  /// ignored.
  ///
  /// [autoDispose] if set to true, this source will be automatically disposed
  /// when all its handles have finished playing. There will be no need to call
  /// [disposeSource] manually.
  ///
  /// [onBuffering] a callback that is called when starting to buffer
  /// (isBuffering = true) and when the buffering is done (isBuffering = false).
  /// The callback is called with the `handle` which triggered the event and
  /// the `time` in seconds.
  ///
  /// [onMetadata] Callback triggered when starting to add audio data or when
  /// metadata changes while streaming. It returns a `[AudioMetadata] object.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  AudioSource setBufferStream({
    int? maxBufferSizeBytes,
    Duration? maxBufferSizeDuration,
    BufferingType bufferingType = BufferingType.preserved,
    double bufferingTimeNeeds = 2, // 2 seconds of data needed to un-pause
    int sampleRate = 24000,
    Channels channels = Channels.mono,
    BufferType format = BufferType.s16le,
    bool autoDispose = false,
    void Function(bool isBuffering, int handle, double time)? onBuffering,
    void Function(AudioMetadata)? onMetadata,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    // Only [maxBufferSizeDuration] or [maxBufferSizeBytes] must be set.
    assert(
      maxBufferSizeDuration == null || maxBufferSizeBytes == null,
      'Only [maxBufferSizeDuration] or [maxBufferSizeBytes] must be set.',
    );

    var bufferSize = maxBufferSizeBytes ?? 1024 * 1024 * 100; // 100 MB
    if (maxBufferSizeDuration != null) {
      bufferSize =
          (maxBufferSizeDuration.inMilliseconds *
              sampleRate *
              channels.count *
              4) ~/
          1000;
    }

    // Set once the stream is, for its metadata callback.
    AudioSource? newSound;
    final ret = SoLoudController().soLoudFFI.setBufferStream(
      bufferSize,
      bufferingType,
      bufferingTimeNeeds,
      sampleRate,
      channels.count,
      format.value,
      onBuffering,
      onMetadata == null
          ? null
          : (dynamic metadata) {
              final data = kIsWeb
                  ? NativeAudioMetadata.fromJSPointer(metadata as int)
                  : (metadata as NativeAudioMetadata).toAudioMetadata();
              // On the web this runs inside the call into the module that
              // raised it, and the struct lives only that long: read it now,
              // run the app's callback after the call.
              if (kIsWeb) {
                _metadataAfterCall(newSound, data, onMetadata);
              } else {
                onMetadata(data);
              }
            },
    );

    if (ret.error != PlayerErrors.noError) {
      _logPlayerError(ret.error, from: 'setBufferStream() result');
      throw SoLoudCppException.fromPlayerError(ret.error);
    }

    final sound = _addNewSound(ret.error, '', ret.soundHash.hash)
      ..autoDispose = autoDispose;
    newSound = sound;
    return sound;
  }

  /// Runs a stream's [onMetadata] with [data] once the call into the web
  /// module that raised it has returned, as the web binding does a stream's
  /// other callbacks: not if the engine has gone meanwhile, nor the stream
  /// [source] (null if it was raised before the stream was set up).
  void _metadataAfterCall(
    AudioSource? source,
    AudioMetadata data,
    void Function(AudioMetadata) onMetadata,
  ) {
    final epoch = _soundsEpoch;
    scheduleMicrotask(() {
      if (!isInitialized || epoch != _soundsEpoch) return;
      if (source != null &&
          !identical(_activeSounds[source.soundHash], source)) {
        return;
      }
      onMetadata(data);
    });
  }

  /// Resets the buffer of the data stream.
  ///
  /// It happens that when playing a stream, maybe from the web, it is needed
  /// to change it to another source. The player continues to play the already
  /// added audio data to the buffer. This method can be used to reset the
  /// buffer and start with the new audio data.
  ///
  /// [sound] the stream sound to reset.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the [sound] is not found.
  void resetBufferStream(AudioSource sound) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final e = SoLoudController().soLoudFFI.resetBufferStream(sound.soundHash);

    if (e != PlayerErrors.noError) {
      _logPlayerError(e, from: 'resetBufferStream() result');
      throw SoLoudCppException.fromPlayerError(e);
    }
  }

  /// Get the current stream time consumed in seconds of this [sound] of
  /// type [BufferingType.released]. Since the position of this kind of stream
  /// is always 0, this method is useful to know the time already played.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the [sound] is not found.
  ///
  /// Throws a cpp error if the [sound] is not a buffer stream
  /// of type [BufferingType.released].
  Duration getStreamTimeConsumed(AudioSource sound) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final result = SoLoudController().soLoudFFI.getStreamTimeConsumed(
      sound.soundHash,
    );

    if (result.error != PlayerErrors.noError) {
      _logPlayerError(result.error, from: 'getStreamTimeConsumed() result');
      throw SoLoudCppException.fromPlayerError(result.error);
    }

    return result.value.toDuration();
  }

  /// Set the icy metadata integer value. Must be set once before calling
  /// the first time [addAudioDataStream] to be able to get MP3 or OGG Flac
  /// metadata of a stream.
  ///
  /// **Note:** this function is only needed for MP3 and Flac streams. It must
  /// be called before calling [addAudioDataStream] to be able to get the
  /// metadata of a stream. It will set the `icy-metaint` got in the returned
  /// headers of the connection.
  /// When adding data, for example from an online stream, the request
  /// must contain the `icy-metaint` header:
  /// ```dart
  ///   http.StreamedResponse? currentStream;
  ///   http.Client? client = http.Client();
  ///   request.headers.addAll({'Icy-MetaData': '1'});
  ///   currentStream = await client!.send(request);
  /// ```
  /// When the first chunk of data has been received, the `icy-metaint`
  /// value can be read as follows:
  /// ```dart
  /// bool icyMetaIntSent = false;
  /// currentStream!.stream.listen(
  ///   (data) {
  ///     if (!icyMetaIntSent) {
  ///         icyMetaIntSent = true;
  ///         // set it when receiving the first audio chunk
  ///         SoLoud.instance.setBufferIcyMetaInt(
  ///             sound,
  ///             int.parse(currentStream!.headers['icy-metaint'] ?? '0'),
  ///         );
  ///     }
  ///     ...
  ///   ```
  ///
  /// [sound] the audio source.
  ///
  /// [icyMetaInt] the icy metadata integer value: the number of audio bytes
  /// between two metadata blocks, as given by the `icy-metaint` response
  /// header (16000 is a common value). There is no default: until a value
  /// greater than 0 is set, no metadata is stripped from the stream.
  ///
  /// An online radio example is included in
  /// `example/lib/buffer_stream/web_radio.dart`.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setBufferIcyMetaInt(AudioSource sound, int icyMetaInt) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    SoLoudController().soLoudFFI.setBufferIcyMetaInt(
      sound.soundHash,
      icyMetaInt,
    );
  }

  /// This is now deprecated because setting the icy metadata value
  /// is also for Ogg Flac.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  @Deprecated(
    'Use setBufferIcyMetaInt instead. '
    'This will be removed in a future version.',
  )
  void setMp3BufferIcyMetaInt(AudioSource sound, int icyMetaInt) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    SoLoudController().soLoudFFI.setBufferIcyMetaInt(
      sound.soundHash,
      icyMetaInt,
    );
  }

  /// Add audio data to a buffer stream created with [setBufferStream].
  ///
  /// This method and [setDataIsEnded] can also be called from another
  /// `Isolate` (for example inside `compute()`), so audio can be generated
  /// and pushed without freezing the main isolate. The engine must have been
  /// initialized, and the stream created with [setBufferStream], in the main
  /// isolate.
  /// When finishing to add data to the stream, call [setDataIsEnded].
  ///
  /// [source] the audio source to add audio data to.
  ///
  /// [audioChunk] the audio data to add. This is of `Uint8List` type, so if
  /// you want to add any other typed data like `Float32List`, 'Int32List',
  /// 'Int16List' etc, you will have to convert it to `Uint8List`:
  /// `[yourTypedData*List].buffer.asUint8List()`.
  ///
  /// **Example**: compute PCM audio inside an `Isolate`.
  /// ```dart
  /// // This is a global function or a static member of a class.
  /// @pragma('vm:entry-point')
  /// void computePCM(AudioSource pcmAudio) {
  ///   final pcmBuffer = Int8List(1024 * 1024); // 1 MB in bytes
  ///   final random = Random();
  ///   for (var i = 0; i < pcmBuffer.length; i++) {
  ///     // Compose your PCM data here.
  ///     pcmBuffer[i] = random.nextInt(256) - 128;
  ///   }
  ///
  ///   /// Add the PCM data to the audio stream.
  ///   SoLoud.instance
  ///       .addAudioDataStream(pcmAudio, pcmBuffer.buffer.asUint8List());
  ///
  ///   /// Mark the end of the PCM data.
  ///   SoLoud.instance.setDataIsEnded(pcmAudio);
  /// }
  ///
  /// /// A method inside a class to call the `computePCM` function.
  /// Future<void> generate() async {
  ///   /// Create the stream in the main isolate.
  ///   final pcmAudio = SoLoud.instance.setBufferStream(
  ///     maxBufferSizeBytes: 1024 * 1024, // 1 MB in bytes
  ///     format: BufferType.s8, // signed 8 bits
  ///   );
  ///
  ///   /// Generate PCM data inside an Isolate.
  ///   await compute(computePCM, pcmAudio);
  ///   SoLoud.instance.play(pcmAudio);
  /// }
  /// ```
  /// An example is also included in `example/lib/buffer_stream/generate.dart`.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudPcmBufferFullCppException] if trying to add data and the
  /// buffer is full.
  ///
  /// Throws [SoLoudHashIsNotABufferStreamCppException] if the given [source]
  /// is not a buffer stream.
  ///
  /// Throws [SoLoudStreamEndedAlreadyCppException] if trying to add PCM data
  /// but the stream is marked to be ended already, by the user or when the
  /// stream reached its maximum capacity, in this case the stream is
  /// automatically marked to be ended.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffer is out of OS memory or
  /// the given `maxBufferSizeBytes` of the `setBufferStream` call is too
  /// small.
  ///
  /// Throws [SoLoudXiphLibsNotAvailableException] if the Ogg, Opus and
  /// Vorbis libraries are not linked and trying to add audio data in those
  /// formats: the plugin was built with `no_xiph_libs: true` in the
  /// `hooks: user_defines:` of the app's pubspec.yaml. Ref:
  /// https://docs.page/alnitak/flutter_soloud_docs/get_started/no_xiph_libs
  void addAudioDataStream(AudioSource source, Uint8List audioChunk) {
    // Only the native engine state: this method may run in another isolate,
    // which has none of the main isolate's Dart state (see [isInitialized]).
    if (!_controller.soLoudFFI.isInited()) {
      throw const SoLoudNotInitializedException();
    }

    if (audioChunk.isEmpty) {
      return;
    }

    final e = SoLoudController().soLoudFFI.addAudioDataStream(
      source.soundHash.hash,
      audioChunk,
    );

    if (e != PlayerErrors.noError) {
      if (e == PlayerErrors.xiphLibsNotFound) {
        _logPlayerError(e, from: 'addAudioDataStream() result');
        throw const SoLoudXiphLibsNotAvailableException();
      }
      _logPlayerError(e, from: 'addAudioDataStream() result');
      throw SoLoudCppException.fromPlayerError(e);
    }
  }

  /// Set the end of the data stream.
  ///
  /// Calling this method is mandatory to be sure the engine knows when the
  /// stream is ended and all the data has been added and decoded.
  ///
  /// Marking the stream as ended allows the engine to handle the stop event
  /// when the end of the data stream is reached, or to loop the audio if
  /// looping is enabled.
  ///
  /// [sound] the stream sound.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the [sound] is not found.
  void setDataIsEnded(AudioSource sound) {
    // Like [addAudioDataStream], this may run in another isolate.
    if (!_controller.soLoudFFI.isInited()) {
      throw const SoLoudNotInitializedException();
    }
    final e = SoLoudController().soLoudFFI.setDataIsEnded(sound.soundHash);

    if (e != PlayerErrors.noError) {
      _logPlayerError(e, from: 'setDataIsEnded() result');
      throw SoLoudCppException.fromPlayerError(e);
    }
  }

  /// Get the current buffer size in bytes of this sound.
  /// [sound] the sound.
  ///
  /// **NOTE**: the returned value is in bytes and since by default uses floats,
  /// the returned value should be divided by 4 and by the number of channels
  /// to have the number of samples.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the [sound] is not found.
  int getBufferSize(AudioSource sound) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final e = SoLoudController().soLoudFFI.getBufferSize(sound.soundHash);

    if (e.error != PlayerErrors.noError) {
      _logPlayerError(e.error, from: 'getBufferSize() result');
      throw SoLoudCppException.fromPlayerError(e.error);
    }
    return e.sizeInBytes;
  }

  /// Set up a pull-based audio stream.
  ///
  /// The engine requests encoded data on demand via the [onMoreDataIsNeeded]
  /// callback. The user fetches the bytes from any source (network, file,
  /// decryption) and feeds them back with [addPullBufferDataStream].
  ///
  /// [bufferSizeBytes] the decoded circular buffer size in **bytes**. This is
  /// the maximum amount of decoded audio that will be kept in memory. For
  /// example, 10 MB at 44100 Hz stereo float32 holds roughly 30 seconds of
  /// audio. Default is 10 MB (1024 * 1024 * 10).
  ///
  /// [bufferTriggerPosition] the position inside the decoded circular buffer,
  /// as a normalized fraction in the range `[0.0, 1.0]`, where
  /// [onMoreDataIsNeeded] is fired. A value of `0.0` means the callback is
  /// fired as soon as the buffer has any room (i.e. at the start), `1.0` means
  /// it is fired only when the buffer is exhausted (at the end), and `0.5`
  /// means it is fired when playback reaches the middle of the buffer. Values
  /// outside this range are clamped. Default is `0.8` (request more data when
  /// the buffer is down to the last 20%).
  ///
  /// [sampleRate] the sample rate of the decoded audio. Usually 22050 or
  /// 44100. Ignored when [format] is [BufferType.auto].
  ///
  /// [channels] the number of channels. Ignored when format is
  /// [BufferType.auto].
  ///
  /// [format] audio data format. Options: `f32le`, `s8`, `s16le`, `s32le`, or
  /// `auto`, which detects MP3, WAV, FLAC, Ogg (Opus, Vorbis or FLAC), AAC
  /// (ADTS), AC-3 and E-AC-3 from the data. MP4/M4A containers cannot be
  /// streamed. With `auto` the [sampleRate] and [channels] parameters are
  /// ignored.
  ///
  /// [audioSizeBytes] total size in **bytes** of the original encoded or PCM
  /// stream. Used to determine the total audio duration and to request the
  /// tail chunk for Ogg formats where the duration is not in the header.
  ///
  /// [autoDispose] if true, this source will be automatically disposed when
  /// all its handles have finished playing.
  ///
  /// [onBuffering] called with `isBuffering` true when the sound runs out of
  /// decoded audio, or nearly, before the end of the stream. The sound is then
  /// paused, and its position holds, until enough audio is buffered again
  /// (half a second, or less with a small buffer or at the end of the
  /// stream); then it resumes and this is called with `isBuffering` false. A
  /// sound played before its first data starts with such a wait. `time` is
  /// the decoded audio buffered, in seconds. A pause by the user during the
  /// wait holds: the sound stays paused, and the end of the wait is still
  /// reported.
  ///
  /// [onMetadata] called when the stream format is detected and metadata is
  /// available.
  ///
  /// [onAudioDuration] called once the total audio duration has been
  /// determined.
  ///
  /// [onMoreDataIsNeeded] called when the engine needs more encoded audio data.
  /// The parameter is the byte offset in the original encoded stream. The user
  /// decides how many bytes to fetch and must call [addPullBufferDataStream]
  /// to feed the data back. The same offset can be asked for again: the data
  /// is not kept once it has been played, so a seek back, a looping sound and
  /// a [play] after the sound has ended or was stopped need it once more.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  AudioSource setPullBufferStream({
    int bufferSizeBytes = 1024 * 1024 * 10, // 10 MB
    double bufferTriggerPosition = 0.8,
    int sampleRate = 44100,
    Channels channels = Channels.stereo,
    BufferType format = BufferType.auto,
    int audioSizeBytes = 0,
    bool autoDispose = false,
    void Function(bool isBuffering, int handle, double time)? onBuffering,
    void Function(AudioMetadata)? onMetadata,
    void Function(double duration)? onAudioDuration,
    void Function(int offset)? onMoreDataIsNeeded,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    if (audioSizeBytes == 0) {
      throw SoLoudCppException.fromPlayerError(PlayerErrors.invalidParameter);
    }

    // Set once the stream is, for its metadata callback.
    AudioSource? newSound;
    final ret = SoLoudController().soLoudFFI.setPullBufferStream(
      bufferSizeBytes,
      bufferTriggerPosition,
      sampleRate,
      channels.count,
      format.value,
      audioSizeBytes,
      onBuffering,
      onMetadata == null
          ? null
          : (dynamic metadata) {
              final data = kIsWeb
                  ? NativeAudioMetadata.fromJSPointer(metadata as int)
                  : (metadata as NativeAudioMetadata).toAudioMetadata();
              // On the web this runs inside the call into the module that
              // raised it, and the struct lives only that long: read it now,
              // run the app's callback after the call.
              if (kIsWeb) {
                _metadataAfterCall(newSound, data, onMetadata);
              } else {
                onMetadata(data);
              }
            },
      onMoreDataIsNeeded,
      onAudioDuration,
    );

    if (ret.error != PlayerErrors.noError) {
      _logPlayerError(ret.error, from: 'setPullBufferStream() result');
      throw SoLoudCppException.fromPlayerError(ret.error);
    }

    final sound = _addNewSound(ret.error, '', ret.soundHash.hash)
      ..autoDispose = autoDispose;
    newSound = sound;
    return sound;
  }

  /// Reset the pull buffer stream.
  ///
  /// [sound] the pull buffer stream sound.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void resetPullBufferStream(AudioSource sound) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final e = SoLoudController().soLoudFFI.resetPullBufferStream(
      sound.soundHash,
    );

    if (e != PlayerErrors.noError) {
      _logPlayerError(e, from: 'resetPullBufferStream() result');
      throw SoLoudCppException.fromPlayerError(e);
    }
  }

  /// Add encoded audio data to a pull buffer stream.
  ///
  /// [source] the pull buffer audio source.
  ///
  /// [audioChunk] the encoded audio data to add. The format is determined by
  /// the format parameter passed to [setPullBufferStream].
  ///
  /// [offset] the byte offset of this chunk in the original encoded stream:
  /// pass the one [setPullBufferStream]'s `onMoreDataIsNeeded` gave. A chunk
  /// for an offset the stream no longer waits for, such as one asked for
  /// before a seek that arrives after it, is dropped. 0 is an offset like any
  /// other: the stream asks for it at the start, after a seek to the start
  /// and when a looping sound starts again. Without [offset] the chunk is
  /// always taken as the next one, wherever it comes from. The chunks the
  /// engine asks for out of order, to find the duration of an Ogg stream, are
  /// taken too.
  ///
  /// Returns [PlayerErrors.noError] if success.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [offset] is negative.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the [source] is not
  /// found.
  ///
  /// Throws a [SoLoudCppException] if the data could not be added, for
  /// example when [source] is not a pull buffer stream.
  PlayerErrors addPullBufferDataStream(
    AudioSource source,
    Uint8List audioChunk, {
    int? offset,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (offset != null && offset < 0) {
      throw ArgumentError.value(offset, 'offset', 'must not be negative');
    }

    if (audioChunk.isEmpty) {
      return PlayerErrors.noError;
    }

    final result = SoLoudController().soLoudFFI.addPullBufferDataStream(
      source.soundHash.hash,
      audioChunk,
      offset: offset,
    );

    if (result != PlayerErrors.noError) {
      _logPlayerError(result, from: 'addPullBufferDataStream() result');
      throw SoLoudCppException.fromPlayerError(result);
    }

    return result;
  }

  /// Get the current decoded time range of the pull buffer stream.
  ///
  /// [source] the pull buffer stream sound.
  ///
  /// Returns the start and end positions, in seconds, of the decoded audio
  /// currently stored in the pull buffer stream.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the [source] is not
  /// found.
  ({PlayerErrors error, Duration startTime, Duration endTime})
  getPullBufferTimeRange(AudioSource source) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final result = SoLoudController().soLoudFFI.getPullBufferTimeRange(
      source.soundHash.hash,
    );

    if (result.error != PlayerErrors.noError) {
      _logPlayerError(result.error, from: 'getPullBufferTimeRange() result');
      throw SoLoudCppException.fromPlayerError(result.error);
    }

    return (
      error: result.error,
      startTime: result.startTime.toDuration(),
      endTime: result.endTime.toDuration(),
    );
  }

  /// Load a new sound to be played once or multiple times later, from
  /// an asset.
  ///
  /// Provide the [key] of the asset to load (e.g. `assets/sound.mp3`).
  ///
  /// You can provide a custom [assetBundle]. By default, the [rootBundle]
  /// is used.
  ///
  /// Since SoLoud can only play from files, the asset will be copied to
  /// a temporary file, and that file will be used to load the sound.
  ///
  /// [autoDispose] if set to true, this source will be automatically disposed
  /// when all its handles have finished playing. There will be no need to call
  /// [disposeSource] manually.
  ///
  /// Throws a [FlutterError] if the asset is not found.
  ///
  /// Throws a [SoLoudTemporaryFolderFailedException] if there was a problem
  /// creating the temporary file that the asset will be copied to.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudFileLoadFailedException] if the file could not be loaded.
  ///
  /// Returns the new sound as [AudioSource].
  ///
  /// If the file is already loaded, it is loaded again as a second,
  /// independent sound with its own memory (and a warning is produced in the
  /// log). Prefer loading it once and reusing the returned [AudioSource].
  Future<AudioSource> loadAsset(
    String key, {
    LoadMode mode = LoadMode.memory,
    AssetBundle? assetBundle,
    bool autoDispose = false,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final newAudioSource = await _loader.loadAsset(
      key,
      mode,
      assetBundle: assetBundle,
      autoDispose: autoDispose,
    );
    newAudioSource.soundPath = key;

    return newAudioSource;
  }

  /// Load a new sound to be played once or multiple times later, from
  /// a network URL.
  ///
  /// Provide the [url] of the sound to load.
  ///
  /// Optionally, you can provide your own [httpClient]. This is a good idea
  /// if you're loading several files in a short span of time (such as
  /// on program startup). When no [httpClient] is provided,
  /// a new one will be created (and closed afterwards) for each call.
  ///
  /// Since SoLoud can only play from files, the downloaded data will be
  /// copied to a temporary file, and that file will be used to load the sound.
  ///
  /// [autoDispose] if set to true, this source will be automatically disposed
  /// when all its handles have finished playing. There will be no need to call
  /// [disposeSource] manually.
  ///
  /// Throws [FormatException] if the [url] is invalid.
  ///
  /// Throws [SoLoudNetworkStatusCodeException] if the request fails
  /// with a non-`200` status code.
  ///
  /// Throws a [SoLoudTemporaryFolderFailedException] if there was a problem
  /// creating the temporary file that the asset will be copied to.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudFileLoadFailedException] if the file could not be loaded.
  ///
  /// Returns the new sound as [AudioSource].
  ///
  /// If the file is already loaded, it is loaded again as a second,
  /// independent sound with its own memory (and a warning is produced in the
  /// log). Prefer loading it once and reusing the returned [AudioSource].
  Future<AudioSource> loadUrl(
    String url, {
    LoadMode mode = LoadMode.memory,
    http.Client? httpClient,
    bool autoDispose = false,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }

    final newAudioSource = await _loader.loadUrl(
      url,
      mode,
      httpClient: httpClient,
      autoDispose: autoDispose,
    );
    newAudioSource.soundPath = url;

    return newAudioSource;
  }

  /// Load a new waveform to be played once or multiple times later.
  ///
  /// Specify the type of the waveform (such as sine or square or saw)
  /// with [waveform].
  ///
  /// You must also specify if the waveform should be a [superWave],
  /// and what the superwave's [scale] and [detune] should be.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [scale] or [detune] is NaN or infinite.
  ///
  /// Returns the new sound as [AudioSource].
  Future<AudioSource> loadWaveform(
    WaveForm waveform,
    bool superWave,
    double scale,
    double detune,
  ) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(scale, 'scale');
    checkFinite(detune, 'detune');
    final ret = _controller.soLoudFFI.loadWaveform(
      waveform,
      superWave,
      scale,
      detune,
    );

    if (ret.error == PlayerErrors.noError) {
      final newSound = AudioSource(ret.soundHash);
      _activeSounds[newSound.soundHash] = newSound;
      return newSound;
    }
    _logPlayerError(ret.error, from: 'loadWaveform() result');
    throw SoLoudCppException.fromPlayerError(ret.error);
  }

  /// Set a waveform type to the given sound: see [WaveForm] enum.
  ///
  /// Provide the [sound] for which to change the waveform type,
  /// and the new [newWaveform].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setWaveform(AudioSource sound, WaveForm newWaveform) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setWaveform(sound.soundHash, newWaveform);
  }

  /// If this sound is a `superWave` you can change the scale at runtime.
  ///
  /// Provide the [sound] for which to change the scale,
  /// and the new [newScale].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setWaveformScale(AudioSource sound, double newScale) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setWaveformScale(sound.soundHash, newScale);
  }

  /// If this sound is a `superWave` you can change the detune at runtime.
  ///
  /// Provide the [sound] for which to change the detune,
  /// and the new [newDetune].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setWaveformDetune(AudioSource sound, double newDetune) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setWaveformDetune(sound.soundHash, newDetune);
  }

  /// Set the frequency of the given waveform sound.
  ///
  /// Provide the [sound] for which to change the scale,
  /// and the new [newFrequency].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setWaveformFreq(AudioSource sound, double newFrequency) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setWaveformFreq(sound.soundHash, newFrequency);
  }

  /// Set the given waveform sound's super wave flag.
  ///
  /// Provide the [sound] for which to change the flag,
  /// and the new [superwave] value.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setWaveformSuperWave(AudioSource sound, bool superwave) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setWaveformSuperWave(
      sound.soundHash,
      superwave ? 1 : 0,
    );
  }

  /// Create a new audio source from the given [textToSpeech].
  ///
  /// Returns the new sound as [AudioSource].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for the speech. In that case no audio source
  /// is created.
  ///
  /// Device startup is requested after the voice has been created and runs off
  /// the UI thread, so this does not report output-device failures. Use
  /// [startAudioDevice] when you need to observe them.
  AudioSource speechText(String textToSpeech) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final ret = _controller.soLoudFFI.speechText(textToSpeech);

    _logPlayerError(ret.error, from: 'speechText() result');
    if (ret.error == PlayerErrors.noError) {
      final newSound = AudioSource(SoundHash(ret.handle.id));
      _activeSounds[newSound.soundHash] = newSound;
      return newSound;
    }
    throw SoLoudCppException.fromPlayerError(ret.error);
  }

  /// Play an already-loaded sound identified by [sound]. Creates a new
  /// playing instance of the sound, and returns its [SoundHandle].
  ///
  /// [busId] is the bus on which to play the sound. By default it is 0,
  /// which means the sound will be played on the default player engine. If
  /// a mixing bus has already been created, you can provide its [busId] to
  /// play the sound on that bus or you can use the comfy [Bus.play] method.
  /// See [Bus] for more information.
  ///
  /// You can provide the [volume], where `1.0` is full volume and `0.0`
  /// is silent. Defaults to `1.0`.
  ///
  /// You can provide [pan] for the sound, with `0.0` centered,
  /// `-1.0` fully left, and `1.0` fully right. Defaults to `0.0`.
  ///
  /// Set [paused] to `true` if you want the new sound instance to
  /// start paused. This is helpful if you want to change some attributes
  /// of the sound instance before you play it. For example, you could
  /// call [setRelativePlaySpeed] or [setProtectVoice] on the sound before
  /// un-pausing it. Creating a paused instance does not start the output
  /// device; unpausing the valid handle later starts it.
  ///
  /// To play a looping sound, set [looping] to `true`. You can also
  /// define the half-open region to loop by setting [loopingStartAt] and
  /// [loopingEndAt]. The start defaults to the beginning of the sound, and a
  /// `null` end uses the natural end of the [sound]. An end beyond the source
  /// duration also loops at the natural end. Looping requires a source that
  /// can seek back to the start, so [BufferingType.released] is unsupported.
  ///
  /// [loopingStartOffsetAt] optional exact frame offset to restart
  /// looping from.
  ///
  /// [loopingEndOffsetAt] optional exact frame offset to loop before.
  ///
  /// Note: frame offset looping and Duration-based looping are
  /// mutually exclusive.
  ///
  /// [scale] relative playback speed multiplier (1.0 = normal speed). It is
  /// never slower than 0.05, as with [setRelativePlaySpeed], and a negative
  /// one is the same speed with [reverse].
  ///
  /// With [reverse] the sound plays backwards: from its end to its beginning
  /// or, with [looping], from the end of its loop region, where it goes on
  /// from each time it has reached the start of it:
  ///
  /// ```dart
  /// final handle = SoLoud.instance.play(cymbal, reverse: true);
  /// ```
  ///
  /// A sound can also be turned while it plays. See [setReverse] for that,
  /// and for the sounds that can play backwards.
  ///
  /// The sound starts at its [volume] from its first sample. When it does
  /// not start from silence (a loop region set with [loopingStartAt], a
  /// sound moved with [seek] before it is resumed, a recording cut in the
  /// middle of a wave) that is heard as a click. With [fadeIn] greater than
  /// zero the sound fades in from silence over that time:
  ///
  /// ```dart
  /// final handle = SoLoud.instance.play(
  ///   sound,
  ///   fadeIn: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// Removing the click is what [fadeIn] is for: 10 to 20 milliseconds are
  /// enough (see [stop] for how to choose the time). How long it lasts is
  /// up to the caller: a longer one is a fade in that is heard, as for
  /// music that rises from silence.
  ///
  /// The fade does not use the volume of the sound: [getVolume] gives
  /// [volume] all along, and [fadeVolume] can run at the same time. It is
  /// made once, when the sound starts and not when it loops. A sound started
  /// with [paused] fades in when it is resumed.
  ///
  /// [preservePitch] if not `null`, the sound keeps its pitch from its first
  /// sample: its speed ([scale], [setRelativePlaySpeed]) changes how long it
  /// lasts and not its pitch, with this mode (see [setPreservePitch] for the
  /// modes, their limits and the memory they take):
  ///
  /// ```dart
  /// final handle = SoLoud.instance.play(
  ///   podcast,
  ///   scale: 1.5,
  ///   preservePitch: PreservePitchMode.speech,
  /// );
  /// ```
  ///
  /// Where it has no effect (see [setPreservePitch]) the speed changes the
  /// pitch as without it, and a warning goes to the log, except for a
  /// stream with `BufferType.auto` that has no audio data yet (see
  /// [setPreservePitch]).
  ///
  /// **When to use [play] vs [playClocked | playScheduled]:** [play] starts
  /// the sound at the next output buffer boundary, so it has the lowest
  /// possible latency (0–1 buffer) and supports [paused] and [looping].
  /// The downside is that the start time is quantized to buffer boundaries:
  /// sounds launched rapidly within the same buffer all start at the same
  /// sample and "clump" together, and periodic sounds (eg a metronome)
  /// get audibly irregular spacing, especially with large buffer sizes.
  /// Use [playClocked | playScheduled] instead when the *timing* of the
  /// sounds matters (scheduled or rhythmic playback);
  /// use [play] for one-shot, reactive sounds where "as soon as
  /// possible" is the right answer.
  ///
  /// This method is synchronous and returns the [SoundHandle] of the new sound
  /// instance immediately. For an unpaused instance, output-device startup is
  /// requested only after the voice has been created and registered
  /// successfully.
  ///
  /// **NOTE**: by default, the maximum number of sounds you can play is 16 and
  /// it can be changed with [setMaxActiveVoiceCount]. If this limit is reached
  /// and other instances of the same sound are played, the oldest one will be
  /// stopped to make room to play the new sound. If there are no instances of
  /// the sound and the max limit is reached, a warning will be printed and the
  /// sound will not play. This is not an error: no exception is thrown and the
  /// returned handle does not address any voice.
  ///
  /// An unpaused voice requests output-device startup only after it has been
  /// created successfully, and that startup runs off the UI thread. This method
  /// therefore does not report output-device failures; with [paused] set to
  /// `true` no device is requested at all. Use [startAudioDevice] when you need
  /// to observe a device-start failure.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [volume], [pan] or [scale] is NaN or infinite,
  /// or if [fadeIn] is negative.
  ///
  /// Throws [SoLoudBufferStreamCanBePlayedOnlyOnceCppException] if we try to
  /// play a BufferStream using `release` buffer type more than once.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the given [sound]
  /// is not found.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this sound.
  ///
  /// Throws [SoLoudFileNotFoundException] if [sound] streams from a file
  /// ([LoadMode.disk]) that has been deleted or moved since it was loaded.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers for [preservePitch]
  /// could not be allocated, or the copies of the music mode would not fit
  /// in their room (see [setPreservePitch]): the sound does not play.
  ///
  /// Throws [SoLoudNotImplementedException] if the sound has to start
  /// backwards ([reverse], or a negative [scale]) and cannot (see
  /// [setReverse]), or [preservePitch] is given too.
  SoundHandle play(
    AudioSource sound, {
    int busId = 0,
    double volume = 1,
    double pan = 0,
    bool paused = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    double scale = 1,
    bool reverse = false,
    Duration fadeIn = Duration.zero,
    PreservePitchMode? preservePitch,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(volume, 'volume');
    checkFinite(pan, 'pan');
    checkFinite(scale, 'scale');
    if (fadeIn.isNegative) {
      throw ArgumentError.value(fadeIn, 'fadeIn', 'must not be negative');
    }
    validateLoopRegion(
      start: loopingStartAt,
      end: loopingEndAt,
      startOffset: loopingStartOffsetAt,
      endOffset: loopingEndOffsetAt,
    );
    _checkNotFadingToDispose(sound, from: 'play()');
    final ret = _controller.soLoudFFI.play(
      sound.soundHash,
      busId: busId,
      volume: volume,
      pan: pan,
      paused: paused,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      scale: _signedScale(scale, reverse: reverse),
      fadeIn: fadeIn,
      preservePitch: preservePitch,
    );
    if (!_checkPlaybackResult(
      ret,
      from: 'play()',
      reverse: reverse || scale < 0,
      preservePitch: preservePitch,
    )) {
      // Non-blocking failure: nothing is playing, so don't register
      // the zeroed handle against the audio source.
      return ret.newHandle;
    }

    _registerHandle(sound, ret.newHandle, from: 'play()');

    return ret.newHandle;
  }

  /// Variant of [play] that takes an additional parameter, the time offset
  /// for the sound.
  ///
  /// While the vanilla [play] tries to play sounds as soon as possible,
  /// [playClocked] will delay the start of sounds so that rapidly launched
  /// sounds don't all get clumped to the start of the next outgoing sound
  /// buffer.
  ///
  /// [soundTime] is your app's "physics time". The first clocked play (after
  /// init, after the output device has stopped, as it does by itself when
  /// idle, or after the physics clock is restarted) anchors that time to the
  /// audio output clock, leading by two output buffers to keep at least one
  /// buffer of scheduling slack at any phase and absorb the jitter of the
  /// caller's clock. When the output device is stopped, the play starts it
  /// too, and leads by more only if the device takes more than that at once
  /// to start.
  /// Subsequent calls are then scheduled with sample accuracy relative to
  /// that anchor, so the spacing between sounds matches the spacing of the
  /// given times even when several calls land inside the same output buffer
  /// or the buffer size is large. The clock of an output device never runs
  /// exactly like the one of the app: the anchor follows it in steps too small
  /// to be heard, so that the sounds stay in time for hours.
  ///
  /// **Note**: the given times must be monotonically increasing. If the
  /// engine detects the clock going backwards (eg a new session with its own
  /// time base) or a jump of more than 2 seconds, it re-anchors to the new
  /// time. A call whose scheduled time is already in the past plays as soon
  /// as possible, so make sure to call slightly ahead of time. When all the
  /// calls are late, as after the physics clock has stood still for a moment,
  /// the engine moves the anchor within a second or two, and the spacing is
  /// exact again.
  ///
  /// **Note**: the output device stops half a second after the last sound (see
  /// [setAudioDeviceIdleTimeout]). Sounds that leave a longer silence between
  /// them start it each time, and cannot be spaced more exactly than it starts.
  /// For a slow metronome, use [repeatEvery], which keeps it running, or a
  /// longer timeout.
  ///
  /// **Pros vs [play]:** sample-accurate spacing between sounds (sub-ms),
  /// independent of the engine buffer size; no clumping of rapidly launched
  /// sounds; no rhythm drift over time.
  ///
  /// **Cons vs [play]:** higher, constant latency (about two output buffers
  /// behind the given times, by design); the caller must provide a
  /// monotonically increasing time and call slightly ahead of the scheduled
  /// time; no `paused` parameter; all clocked calls share a single anchor,
  /// so they must use the same time base.
  ///
  /// Example of use for a metronome:
  /// ```dart
  /// var physicsTime = Duration.zero;
  /// Timer.periodic(const Duration(milliseconds: 100), (_) {
  ///   physicsTime += const Duration(milliseconds: 100);
  ///   SoLoud.instance.playClocked(tickSound, physicsTime);
  /// });
  /// ```
  ///
  /// [busId] if not 0, the sound will be played on the mixing bus with this
  /// ID instead of the main engine. See [Bus.playClocked].
  ///
  /// The rest of the parameters are equivalent to [play].
  ///
  /// The schedule is expressed in samples against the engine clock, which only
  /// advances while the output device is mixing, so a voice scheduled against a
  /// stopped device keeps its exact offset and starts counting down once the
  /// device runs. Device startup is therefore queued rather than performed
  /// inline, and this method does not report output-device failures — listen to
  /// [audioDeviceStartFailures] for those.
  /// [scale] relative playback speed multiplier (1.0 = normal speed). It is
  /// never slower than 0.05, as with [setRelativePlaySpeed], and a negative
  /// one is the same speed with [reverse].
  ///
  /// [reverse] whether the sound plays backwards, from its end or from the
  /// end of its loop region (see [play]).
  ///
  /// [looping] whether the sound should loop when reaching the end.
  ///
  /// [loopingStartAt] time position to restart playback when looping.
  ///
  /// [loopingEndAt] optional exclusive end point for looping.
  ///
  /// [loopingStartOffsetAt] optional exact frame offset to restart
  /// looping from.
  ///
  /// [loopingEndOffsetAt] optional exact frame offset to loop before.
  ///
  /// Note: frame offset looping and Duration-based looping are mutually
  /// exclusive.
  ///
  /// The rest of the parameters are equivalent to [play].
  ///
  /// [preservePitch] if not `null`, the sound keeps its pitch from its first
  /// sample: its speed changes how long it lasts and not its pitch, with
  /// this mode (see [play]).
  ///
  /// [repeatEvery] if given, the sound starts again every that long until
  /// the returned handle is stopped, with [soundTime] as the time of the first
  /// pass: a burst of gunfire, a metronome, footsteps. The engine starts
  /// every pass on its exact sample, so the cadence does not depend on a
  /// timer, on the frame rate or on the size of the audio buffer, and one
  /// call replaces a play per shot.
  ///
  /// A pass does not cut the ones that still sound: a sound longer than
  /// [repeatEvery] overlaps itself, up to 256 passes at once. The whole
  /// repetition is one voice: [setPause], [setVolume], the faders and the
  /// other setters that take the returned handle act on all of it. It does
  /// not end by itself: [stop] cuts every pass at once, and [stopRepeating]
  /// lets the passes that sound play to their end.
  ///
  /// The period is measured at the speed the voice starts with ([scale]).
  /// Changing the speed afterwards, with [setRelativePlaySpeed] or by the
  /// Doppler shift of a 3D voice, changes the cadence together with the
  /// pitch; on a voice that keeps its pitch ([preservePitch]),
  /// [setRelativePlaySpeed] changes the cadence and how long each pass
  /// lasts, but not the pitch.
  ///
  /// Only a sound held decoded in memory can repeat: one loaded with
  /// [LoadMode.memory], or a buffer stream with [BufferingType.preserved]
  /// after [setDataIsEnded]. It cannot be combined with [looping].
  ///
  /// Returns the [SoundHandle] of the new sound instance.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [volume], [pan] or [scale] is NaN or infinite.
  ///
  /// Throws [SoLoudBufferStreamCanBePlayedOnlyOnceCppException] if we try to
  /// play a BufferStream using `release` buffer type more than once.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the given [sound]
  /// is not found.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this sound.
  ///
  /// Throws [SoLoudFileNotFoundException] if [sound] streams from a file
  /// ([LoadMode.disk]) that has been deleted or moved since it was loaded.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers for [preservePitch]
  /// could not be allocated, or the copies of the music mode would not fit
  /// in their room (see [setPreservePitch]): the sound does not play.
  ///
  /// Throws [ArgumentError] if [repeatEvery] is zero or negative, or is given
  /// together with [looping].
  ///
  /// Throws [SoLoudNotImplementedException] if [repeatEvery] is given for a
  /// sound that is not held decoded in memory: a [LoadMode.disk] stream, a
  /// buffer stream that is [BufferingType.released] or still receives data,
  /// a waveform. Also if the sound has to start backwards ([reverse], or a
  /// negative [scale]) and cannot (see [setReverse]), or [repeatEvery] or
  /// [preservePitch] is given too.
  ///
  /// Throws [SoLoudInvalidParameterException] if [repeatEvery] is shorter
  /// than one frame of the sound, or so short that more than 256 passes
  /// would sound at once.
  SoundHandle playClocked(
    AudioSource sound,
    Duration soundTime, {
    int busId = 0,
    double volume = 1,
    double pan = 0,
    double scale = 1,
    bool reverse = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(volume, 'volume');
    checkFinite(pan, 'pan');
    checkFinite(scale, 'scale');
    validateLoopRegion(
      start: loopingStartAt,
      end: loopingEndAt,
      startOffset: loopingStartOffsetAt,
      endOffset: loopingEndOffsetAt,
    );
    checkRepeatEvery(repeatEvery, looping: looping);
    _checkNotFadingToDispose(sound, from: 'playClocked()');
    final ret = _controller.soLoudFFI.playClocked(
      sound.soundHash,
      soundTime,
      busId: busId,
      volume: volume,
      pan: pan,
      scale: _signedScale(scale, reverse: reverse),
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );
    if (!_checkPlaybackResult(
      ret,
      from: 'playClocked()',
      reverse: reverse || scale < 0,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    )) {
      // Non-blocking failure: nothing is playing, so don't register
      // the zeroed handle against the audio source.
      return ret.newHandle;
    }

    _registerHandle(sound, ret.newHandle, from: 'playClocked()');

    return ret.newHandle;
  }

  /// Set the number of samples to delay before starting to play a sound.
  ///
  /// This is used internally by [playClocked]. In the unlikely event that
  /// you may want to use it manually, it's available here:
  /// ```dart
  /// final handle = SoLoud.instance.play(sound, paused: true);
  /// SoLoud.instance.setDelaySamples(handle, 44100); // delay for a second
  /// SoLoud.instance.setPause(handle, false);
  /// ```
  ///
  /// **Note**: calling this on a "live" voice will cause silence to be
  /// inserted at the start of the next audio buffer. Since this is rather
  /// unpredictable (as audio buffer sizes may vary), it's not recommended,
  /// even if it may be a rather funky effect.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setDelaySamples(SoundHandle handle, int samples) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setDelaySamples(handle, samples);
  }

  /// Get the current stream time of a voice identified by its [handle].
  ///
  /// Returns [Duration.zero] if [handle] is invalid.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getStreamTime(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getStreamTime(handle);
  }

  /// Reset the clock used by [playClocked] and [play3dClocked] to the state
  /// as if they were never called.
  ///
  /// The next clocked play will anchor the given "physics time" to the
  /// audio clock again (leading by two output buffers). This is useful when
  /// starting a new scheduling session or when resuming a clock that was
  /// paused for a while: without a reset, the first calls after the pause
  /// would play as soon as possible, for a second or two, until the engine
  /// anchors their clock again by itself (at once after a pause of more than
  /// 2 seconds).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void resetStreamTime() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.resetStreamTime();
  }

  /// Get the engine's global stream time.
  ///
  /// This is the clock the mixer advances at the start of every output
  /// buffer and the time base used by [playScheduled], [stopScheduled] and
  /// [fadeScheduled]. Read it once, then schedule a batch of sounds against
  /// it — everything lands sample-accurately on the engine's own timeline.
  ///
  /// **Note**: the engine time only advances while the audio device is
  /// mixing. A pending [playScheduled] voice keeps the device running, so
  /// the clock keeps advancing while anything is scheduled.
  ///
  /// Not to be confused with [getStreamTime], which returns the stream
  /// time of a single voice.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getEngineTime() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getEngineTime();
  }

  /// Get the engine time of the sample currently reaching the output device:
  /// the mix clock (see [getEngineTime]) minus the render-ahead ring depth.
  ///
  /// This is the "true output" clock — what the listener is hearing right
  /// now. It equals [getEngineTime] when the render-ahead ring is disabled
  /// (the default; see the `renderAheadFrames` parameter of [init]) and on
  /// web.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getPlayheadTime() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getPlayheadTime();
  }

  /// Estimated output latency: render-ahead ring depth plus one device
  /// period. [Duration.zero] when the render-ahead ring is disabled (the
  /// default) and on web.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getOutputLatency() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getOutputLatency();
  }

  /// Estimated hardware output latency: the presentation delay introduced
  /// outside SoLoud by the operating system audio pipeline, audio server/HAL
  /// buffers, DSP, and hardware DAC on the active audio route.
  ///
  /// ### Differences between [getOutputLatency] and [getHardwareOutputLatency]
  /// * **[getOutputLatency]** measures SoLoud's **internal software mix
  ///   cushion** (the render-ahead ring depth plus one device period). When the
  ///   render-ahead ring is disabled (the default) or on web, it returns
  ///   [Duration.zero]. It does not reflect when audio actually reaches the
  ///   speaker.
  /// * **[getHardwareOutputLatency]** measures the **external physical path**
  ///   from the moment audio samples leave SoLoud's device callback to when
  ///   they are converted by the DAC and physically leave the transducer
  ///   (speakers, wired headphones, USB DAC, or Bluetooth).
  ///
  /// On Android (AAudio), this is computed using hardware presentation
  /// timestamps (`AAudioStream_getTimestamp`) against the monotonic clock. Note
  /// that this reflects the presentation point reported by the audio HAL and
  /// AudioFlinger; on some devices, vendor-specific post-HAL speaker DSP (e.g.
  /// speaker limiters or Dolby Atmos) may introduce additional acoustic delay.
  /// On iOS/macOS, this is derived from `AVAudioSession.outputLatency` or
  /// CoreAudio device latency. On Windows and Web, it queries WASAPI or Web
  /// Audio context latencies respectively.
  ///
  /// The total physical delay from an engine mix quantum to the listener's ear
  /// is approximately:
  /// ```dart
  /// final totalDelay = SoLoud.instance.getOutputLatency() +
  ///     SoLoud.instance.getHardwareOutputLatency();
  /// ```
  ///
  /// Returns [Duration.zero] if the active backend does not support
  /// presentation timestamps, during initial stream warm-up before timestamps
  /// become valid, or if the query fails. On Android, when the timestamps
  /// become unavailable after the output device was stopped and started again
  /// (some devices on the legacy AudioTrack path), it returns the last value
  /// measured on the same stream.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getHardwareOutputLatency() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getHardwareOutputLatency();
  }

  /// Whether the render-ahead ring is active. Enabled at init time via the
  /// `renderAheadFrames` parameter of [init]. Always false on web.
  bool get isRenderAheadEnabled =>
      isInitialized && _controller.soLoudFFI.isRenderAheadEnabled();

  /// Start playing [sound] at an absolute engine time (see [getEngineTime]),
  /// with sample accuracy.
  ///
  /// While [play] starts sounds as soon as possible and [playClocked]
  /// schedules sounds relative to your own "physics time" (within a ~2
  /// seconds window), [playScheduled] pins the start to the engine's own
  /// clock with no anchor and no time-window limit, so sounds can be
  /// scheduled arbitrarily far in the future. An [atTime] in the past
  /// plays as soon as possible.
  ///
  /// The typical workflow is to read [getEngineTime] once and schedule a
  /// batch of sounds against it (think score or "playback manifest"
  /// playback):
  /// ```dart
  /// final now = SoLoud.instance.getEngineTime();
  /// for (final note in upcomingNotes) {
  ///   final atTime = now + note.offsetFromNow;
  ///   final handle = SoLoud.instance.playScheduled(
  ///     note.audioSource,
  ///     atTime,
  ///     duration: note.duration,
  ///   );
  /// }
  /// ```
  ///
  /// [atTime] the absolute engine time at which the sound should start.
  ///
  /// [duration] if provided, the sound is automatically stopped at
  /// [atTime] + [duration], scheduled atomically on the native side in the
  /// same call (unlike [scheduleStop], which measures from call time). The
  /// cutoff is sample-accurate, so durations shorter than one output
  /// buffer are honored.
  ///
  /// [fadeOut] if greater than zero, the sound fades to silence over the
  /// last [fadeOut] of its [duration] instead of being cut there, so the
  /// stop does not click: a release of 10 to 30 milliseconds is enough for
  /// a note. The fade ends at [atTime] + [duration], it is never longer
  /// than [duration], and it leaves the volume of the sound alone (see
  /// [stopScheduled]). Without [duration] it does nothing.
  ///
  /// [busId] if not 0, the sound will be played on the mixing bus with this
  /// ID instead of the main engine. See [Bus.playScheduled].
  ///
  /// [scale] relative playback speed multiplier (1.0 = normal speed). Applied
  /// atomically at sound birth so render-ahead and retroactive buffers are
  /// pitched accurately from sample 0 without pitch glitches. It is never
  /// slower than 0.05, as with [setRelativePlaySpeed], and a negative one is
  /// the same speed with [reverse].
  ///
  /// [reverse] whether the sound plays backwards, from its end or from the
  /// end of its loop region (see [play]).
  ///
  /// [looping] whether the voice should loop when reaching the end.
  ///
  /// [loopingStartAt] the time position to restart playback when looping.
  ///
  /// The rest of the parameters are equivalent to [play].
  ///
  /// The schedule is expressed in samples against the engine clock, which only
  /// advances while the output device is mixing, so a voice scheduled against a
  /// stopped device keeps its exact offset and starts counting down once the
  /// device runs. Device startup is therefore queued rather than performed
  /// inline, and this method does not report output-device failures — listen to
  /// [audioDeviceStartFailures] for those.
  ///
  /// [loopingEndAt] optional exclusive end point for looping.
  ///
  /// [loopingStartOffsetAt] optional exact frame offset to restart
  /// looping from.
  ///
  /// [loopingEndOffsetAt] optional exact frame offset to loop before.
  /// Note: frame offset looping and Duration-based looping are mutually
  /// exclusive.
  ///
  /// [preservePitch] if not `null`, the sound keeps its pitch from its first
  /// sample: its speed changes how long it lasts and not its pitch, with
  /// this mode (see [play]).
  ///
  /// [repeatEvery] if given, the sound starts again every that long until
  /// the returned handle is stopped, with [atTime] as the time of the first
  /// pass: a burst of gunfire, a metronome, footsteps. The engine starts
  /// every pass on its exact sample, so the cadence does not depend on a
  /// timer, on the frame rate or on the size of the audio buffer, and one
  /// call replaces a play per shot. [duration], if given, stops the whole
  /// repetition.
  ///
  /// A pass does not cut the ones that still sound: a sound longer than
  /// [repeatEvery] overlaps itself, up to 256 passes at once. The whole
  /// repetition is one voice: [setPause], [setVolume], the faders and the
  /// other setters that take the returned handle act on all of it. It does
  /// not end by itself: [stop] cuts every pass at once, and [stopRepeating]
  /// lets the passes that sound play to their end.
  ///
  /// The period is measured at the speed the voice starts with ([scale]).
  /// Changing the speed afterwards, with [setRelativePlaySpeed] or by the
  /// Doppler shift of a 3D voice, changes the cadence together with the
  /// pitch; on a voice that keeps its pitch ([preservePitch]),
  /// [setRelativePlaySpeed] changes the cadence and how long each pass
  /// lasts, but not the pitch.
  ///
  /// Only a sound held decoded in memory can repeat: one loaded with
  /// [LoadMode.memory], or a buffer stream with [BufferingType.preserved]
  /// after [setDataIsEnded]. It cannot be combined with [looping].
  ///
  /// Returns the [SoundHandle] of the new sound instance. The handle can be
  /// used to cancel a still-pending sound with [stop].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [volume], [pan] or [scale] is NaN or infinite.
  ///
  /// Throws [SoLoudBufferStreamCanBePlayedOnlyOnceCppException] if we try to
  /// play a BufferStream using `release` buffer type more than once.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the given [sound]
  /// is not found.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this sound.
  ///
  /// Throws [SoLoudFileNotFoundException] if [sound] streams from a file
  /// ([LoadMode.disk]) that has been deleted or moved since it was loaded.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers for [preservePitch]
  /// could not be allocated, or the copies of the music mode would not fit
  /// in their room (see [setPreservePitch]): the sound does not play.
  ///
  /// Throws [ArgumentError] if [repeatEvery] is zero or negative, or is given
  /// together with [looping].
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  ///
  /// Throws [SoLoudNotImplementedException] if [repeatEvery] is given for a
  /// sound that is not held decoded in memory: a [LoadMode.disk] stream, a
  /// buffer stream that is [BufferingType.released] or still receives data,
  /// a waveform. Also if the sound has to start backwards ([reverse], or a
  /// negative [scale]) and cannot (see [setReverse]), or [repeatEvery] or
  /// [preservePitch] is given too.
  ///
  /// Throws [SoLoudInvalidParameterException] if [repeatEvery] is shorter
  /// than one frame of the sound, or so short that more than 256 passes
  /// would sound at once.
  SoundHandle playScheduled(
    AudioSource sound,
    Duration atTime, {
    Duration? duration,
    Duration fadeOut = Duration.zero,
    int busId = 0,
    double volume = 1,
    double pan = 0,
    double scale = 1,
    bool reverse = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(volume, 'volume');
    checkFinite(pan, 'pan');
    checkFinite(scale, 'scale');
    validateLoopRegion(
      start: loopingStartAt,
      end: loopingEndAt,
      startOffset: loopingStartOffsetAt,
      endOffset: loopingEndOffsetAt,
    );
    checkRepeatEvery(repeatEvery, looping: looping);
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    _checkNotFadingToDispose(sound, from: 'playScheduled()');
    // The stop of a duration with a fade is scheduled below.
    final fadedStop = _fadedStopOf(duration, fadeOut);
    final ret = _controller.soLoudFFI.playScheduled(
      sound.soundHash,
      atTime,
      duration: fadedStop != null ? Duration.zero : duration ?? Duration.zero,
      busId: busId,
      volume: volume,
      pan: pan,
      scale: _signedScale(scale, reverse: reverse),
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );
    if (!_checkPlaybackResult(
      ret,
      from: 'playScheduled()',
      reverse: reverse || scale < 0,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    )) {
      // Non-blocking failure: nothing is playing, so don't register
      // the zeroed handle against the audio source.
      return ret.newHandle;
    }

    _registerHandle(sound, ret.newHandle, from: 'playScheduled()');
    if (fadedStop != null) {
      _controller.soLoudFFI.stopScheduled(
        ret.newHandle,
        atTime + duration!,
        fadeOut: fadedStop,
      );
    }

    return ret.newHandle;
  }

  /// The fade before the stop that [duration] schedules for a sound played
  /// with [fadeOut], or `null` when that stop has no fade. The fade is not
  /// longer than the sound: it would start before it.
  static Duration? _fadedStopOf(Duration? duration, Duration fadeOut) {
    if (duration == null ||
        duration <= Duration.zero ||
        fadeOut <= Duration.zero) {
      return null;
    }
    return fadeOut < duration ? fadeOut : duration;
  }

  /// Makes a repeating voice, one started with the `repeatEvery` argument of
  /// [playClocked], [playScheduled] or their 3D versions, start no further
  /// pass.
  ///
  /// The passes that sound play to their end, and the voice ends by itself
  /// with the last of them: the last shot of a burst keeps its tail, where
  /// [stop] cuts every pass at once. A pass the engine has already mixed
  /// (one audio buffer ahead, or the render-ahead ring) still plays.
  ///
  /// Calling it again, or on a voice that does not repeat or that has ended,
  /// does nothing.
  ///
  /// ```dart
  /// final burst = SoLoud.instance.playScheduled(
  ///   gunshot,
  ///   SoLoud.instance.getEngineTime(),
  ///   repeatEvery: const Duration(milliseconds: 100),
  /// );
  /// // When the trigger is released:
  /// SoLoud.instance.stopRepeating(burst);
  /// ```
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void stopRepeating(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.stopRepeating(handle);
  }

  /// Stop [handle] at an absolute engine time (see [getEngineTime]).
  ///
  /// Unlike [scheduleStop], which measures from the time of the call, this
  /// is pinned to the engine clock, so it composes with sounds whose start
  /// is itself scheduled in the future (see [playScheduled]). An [atTime]
  /// in the past stops the sound immediately. The stop is sample-accurate:
  /// it is not quantized to output buffer boundaries.
  ///
  /// [fadeOut] if greater than zero, the sound fades to silence before the
  /// stop instead of being cut, so the stop does not click. The fade _ends_
  /// at [atTime]: it starts [fadeOut] earlier and the sound is silent on
  /// time.
  ///
  /// ```dart
  /// // A note off with a release of 20 milliseconds.
  /// SoLoud.instance.stopScheduled(
  ///   handle,
  ///   noteOff,
  ///   fadeOut: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// - When [atTime] is nearer than [fadeOut], the fade starts now and
  ///   takes the time there is. An [atTime] in the past leaves none: the
  ///   sound is cut. To stop a sound now without a click use [stop] with
  ///   its `fadeOut`.
  /// - The fade is not in the volume of the sound: [getVolume] does not
  ///   change, and [setVolume] and the volume faders can still be used.
  /// - Another [stopScheduled], or a [scheduleStop] with a `fadeOut`,
  ///   replaces this stop and its fade. A [scheduleStop] without `fadeOut`
  ///   does not: the earlier of the two stops the sound.
  /// - Like the stop, the fade waits while the sound is paused.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  void stopScheduled(
    SoundHandle handle,
    Duration atTime, {
    Duration fadeOut = Duration.zero,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    _controller.soLoudFFI.stopScheduled(handle, atTime, fadeOut: fadeOut);
  }

  /// Fade the volume of [handle] starting at an absolute engine time
  /// (see [getEngineTime]).
  ///
  /// The fade goes from the volume the sound has at call time to [to] over
  /// [time]. If [thenStop] is true, the sound is stopped when the fade
  /// ends (at [atTime] + [time]). An [atTime] in the past starts the fade
  /// immediately, like [fadeVolume].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  void fadeScheduled(
    SoundHandle handle,
    Duration atTime,
    double to,
    Duration time, {
    bool thenStop = false,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    _controller.soLoudFFI.fadeScheduled(
      handle,
      atTime,
      to,
      time,
      thenStop: thenStop,
    );
  }

  /// A simpler way to process the loading of the sound and then play it.
  ///
  /// Provide either [asset], [file], or [url] (assert only one of these 3).
  /// Depending on the parameter given, the relative `load*` method is called
  /// with their `autoDispose` parameter set to true.
  ///
  /// The difference between this method and calling `load*` and then
  /// `play` is that this method will start playing the sound as soon as it
  /// will take to load it. This means that there will be a lag between
  /// the call to this method and the actual start of the sound.
  ///
  /// By default, the [mode] parameter is set to [LoadMode.disk] to speedup
  /// the loading process and to have web compatibility.
  ///
  /// See [play] for more information about the parameters.
  ///
  /// Returns the [AudioSource] for the playing source.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Future<AudioSource> playSource({
    String? asset,
    String? file,
    String? url,
    LoadMode mode = LoadMode.disk,
    int busId = 0,
    double volume = 1,
    double pan = 0,
    bool paused = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
  }) async {
    final providedCount =
        (asset != null ? 1 : 0) +
        (file != null ? 1 : 0) +
        (url != null ? 1 : 0);
    assert(
      providedCount == 1,
      'Exactly one of asset, file, or url must be provided.',
    );

    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    validateLoopRegion(start: loopingStartAt, end: loopingEndAt);

    late final AudioSource sound;
    if (asset != null) {
      sound = await loadAsset(asset, mode: mode, autoDispose: true);
    } else if (file != null) {
      sound = await loadFile(file, mode: mode, autoDispose: true);
    } else if (url != null) {
      sound = await loadUrl(url, mode: mode, autoDispose: true);
    }

    play(
      sound,
      busId: busId,
      volume: volume,
      pan: pan,
      paused: paused,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
    );

    return sound;
  }

  /// Pause or unpause a currently playing sound identified by [handle].
  ///
  /// When unpausing, the output audio device is (re)started first. If it
  /// cannot be started, the sound is left paused and an exception is thrown.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHandleNotFoundCppException] if [handle] is not a
  /// valid voice handle (for example the sound has already ended).
  ///
  /// Unpausing requests output-device startup off the UI thread, so this does
  /// not report output-device failures. Use [startAudioDevice] when you need to
  /// observe them.
  ///
  /// [fade] fades the sound out before it is paused and in when it resumes,
  /// so that neither is heard as a click: 10 to 20 milliseconds are enough.
  /// See [setPause] for how the fade behaves.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  void pauseSwitch(SoundHandle handle, {Duration fade = Duration.zero}) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fade.isNegative) {
      throw ArgumentError.value(fade, 'fade', 'must not be negative');
    }
    final ffi = _controller.soLoudFFI;
    final error = fade == Duration.zero
        ? ffi.pauseSwitch(handle)
        : ffi.setPause(handle, ffi.getPause(handle) ? 0 : 1, fade: fade);
    if (error != PlayerErrors.noError) {
      _logPlayerError(error, from: 'pauseSwitch()');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Pause or unpause a currently playing sound identified by [handle].
  ///
  /// When unpausing, the output audio device is (re)started first. If it
  /// cannot be started, the sound is left paused and an exception is thrown.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudSoundHandleNotFoundCppException] if [handle] is not a
  /// valid voice handle (for example the sound has already ended).
  ///
  /// Unpausing requests output-device startup off the UI thread, so this does
  /// not report output-device failures. Use [startAudioDevice] when you need to
  /// observe them.
  ///
  /// A sound paused while it is playing is cut where it is, and it starts
  /// again from there at full level: both are often heard as a click. With
  /// [fade] greater than zero the sound fades to silence over that time
  /// before it is paused, and fades in from silence when it is resumed:
  /// 10 to 20 milliseconds are enough to remove the click.
  ///
  /// ```dart
  /// const fade = Duration(milliseconds: 20);
  /// SoLoud.instance.setPause(handle, true, fade: fade);
  /// // ...
  /// SoLoud.instance.setPause(handle, false, fade: fade);
  /// ```
  ///
  /// Removing the click is what [fade] is for, and how long it lasts is up
  /// to the caller (see [stop] for how to choose the time). A longer one is
  /// a fade out to the pause and a fade in from it that are heard.
  ///
  /// With [fade]:
  /// - [getPause] is true as soon as the pause is asked for, while the
  ///   sound is still fading out. [getPosition] moves on until the sound is
  ///   paused, at the end of the fade.
  /// - a sound that is not being heard is paused at once, as without
  ///   [fade]: one that has not started yet (see [playScheduled]), one at
  ///   volume 0, and every sound while the audio device is not running.
  /// - resuming during the fade out turns it back from where it is, and
  ///   pausing during the fade in does the same. Without [fade] the pause or
  ///   the resume is immediate, also during a fade.
  /// - a sound paused without [fade] can be resumed with it, and the other
  ///   way round.
  /// - the fade is not the volume of the sound: [getVolume] and [setVolume]
  ///   are not affected.
  /// - with the render-ahead ring (`renderAheadFrames` of [init]) the fade
  ///   starts after the audio that is already mixed.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  void setPause(
    SoundHandle handle,
    bool pause, {
    Duration fade = Duration.zero,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fade.isNegative) {
      throw ArgumentError.value(fade, 'fade', 'must not be negative');
    }
    final error = _controller.soLoudFFI.setPause(
      handle,
      pause ? 1 : 0,
      fade: fade,
    );
    if (error != PlayerErrors.noError) {
      _logPlayerError(error, from: 'setPause()');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Gets the pause state of a currently playing sound identified by [handle].
  ///
  /// This is the state that was asked for: a sound that is still fading out
  /// to its pause ([setPause] or [pauseSwitch] with a `fade`) is paused
  /// already.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool getPause(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getPause(handle);
  }

  /// Set a sound's relative play speed.
  ///
  /// Provide the currently playing sound instance via its [handle],
  /// and the new [speed].
  ///
  /// A negative [speed] plays the sound backwards from where it is: -1 is the
  /// normal speed, -2 twice as fast. See [setReverse] for the sounds that can
  /// do it, and to turn a sound at the speed it has.
  ///
  /// The slowest speed is 0.05 in both directions: one between -0.05 and 0.05
  /// is raised to it, and 0 is 0.05 in the direction the sound has.
  ///
  /// This changes the effective sample rate
  /// while leaving the base sample rate alone.
  /// Note that playing a sound at a higher sample rate will require SoLoud
  /// to request more samples from the sound source, which will require more
  /// memory and more processing power. Playing at a slower sample
  /// rate is cheaper.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// Throws [ArgumentError] if [speed] is NaN or infinite.
  ///
  /// Throws [SoLoudNotImplementedException] if [speed] is negative and the
  /// sound cannot play backwards. The sound goes on as it was.
  void setRelativePlaySpeed(SoundHandle handle, double speed) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(speed, 'speed');
    final error = _controller.soLoudFFI.setRelativePlaySpeed(handle, speed);
    _checkSpeedCommand('setRelativePlaySpeed', error);
  }

  /// Get a sound's relative play speed. Provide the sound instance via
  /// its [handle].
  ///
  /// It is negative while the sound plays backwards (see [setReverse]).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  double getRelativePlaySpeed(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getRelativePlaySpeed(handle);
  }

  /// Plays the sound with [handle] backwards, or forwards again, from where
  /// it is.
  ///
  /// ```dart
  /// // Back over what has just been heard...
  /// SoLoud.instance.setReverse(handle, true);
  /// // ...and on again.
  /// SoLoud.instance.setReverse(handle, false);
  /// ```
  ///
  /// The sound keeps its speed: this is [setRelativePlaySpeed] with the speed
  /// it has, negative when [reverse] is `true`, and like it this ends a
  /// [fadeRelativePlaySpeed] or an [oscillateRelativePlaySpeed]. To start a
  /// sound backwards from its end, use the `reverse` of [play].
  ///
  /// Backwards, [getPosition] goes down and the sound ends at its beginning.
  /// One that loops goes on from the end of its loop region each time it has
  /// reached the start of it; turned before it has got to the region, it
  /// plays back to its beginning first.
  ///
  /// Only a sound whose audio is held decoded in memory can play backwards:
  /// - one loaded with [LoadMode.memory];
  /// - a buffer stream with [BufferingType.preserved]. While it still
  ///   receives data it goes back over what it has played, and it can start
  ///   backwards (`reverse`) only once it has all its data: after
  ///   [setDataIsEnded], when the last of it has been decoded.
  ///
  /// A sound that repeats (`repeatEvery`) or keeps its pitch
  /// ([setPreservePitch]) cannot either.
  ///
  /// The turn is heard at once. With filters on the sound it comes up to 512
  /// samples of the sound later, 12 ms at 44.1 kHz: the filters have already
  /// been given that audio.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended). With the handle of a voice group, it turns the
  /// sounds of the group that can.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudNotImplementedException] if [reverse] is `true` and the
  /// sound cannot play backwards. The sound goes on as it was.
  void setReverse(SoundHandle handle, bool reverse) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final error = _controller.soLoudFFI.setReverse(handle, reverse);
    _checkSpeedCommand('setReverse', error);
  }

  /// Whether the sound with [handle] plays backwards (see [setReverse]).
  /// `false` for a handle that is not valid.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool getReverse(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getRelativePlaySpeed(handle) < 0;
  }

  /// Puts a finger on the sound with [handle], as a DJ does on a record: the
  /// sound stops there, and then goes where [scratchTo] says, forwards and
  /// backwards, until [scratchEnd].
  ///
  /// Returns the place of the sound that is under the finger: the positions
  /// given to [scratchTo] count from it.
  ///
  /// ```dart
  /// Listener(
  ///   onPointerDown: (event) {
  ///     position = SoLoud.instance.scratchBegin(handle);
  ///   },
  ///   onPointerMove: (event) {
  ///     // 200 pixels are a second of the sound.
  ///     position += const Duration(seconds: 1) * (event.delta.dx / 200);
  ///     SoLoud.instance.scratchTo(
  ///       handle,
  ///       position,
  ///       timeStamp: event.timeStamp,
  ///     );
  ///   },
  ///   onPointerUp: (event) => SoLoud.instance.scratchEnd(handle),
  ///   onPointerCancel: (event) => SoLoud.instance.scratchEnd(handle),
  ///   child: const FlutterLogo(size: 200),
  /// )
  /// ```
  ///
  /// Use a `Listener` and not a `GestureDetector`, which waits for the finger
  /// to move a little before it calls. A record turns 33⅓ times a minute: on
  /// a disc, a whole turn is 1.8 seconds of the sound.
  ///
  /// While the finger is on the sound:
  /// - it is heard at the speed, and so at the pitch, the finger moves it at,
  ///   up to 16 times the normal one. It fades out below 0.05 of the normal
  ///   speed, and a finger that stays where it is makes silence;
  /// - it does not end. Before its start and after its end there is silence,
  ///   and a sound that loops goes round its loop region both ways;
  /// - [getPosition] is where the sound is, and [seek] moves the sound under
  ///   the finger, which goes on counting from the position returned here;
  /// - [setRelativePlaySpeed] and [setReverse] set the speed and the
  ///   direction it will have once it is left;
  /// - a paused sound goes with the finger too, in silence.
  ///
  /// The sound follows the finger a moment later: about 30 ms with a touch
  /// screen that gives 60 points a second and a `bufferSize` of 256 (see
  /// [init]), plus the latency of the audio device. With the default
  /// `bufferSize` it is about 65 ms. With the render-ahead ring
  /// (`renderAheadFrames` of [init]) the finger is heard only after the audio
  /// that is mixed already: leave it off.
  ///
  /// The sounds that can be scratched are the ones that can play backwards
  /// (see [setReverse]). While a sound is scratched [setPreservePitch] has no
  /// effect on it. A sound slowed down lets the artifacts of a compressed file
  /// be heard: WAV, FLAC or a high bit rate sound best.
  ///
  /// With the handle of a voice group all its sounds that can go with the
  /// finger, each from where it is. The place returned is the one of the first
  /// of them.
  ///
  /// Does nothing, and returns [Duration.zero], if [handle] is not a playing
  /// voice (for example a voice that has just ended).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudNotImplementedException] if the sound cannot play
  /// backwards. It goes on as it was.
  Duration scratchBegin(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final result = _controller.soLoudFFI.scratchBegin(handle);
    if (result.error == PlayerErrors.notImplemented) {
      const message =
          'this sound cannot be scratched: its audio must be held decoded in '
          'memory (LoadMode.memory, or a preserved buffer stream), and it must '
          'not repeat (repeatEvery) nor keep its pitch (setPreservePitch).';
      _log.severe(() => 'scratchBegin(): $message');
      throw const SoLoudNotImplementedException(message);
    }
    _checkVoiceCommand('scratchBegin', result.error);
    return result.position.toDuration();
  }

  /// Moves the sound with [handle], which has a finger on it since
  /// [scratchBegin], to [position].
  ///
  /// [position] is what [scratchBegin] returned plus how far the finger has
  /// moved the sound since: it can go below zero, past the end of the sound
  /// and, in a sound that loops, past the ends of its loop region.
  ///
  /// [timeStamp] is when the finger was there: give the `timeStamp` of the
  /// pointer event. The events come in bunches and late by a time that
  /// changes, and without it the pitch wavers. Any clock is good if all the
  /// calls use it; `null` is the time of this call.
  ///
  /// Does nothing if the sound has no finger on it, or if [handle] is not a
  /// playing voice.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void scratchTo(SoundHandle handle, Duration position, {Duration? timeStamp}) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final error = _controller.soLoudFFI.scratchTo(
      handle,
      position.toDouble(),
      (timeStamp ?? _scratchClock.elapsed).toDouble(),
    );
    _checkVoiceCommand('scratchTo', error);
  }

  /// The time of the calls to [scratchTo] without one.
  static final Stopwatch _scratchClock = Stopwatch()..start();

  /// Takes the finger off the sound with [handle] (see [scratchBegin]): the
  /// sound goes from the speed the finger had back to its own, as a record
  /// that is let go.
  ///
  /// [inertia] is the time it takes to change its speed by 1: with the default
  /// of 150 ms, a sound that was held still is at its normal speed after
  /// 150 ms, and one that was thrown back at twice the speed after 450 ms.
  /// 100 to 200 ms are a record on its mat, and 700 ms a heavy turntable that
  /// starts. With [Duration.zero] the sound has its own speed at once.
  ///
  /// A sound that was left after its end stops, and one that was left before
  /// its start plays from there (the other way round for a sound that plays
  /// backwards).
  ///
  /// Does nothing if the sound has no finger on it, or if [handle] is not a
  /// playing voice.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [inertia] is negative.
  void scratchEnd(
    SoundHandle handle, {
    Duration inertia = const Duration(milliseconds: 150),
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (inertia.isNegative) {
      throw ArgumentError.value(inertia, 'inertia', 'must not be negative');
    }
    final error = _controller.soLoudFFI.scratchEnd(handle, inertia.toDouble());
    _checkVoiceCommand('scratchEnd', error);
  }

  /// Makes the speed of the sound with [handle] keep its pitch with [mode],
  /// or, with `null`, change it again as it does by default.
  ///
  /// With a [mode], [setRelativePlaySpeed], [fadeRelativePlaySpeed],
  /// [oscillateRelativePlaySpeed] and the `scale` of [play] change how long
  /// the sound lasts and not its pitch: at 2 it plays twice as fast, at the
  /// same pitch.
  ///
  /// ```dart
  /// SoLoud.instance.setPreservePitch(handle, PreservePitchMode.speech);
  /// SoLoud.instance.setRelativePlaySpeed(handle, 1.5);
  /// // The speed changes the pitch again.
  /// SoLoud.instance.setPreservePitch(handle, null);
  /// ```
  ///
  /// The speed still means seconds of the sound for every second heard, so
  /// [getPosition], scheduled stops and loops work as without it, within the
  /// precision below. The Doppler effect of 3D sounds still changes the
  /// pitch. At speed 1 the sound plays as it is (with the music mode within
  /// rounding, and its end fades out over 5 ms).
  ///
  /// [mode] chooses how:
  /// - [PreservePitchMode.speech] is made for speech:
  ///   podcasts, audiobooks, lessons, voice messages. It costs little CPU.
  ///   With music, above about 2x short sounds such as clicks and drum hits
  ///   can be skipped, and chords are less clean.
  /// - [PreservePitchMode.music] is made for music: chords, instruments and
  ///   high notes stay clean. It costs more CPU and memory (see below).
  ///   Each time it starts (when the sound starts, after a seek, when it is
  ///   turned on or comes from the speech mode, after a stream has run out
  ///   of data) the next 60 ms of the sound play at speed 1, and a change of
  ///   speed is heard 60 to 85 ms later (more below 44.1 kHz): [getPosition]
  ///   follows what is heard. A sound ends 60 ms × (1 − 1 / speed) later
  ///   (30 ms later at 2x, 60 ms earlier at 0.5x), and with `repeatEvery`
  ///   every pass after the first comes as much later, or by less if it
  ///   starts within the first 60 ms of the sound (possible when
  ///   `repeatEvery` × speed is under 60 ms). Below 0.5x tones blur a
  ///   little, as in a chorus, and above 4x short sounds such as drum hits
  ///   can be lost. Above 64x it plays at 64x, while [getPosition] goes on
  ///   at the speed set.
  ///
  /// To have it from the first sample of a sound, give the mode to the play
  /// (`preservePitch` of [play], [playClocked], [playScheduled], their 3D
  /// versions and those of [Bus]):
  ///
  /// ```dart
  /// final handle = SoLoud.instance.play(
  ///   podcast,
  ///   scale: 1.5,
  ///   preservePitch: PreservePitchMode.speech,
  /// );
  /// ```
  ///
  /// For a song, the same with `preservePitch: PreservePitchMode.music`.
  ///
  /// It can also be turned on and off while the sound plays, without a gap,
  /// and [mode] can change: from speech to music without a gap, from music to
  /// speech with a dip of about 10 ms, once what the music mode holds has
  /// been heard.
  ///
  /// Limits:
  /// - **No effect** on the handle of a [Bus], on the sources that write to
  ///   the mix directly ([setRealtimeStream], [createCustomAudioSource]), and
  ///   on a sound below 8 kHz or above 192 kHz: there the speed changes the
  ///   pitch as before, a warning goes to the log and [getPreservePitch]
  ///   returns false. A stream with `BufferType.auto` that has no audio data
  ///   yet finds out when its data comes, without a warning (see below).
  /// - **Streams** need about 31 ms more data ahead; with the music mode
  ///   about 140 ms, 170 ms at 4x and above (at 44.1 or 48 kHz; more at
  ///   lower rates, up to 380 ms at 8 kHz). With `BufferType.auto` the rate
  ///   that counts is the one of the data. A stream that has no audio data
  ///   yet, also after [resetBufferStream] or [resetPullBufferStream], takes
  ///   the switch, which takes effect once its data comes: while its data is
  ///   below 8 kHz or above 192 kHz, the speed changes the pitch, without a
  ///   warning, and [getPreservePitch] returns false. The
  ///   music mode needs that format when it is turned on: turned on before
  ///   the stream has decoded its first data, it stretches with the speech
  ///   mode until it is turned on again.
  /// - **Precision**: with the speech mode the end of the sound can come up
  ///   to 15 ms early or late, and the passes of a sound played with
  ///   `repeatEvery` can start up to 15 ms off, without adding up; with the
  ///   music mode they come later by the amount above: leave it off for a
  ///   metronome. In a buffer stream that keeps its data
  ///   (`BufferingType.preserved`) or repeats, [getPosition] can be up to
  ///   about 31 ms of the sound further ahead of what is heard than without
  ///   it; with the music mode up to about 160 ms at 1x, 240 ms at 2x, 0.4 s
  ///   at 4x and 0.75 s at 8x (at 44.1 or 48 kHz).
  /// - **Backwards**: a sound that keeps its pitch cannot play backwards, and
  ///   one that plays backwards cannot keep its pitch (see [setReverse]).
  /// - **Pitch shift filter**: do not use its `timeStretch` on a sound that
  ///   keeps its pitch
  ///   (`sound.filters.pitchShiftFilter.timeStretch(handle, speed)`): it
  ///   moves the pitch, an octave down at 2x.
  /// - **Render-ahead ring** (`renderAheadFrames` of [init]): the switch and
  ///   a change of [mode] take effect after the audio that is already mixed.
  ///   The `preservePitch` of a play takes effect from the first sample.
  ///
  /// The sound gets its own buffers: about 60 KB for a stereo sound at
  /// 48 kHz, 450 KB for a stream with `BufferType.auto` (on the web also a
  /// sound loaded with [LoadMode.memory], except M4A, MP4 and AAC), and
  /// 1.2 MB more with the music mode (1.5 MB with the render-ahead ring).
  /// They are freed when the sound ends. With the render-ahead ring the
  /// music mode also needs copies of its state for the points the ring can
  /// go back to:
  /// `renderAheadFrames / bufferSize` (rounded up) + 6 of them for each sound
  /// that has it, at least 10, of about 520 KB each for a stereo sound at
  /// 48 kHz. They are made when it is turned on, and kept after the sound
  /// ends for the next sounds of the same format. A later call with a [mode]
  /// frees those no sound needs any more, and [deinit] frees them all. There
  /// is room for 1024 of them, all sounds together.
  /// Does nothing if [handle] is not valid, as [setRelativePlaySpeed].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers could not be
  /// allocated, or the copies of the music mode would not fit in their room.
  ///
  /// Throws [SoLoudNotImplementedException] if a [mode] is given for a sound
  /// that plays backwards.
  void setPreservePitch(SoundHandle handle, PreservePitchMode? mode) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final error = _controller.soLoudFFI.setPreservePitch(
      handle,
      mode != null,
      mode ?? PreservePitchMode.speech,
    );
    switch (error) {
      case PlayerErrors.noError:
      case PlayerErrors.soundHandleNotFound:
        return;
      case PlayerErrors.notImplemented:
        if (getReverse(handle)) {
          const message = 'a sound that plays backwards cannot keep its pitch.';
          _log.severe('setPreservePitch(): $message');
          throw const SoLoudNotImplementedException(message);
        }
        _log.warning(
          'setPreservePitch(): no effect on this sound (a bus, a realtime '
          'stream, a custom audio source, a sample rate below 8 kHz or '
          'above 192 kHz, a speed that is fading to a negative one, or a '
          'finger on it): its speed changes its pitch',
        );
        return;
      // ignore: no_default_cases
      default:
        _logPlayerError(error, from: 'setPreservePitch()');
        throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Whether the speed of the sound with [handle] keeps its pitch (see
  /// [setPreservePitch]).
  ///
  /// False where [setPreservePitch] has no effect, and for a handle that is
  /// not valid. A stream with `BufferType.auto` that has no audio data yet,
  /// also after [resetBufferStream] or [resetPullBufferStream], returns true,
  /// and false while its data is below 8 kHz or above 192 kHz (see
  /// [setPreservePitch]).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool getPreservePitch(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getPreservePitch(handle);
  }

  /// Gets the approximate volume for output per output
  /// channel (i.e, per speaker).
  ///
  /// This is the peak (largest absolute sample) of [channel] over the latest
  /// window analyzed by the visualization, so it needs
  /// [setVisualizationEnabled] first and reads 0 while that is disabled. It
  /// holds its last value while the output device is stopped.
  ///
  /// [channel] the channel.
  /// Return zero for invalid parameters.
  double getApproximateVolume(int channel) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getApproximateVolume(channel);
  }

  /// Stop a currently playing sound identified by [handle]
  /// and clear it from the sound handle list.
  ///
  /// This does _not_ dispose the audio source. Use [disposeSource] for that.
  ///
  /// Stopping a sound that has already ended is not an error: this method
  /// completes normally in that case.
  ///
  /// [handle] can also be a voice group (see [createVoiceGroup]): every
  /// voice of the group is stopped, and the returned future completes when
  /// they have all been cleared from their sounds.
  ///
  /// A sound stopped while it is playing is cut where it is, and that cut is
  /// often heard as a click. With [fadeOut] greater than zero the sound
  /// fades to silence over that time and stops at the end of the fade:
  /// 10 to 20 milliseconds are enough to remove the click.
  ///
  /// ```dart
  /// await SoLoud.instance.stop(
  ///   handle,
  ///   fadeOut: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// Removing the click is what [fadeOut] is for, and how long it lasts is
  /// up to the caller:
  /// - 10 to 20 milliseconds remove the click and are too short to be heard
  ///   as a fade. 20 is a safe value for any sound.
  /// - less is often enough, about 5 for a sound without much bass: the
  ///   lower the sound, the longer the fade it needs. Use the shortest that
  ///   does not click when the sound must end at once, as in a game.
  /// - a longer time is a fade out that is heard, as at the end of a piece
  ///   of music.
  ///
  /// With [fadeOut]:
  /// - the returned future completes when the sound has ended, after the
  ///   fade. Until then [getIsValidVoiceHandle] is true and the sound is
  ///   still counted by [getActiveVoiceCount].
  /// - a voice that is not being heard is stopped at once, as without
  ///   [fadeOut]: a paused one (also one waiting for the data of its
  ///   stream), one under a paused bus, one that has not started yet (see
  ///   [playScheduled]) and one at volume 0. So is every voice while the
  ///   audio device is not running.
  /// - the fade is not the volume of the voice: [getVolume] still returns
  ///   the volume that was set, and a [setVolume] or a [fadeVolume] during
  ///   the fade changes the level of the sound, not the fade.
  /// - calling [stop] again during the fade never makes the sound last
  ///   longer: without [fadeOut] it stops at once, with a shorter one it
  ///   ends sooner. The same holds for a stop already scheduled with
  ///   [scheduleStop], [stopScheduled] or [fadeScheduled].
  /// - with the render-ahead ring (`renderAheadFrames` of [init]) the fade
  ///   starts after the audio that is already mixed, so the sound is heard
  ///   to end later than [fadeOut] by the depth of the ring.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  ///
  /// Throws a [SoLoudCppException] if the C++ side could not stop the sound.
  Future<void> stop(
    SoundHandle handle, {
    Duration fadeOut = Duration.zero,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    if (_controller.soLoudFFI.isVoiceGroup(handle)) {
      return _stopVoiceGroup(handle, fadeOut);
    }

    // A stop of this handle that still waits for its voice to end: wait with
    // it. A new completer in its place would leave that call without the
    // voice-ended event, to complete only by its timeout.
    final pending = voiceEndedCompleters[handle];
    final Completer<void> completer;
    if (pending != null && !pending.isCompleted) {
      completer = pending;
    } else {
      completer = voiceEndedCompleters[handle] = Completer<void>();
    }

    // In the case this handle has been ended or stopped by [scheduleStop],
    // we should check if it is still valid.
    if (!getIsValidVoiceHandle(handle)) {
      // With a stop already waiting, its voice-ended event is on its way.
      if (!identical(completer, pending)) {
        _log.finest(
          () =>
              'The handle $handle has already been removed by another '
              'event like scheduleStop or ended sound.',
        );
        completer.complete();
      }
    } else {
      // Also when a stop is already waiting: its voice may be fading out,
      // and this call may ask for a nearer end.
      final error = _controller.soLoudFFI.stop(handle, fadeOut: fadeOut);
      if (error == PlayerErrors.soundHandleNotFound) {
        // The voice ended by itself between the validity check above and the
        // native call. Stopping an already ended voice is a no-op, not a
        // failure.
        _log.finest(
          () => 'The handle $handle ended while it was being stopped.',
        );
        if (!identical(completer, pending) && !completer.isCompleted) {
          completer.complete();
        }
      } else if (error != PlayerErrors.noError) {
        // Don't leak the completer: nothing will ever complete it.
        if (!identical(completer, pending)) {
          voiceEndedCompleters.remove(handle);
        }
        _logPlayerError(error, from: 'stop()');
        throw SoLoudCppException.fromPlayerError(error);
      }
    }

    return _waitForVoiceEnded(handle, completer, fadeOut: fadeOut);
  }

  /// Stops every voice of the voice group [group], for [stop].
  ///
  /// A group has no voice-ended event of its own: this waits for the event
  /// of each voice the stop ended. Those are, of the voices that play before
  /// the stop, the ones the engine no longer knows after it.
  ///
  /// With [fadeOut] the voices that are heard end later, and the engine does
  /// not tell which voices a group holds: the group is checked again at
  /// every voice-ended event until it is empty.
  Future<void> _stopVoiceGroup(SoundHandle group, Duration fadeOut) async {
    final playing = [
      for (final sound in _activeSounds.values)
        for (final voice in sound.handlesInternal)
          if (_controller.soLoudFFI.getIsValidVoiceHandle(voice)) voice,
    ];
    final error = _controller.soLoudFFI.stop(group, fadeOut: fadeOut);
    if (error != PlayerErrors.noError &&
        error != PlayerErrors.soundHandleNotFound) {
      _logPlayerError(error, from: 'stop()');
      throw SoLoudCppException.fromPlayerError(error);
    }
    if (fadeOut > Duration.zero) {
      final limit = fadeOut + _voiceEndedTimeout;
      final elapsed = Stopwatch()..start();
      while (isInitialized && !_controller.soLoudFFI.isVoiceGroupEmpty(group)) {
        final left = limit - elapsed.elapsed;
        if (left <= Duration.zero) {
          // See _waitForVoiceEnded.
          _log.fine(
            () =>
                'stop(): the fade out of the voice group $group did not '
                'end in time, stopping it now.',
          );
          _controller.soLoudFFI.stop(group);
          break;
        }
        // An engine that is deinitialized sends no event.
        await _controller.soLoudFFI.voiceEndedEvents.first.timeout(
          left < _fadeOutPoll ? left : _fadeOutPoll,
          onTimeout: () => _noVoiceEnded,
        );
      }
      if (!isInitialized) return;
    }
    await Future.wait([
      for (final voice in playing)
        // A voice whose event already came is no longer in its sound.
        if (!_controller.soLoudFFI.getIsValidVoiceHandle(voice) &&
            findAudioSourceByHandle(voice) != null)
          _waitForVoiceEnded(
            voice,
            voiceEndedCompleters.putIfAbsent(voice, Completer<void>.new),
          ),
    ]);
  }

  /// How long [stop] waits for the voice-ended event of a voice the engine
  /// has stopped. The event should come at once.
  static const _voiceEndedTimeout = Duration(milliseconds: 300);

  /// Waits for [completer], the entry of [handle] in [voiceEndedCompleters],
  /// which the voice-ended event of [handle] completes.
  ///
  /// Gives up [_voiceEndedTimeout] after the voice should have ended, with a
  /// severe log.
  ///
  /// With [fadeOut] the voice ends at the end of its fade, and the fade is
  /// the work of the mixer: it does not advance while the audio device is
  /// interrupted or, on the web, while the `AudioContext` is suspended. A
  /// voice still alive when its fade should be over is stopped at once, so
  /// that the future of [stop] completes and the voice does not start
  /// fading when the device comes back.
  Future<void> _waitForVoiceEnded(
    SoundHandle handle,
    Completer<void> completer, {
    Duration fadeOut = Duration.zero,
  }) async {
    try {
      if (fadeOut > Duration.zero) {
        var ended = true;
        await completer.future.timeout(
          fadeOut + _voiceEndedTimeout,
          onTimeout: () => ended = false,
        );
        if (ended || completer.isCompleted || !isInitialized) return;
        if (_controller.soLoudFFI.getIsValidVoiceHandle(handle)) {
          _log.fine(
            () =>
                'stop(): the fade out of $handle did not end in time, '
                'stopping it now.',
          );
          _controller.soLoudFFI.stop(handle);
        }
      }
      await completer.future.timeout(_voiceEndedTimeout);
    } on TimeoutException {
      _log.severe(
        'stop() takes too much time for handle $handle. '
        'This is not expected but not blocking. Worth to file a bug with '
        'a simple reproducible code.',
      );
    } finally {
      if (!completer.isCompleted) completer.complete();
      // Several calls can wait for the same completer, and a later stop
      // of the handle may have put its own in the map meanwhile.
      if (identical(voiceEndedCompleters[handle], completer)) {
        voiceEndedCompleters.remove(handle);
      }
    }
  }

  /// Stops all currently playing voices.
  ///
  /// This does _not_ dispose the audio sources: they stay loaded and can be
  /// played again afterwards. Use [disposeSource] or [disposeAllSources]
  /// for that.
  ///
  /// Every stopped voice emits a [SoundEventType.handleIsNoMoreValid] event
  /// on its source, like calling [stop] on each playing handle.
  ///
  /// With [fadeOut] greater than zero the voices fade to silence over that
  /// time and stop at the end of the fade, so that they do not click (see
  /// [stop], whose notes about the fade hold here too). This method does
  /// not wait for them: it returns at once, and each voice emits its event
  /// when it ends. A sound played during the fade is not stopped.
  ///
  /// ```dart
  /// SoLoud.instance.stopAll(fadeOut: const Duration(milliseconds: 20));
  /// ```
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  void stopAll({Duration fadeOut = Duration.zero}) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    if (fadeOut > Duration.zero) {
      _cutAfterFadeOut([
        for (final sound in _activeSounds.values) ...sound.handlesInternal,
        for (final bus in Buses().buses)
          if (bus.isActive) bus.soundHandle!,
      ], fadeOut);
    }
    _controller.soLoudFFI.stopAll(fadeOut: fadeOut);
  }

  /// Stops all currently playing voices of [source].
  ///
  /// This does _not_ dispose [source]: it stays loaded and can be played
  /// again afterwards. Use [disposeSource] for that.
  ///
  /// Every stopped voice emits a [SoundEventType.handleIsNoMoreValid] event
  /// on [source], like calling [stop] on each of its playing handles.
  ///
  /// With [fadeOut] greater than zero the voices fade to silence over that
  /// time and stop at the end of the fade, so that they do not click: 10 to
  /// 20 milliseconds are enough (see [stop], whose notes about the fade
  /// hold here too). This method does not wait for them: it returns at
  /// once, and each voice emits its event when it ends. A voice of [source]
  /// played during the fade is not stopped.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  void stopAudioSource(AudioSource source, {Duration fadeOut = Duration.zero}) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    if (fadeOut > Duration.zero) {
      _cutAfterFadeOut(source.handlesInternal.toList(), fadeOut);
    }
    _controller.soLoudFFI.stopAudioSource(source.soundHash, fadeOut: fadeOut);
  }

  /// Stops at once the voices of [handles] that are still alive when their
  /// fade out of [fadeOut] should be over, as [_waitForVoiceEnded] does for
  /// [stop]: a fade does not advance while the audio device is interrupted
  /// or, on the web, while the `AudioContext` is suspended, and these voices
  /// must not go on fading when the device comes back.
  void _cutAfterFadeOut(List<SoundHandle> handles, Duration fadeOut) {
    if (handles.isEmpty) return;
    final epoch = _soundsEpoch;
    Timer(fadeOut + _voiceEndedTimeout, () {
      if (!isInitialized || epoch != _soundsEpoch) return;
      for (final handle in handles) {
        if (_controller.soLoudFFI.getIsValidVoiceHandle(handle)) {
          _log.fine(
            () =>
                'the fade out of $handle did not end in time, stopping it '
                'now.',
          );
          _controller.soLoudFFI.stop(handle);
        }
      }
    });
  }

  /// Waits until [ended] is true: the voices that fade out before a dispose
  /// make it true when they end.
  ///
  /// Gives up [_voiceEndedTimeout] after [fadeOut] (see [_waitForVoiceEnded]
  /// for why a fade may not end): the dispose that follows cuts what is
  /// left. Returns also when all the sounds are disposed meanwhile, which
  /// no voice-ended event tells: [ended] is checked again every 20 ms.
  Future<void> _waitForFadeOut(
    bool Function() ended,
    Duration fadeOut, {
    required String from,
  }) async {
    final limit = fadeOut + _voiceEndedTimeout;
    final elapsed = Stopwatch()..start();
    final epoch = _soundsEpoch;
    while (isInitialized && epoch == _soundsEpoch && !ended()) {
      final left = limit - elapsed.elapsed;
      if (left <= Duration.zero) {
        _log.fine(() => '$from: the fade out did not end in time.');
        return;
      }
      await _controller.soLoudFFI.voiceEndedEvents.first.timeout(
        left < _fadeOutPoll ? left : _fadeOutPoll,
        onTimeout: () => _noVoiceEnded,
      );
    }
  }

  static const _fadeOutPoll = Duration(milliseconds: 20);

  /// What a wait for a voice-ended event gives when none came in time.
  static const VoiceEndedEvent _noVoiceEnded = (
    handle: 0,
    position: Duration.zero,
  );

  /// Throws, as for a sound that is no longer loaded, when [sound] is fading
  /// out to be disposed (see [disposeSource] and [disposeAllSources]).
  void _checkNotFadingToDispose(AudioSource sound, {required String from}) {
    if (_fadingToDisposeAll == 0 &&
        !_fadingToDispose.contains(sound.soundHash)) {
      return;
    }
    _log.severe(() => '$from: the sound is being disposed');
    throw SoLoudCppException.fromPlayerError(PlayerErrors.soundHashNotFound);
  }

  /// Stops all handles of the already loaded [source], and reclaims memory.
  ///
  /// After an audio source has been disposed in this way,
  /// do not attempt to play it.
  ///
  /// The voices of [source] that are playing are cut where they are, which
  /// is often heard as a click. With [fadeOut] greater than zero they fade
  /// to silence over that time first (see [stop], whose notes about the
  /// fade hold here too), and [source] is disposed when they have ended:
  /// the returned future completes after that.
  ///
  /// ```dart
  /// await SoLoud.instance.disposeSource(
  ///   sound,
  ///   fadeOut: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// During the fade [source] is still loaded but it can no longer be
  /// played: `play()` and the other play methods throw as they do for a
  /// disposed sound.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  Future<void> disposeSource(
    AudioSource source, {
    Duration fadeOut = Duration.zero,
  }) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    // Only a sound that is loaded has voices to fade out.
    if (fadeOut > Duration.zero && isValidAudioSource(source)) {
      final hash = source.soundHash;
      _fadingToDispose.add(hash);
      try {
        _controller.soLoudFFI.stopAudioSource(hash, fadeOut: fadeOut);
        // Its voices have ended, and their events have been sent: the
        // dispose closes the events of the sound. Or another call has
        // disposed it meanwhile.
        await _waitForFadeOut(
          () =>
              !isValidAudioSource(source) ||
              (_controller.soLoudFFI.countAudioSource(hash) == 0 &&
                  source.handlesInternal.isEmpty),
          fadeOut,
          from: 'disposeSource()',
        );
      } finally {
        _fadingToDispose.remove(hash);
      }
      // Disposed meanwhile, by another call or with the engine: its hash
      // may already be the one of a sound loaded after it.
      if (!isInitialized || !isValidAudioSource(source)) return;
    }
    _controller.soLoudFFI.disposeSound(source.soundHash);

    if (!source.soundEventsController.isClosed) {
      source.soundEventsController.add((
        event: SoundEventType.soundDisposed,
        sound: source,
        handle: const SoundHandle.error(),
        position: Duration.zero,
      ));
    }
    await source.soundEventsController.close();

    /// remove the sound with [soundHash]
    _activeSounds.remove(source.soundHash);
  }

  /// Disposes all audio sources that are currently loaded.
  /// Also stops all sound instances if anything is playing.
  ///
  /// Every global filter (see [filters]) is deactivated as well: activate
  /// again the ones that should keep running. A global custom filter keeps
  /// its parameter definitions but loses its callback, as after
  /// `deactivate()`, so call `setNativeCallback()` again once it is active.
  ///
  /// The voices that are playing are cut where they are, which is often
  /// heard as a click. With [fadeOut] greater than zero they fade to
  /// silence over that time first (10 to 20 milliseconds are enough: see
  /// [stop], whose notes about the fade hold here too), and the sources
  /// are disposed when the voices have ended: the returned future completes
  /// after that. During the fade no sound can be played: `play()` and the
  /// other play methods throw as they do for a disposed sound. A sound
  /// loaded during the fade is disposed with the others.
  ///
  /// No need to call this method when shutting down the engine.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  Future<void> disposeAllSources({Duration fadeOut = Duration.zero}) async {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    if (fadeOut > Duration.zero) {
      final epoch = _soundsEpoch;
      _fadingToDisposeAll++;
      try {
        _controller.soLoudFFI.stopAll(fadeOut: fadeOut);
        // As in disposeSource().
        await _waitForFadeOut(
          () =>
              _controller.soLoudFFI.getVoiceCount() == 0 &&
              _activeSounds.values.every((s) => s.handlesInternal.isEmpty),
          fadeOut,
          from: 'disposeAllSources()',
        );
      } finally {
        _fadingToDisposeAll--;
      }
      // Everything was disposed meanwhile, by another call or with the
      // engine: the sounds loaded since then are not the ones of this call.
      if (!isInitialized || epoch != _soundsEpoch) return;
    }
    _soundsEpoch++;
    _controller.soLoudFFI.disposeAllSound();

    for (final sound in _activeSounds.values) {
      sound.soundEventsController.add((
        event: SoundEventType.soundDisposed,
        sound: sound,
        handle: const SoundHandle.error(),
        position: Duration.zero,
      ));
      await sound.soundEventsController.close();
    }

    /// remove all sounds
    _activeSounds.clear();
  }

  /// Query whether [source] is a valid audio source.
  ///
  bool isValidAudioSource(AudioSource source) {
    return identical(_activeSounds[source.soundHash], source);
  }

  /// Query whether a sound (supplied via [handle]) is set to loop.
  ///
  /// Returns `true` if the sound is flagged for looping.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool getLooping(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getLooping(handle);
  }

  /// Set the looping flag of a currently playing sound, provided via
  /// its [handle].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setLooping(SoundHandle handle, bool enable) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setLooping(handle, enable);
  }

  /// Get the loop point value of a currently playing sound, provided via
  /// its [handle].
  ///
  /// Returns the timestamp of the loop point as a [Duration].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getLoopPoint(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getLoopPoint(handle);
  }

  /// Set the loop point of a currently playing sound, provided via
  /// its [handle].
  ///
  /// Specify the loop point with [time] (a [Duration]).
  /// Getters reflect the requested region immediately. Playback applies a
  /// live change at the next source refill, so up to 512 already-decoded
  /// source frames, plus backend latency, can still use the previous region.
  /// Pass loop bounds to [play] or [play3d] when they must apply before the
  /// first decoded sample.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setLoopPoint(SoundHandle handle, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    validateLoopRegion(
      start: time,
      end: _controller.soLoudFFI.getLoopEndPoint(handle),
    );
    _controller.soLoudFFI.setLoopPoint(handle, time);
  }

  /// Get the exclusive loop end point of a currently playing sound.
  ///
  /// Returns `null` when the sound loops at its natural end.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration? getLoopEndPoint(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getLoopEndPoint(handle);
  }

  /// Set the exclusive loop end point of a currently playing sound.
  ///
  /// Set [time] to `null` to loop at the sound's natural end.
  /// Getters reflect the requested region immediately. Playback applies a
  /// live change at the next source refill, so up to 512 already-decoded
  /// source frames, plus backend latency, can still use the previous region.
  /// Pass loop bounds to [play] or [play3d] when they must apply before the
  /// first decoded sample.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setLoopEndPoint(SoundHandle handle, Duration? time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (time != null) {
      validateLoopRegion(
        start: _controller.soLoudFFI.getLoopPoint(handle),
        end: time,
      );
    }
    _controller.soLoudFFI.setLoopEndPoint(handle, time);
  }

  /// Get how long the voice of [handle] fades at the wrap of its loop region,
  /// see [setLoopFadeTime].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getLoopFadeTime(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getLoopFadeTime(handle);
  }

  /// Fade the voice of [handle] out for [time] before the end of its loop
  /// region and in for as long after it wraps to the loop point.
  ///
  /// A region cut at any point, such as a passage of a song that the user
  /// marks to practise, wraps between two unrelated samples, which clicks.
  /// A few milliseconds of fade join two quiet points instead. Each fade
  /// takes at most a quarter of the region.
  ///
  /// It applies only with a loop end point ([setLoopEndPoint], or
  /// `loopingEndAt` of [play]), not to a sound that loops at its end, and
  /// not when playback reaches the region from before its start. The
  /// default, [Duration.zero], keeps the wrap sample-exact, as sample
  /// instruments and music with prepared loop points need.
  ///
  /// A fade out that began runs to its end, also when looping is turned
  /// off or the region or [time] change meanwhile. If the voice then plays
  /// on past the loop end instead of wrapping, it fades back in from there.
  /// [time] is measured on the sound: at a relative play speed of `2` the
  /// fades last half as long.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  /// Throws [ArgumentError] if [time] is negative.
  void setLoopFadeTime(SoundHandle handle, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (time.isNegative) {
      throw ArgumentError.value(time, 'time', 'must not be negative');
    }
    _controller.soLoudFFI.setLoopFadeTime(handle, time);
  }

  /// Enable or disable audio visualization of the engine output.
  ///
  /// When enabled, audio data packets (wave and/or FFT) will be emitted on the
  /// [audioVisualizationEvents] stream.
  ///
  /// To visualize what plays through a mixing bus instead, see
  /// [Bus.setVisualizationEnabled].
  ///
  /// [enabled] whether to enable or disable audio visualization.
  ///
  /// [windowSize] power of two window size from 128 to 8192 (default 256).
  ///
  /// [kind] whether to compute wave, FFT, or both (default
  /// [VisualizationKind.waveAndFft]).
  ///
  /// [channel] channel selection: [VisualizationChannel.merged] (-1, default),
  /// [VisualizationChannel.all] (-2), or a specific 0-based channel index,
  /// below the `channels` the engine was initialized with.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [SoLoudCppException] if the parameters are invalid or native
  /// setup fails.
  void setVisualizationEnabled(
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final error = _controller.soLoudFFI.setVisualizationEnabled(
      enabled,
      windowSize: windowSize,
      kind: kind,
      channel: channel,
    );
    if (error != PlayerErrors.noError) {
      _logPlayerError(error, from: 'setVisualizationEnabled');
      throw SoLoudCppException.fromPlayerError(error);
    }
    _isVisualizationEnabled = enabled;
  }

  /// Get visualization state.
  ///
  /// Return true if enabled.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool getVisualizationEnabled() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    // ignore: join_return_with_assignment
    _isVisualizationEnabled = _controller.soLoudFFI.getVisualizationEnabled();
    return _isVisualizationEnabled;
  }

  /// Get the length of a loaded audio [source].
  ///
  /// Returns the length as a [Duration].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getLength(AudioSource source) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getLength(source.soundHash);
  }

  /// Seek a currently playing sound instance, provided via its [handle].
  /// Specify the [time] (as a [Duration]) to which you want to
  /// move the play head.
  ///
  /// For example, seeking to `Duration(milliseconds: 200)` means that
  /// you want to move the play head to a point 200 milliseconds into
  /// the audio source. Seeking to [Duration.zero] means "go to the beginning
  /// of the sound".
  ///
  /// If [time] is negative, it will be set to [Duration.zero].
  ///
  /// A seek moves the sound at once, cutting what is playing, and that cut
  /// is often heard as a click. With [fade] greater than zero the sound
  /// fades to silence over that time, is moved, and fades back in over the
  /// same time: 10 to 20 milliseconds are enough to remove the click.
  ///
  /// ```dart
  /// await SoLoud.instance.seek(
  ///   handle,
  ///   const Duration(seconds: 30),
  ///   fade: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// Removing the click is what [fade] is for, and how long it lasts is up
  /// to the caller (see [stop] for how to choose the time). A longer one is
  /// heard: the sound sinks to silence before the seek and rises again
  /// after it.
  ///
  /// The returned future completes when the sound has been moved. Without
  /// [fade] that is before this method returns, as it was when it returned
  /// nothing: there is no need to await it. A sound that is fading out
  /// to a pause is moved when it has been paused (see below).
  ///
  /// A pull stream ([setPullBufferStream]) can be moved to a part it has no
  /// data for yet, also right after [play]. [getPosition] returns the new
  /// position all the same, and the sound waits there, silent, until its data
  /// arrives; `onBuffering` reports the wait.
  ///
  /// The filters of the sound drop the audio from before the seek they still
  /// hold: a pitch shift plays it about 120 ms late, for example. The tail of
  /// an echo or a reverb goes on. A custom filter is not told of the seek, and
  /// the filters of a bus and the global ones are not touched.
  ///
  /// With [fade]:
  /// - the sound is moved after its fade out: until the future completes,
  ///   [getPosition] returns the position before the seek, still moving on.
  /// - seeking again before the sound has been moved, as a slider does while
  ///   it is dragged, only replaces the position: the sound is moved once,
  ///   to the last one, and every future returned meanwhile completes then.
  /// - a sound that is not being heard has nothing to fade out and is moved
  ///   at once: a paused one (it fades in when it is resumed), one that has
  ///   not started yet (see [playScheduled]), one at volume 0, and every
  ///   sound while the audio device is not running.
  /// - if the sound ends or is stopped during the fade out it is not moved,
  ///   and the future completes with a [SoLoudInvalidParameterException], as
  ///   a seek of a sound that has ended throws one.
  /// - the fade is not the volume of the sound: [getVolume] and [setVolume]
  ///   are not affected.
  /// - with the render-ahead ring (`renderAheadFrames` of [init]) the fades
  ///   start after the audio that is already mixed.
  ///
  /// A sound that is fading out to a pause ([setPause] with a `fade`) is
  /// moved when it has been paused, with or without [fade] here, so the end
  /// of its fade is not played from the new position.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  ///
  /// Throws [SoLoudNotImplementedException] when the audio source cannot seek
  /// backwards because it cannot rewind. No built-in source does this, but
  /// before v4.1.4 such a source would have reported
  /// [SoLoudOutOfMemoryException] instead.
  ///
  /// Throws [SoLoudInvalidParameterException] if [handle] does not belong to
  /// a seekable sound, or if the sound has ended. One with filters has ended
  /// when they have given what they hold and its last fade, of 5 ms at most,
  /// has begun: its handle is still valid then.
  ///
  /// Throws
  /// [SoLoudBufferStreamWithReleasedBufferTypeCannotBeSeekedCppException]
  /// when the sound is a buffer stream using [BufferingType.released].
  ///
  /// When the sound is moved after a fade out, an error of the seek itself
  /// (a source that cannot rewind, or a sound that has ended meanwhile)
  /// completes the returned future instead of being thrown here, and a sound
  /// that still plays fades back in where it is. A future that nobody awaits
  /// reports no error.
  ///
  /// An MP3 file loaded with [LoadMode.disk] gets a seek table, built from
  /// its frame headers when it is loaded, so that a seek does not decode the
  /// file from its start.
  Future<void> seek(
    SoundHandle handle,
    Duration time, {
    Duration fade = Duration.zero,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fade.isNegative) {
      throw ArgumentError.value(fade, 'fade', 'must not be negative');
    }
    final newTime = time.isNegative ? Duration.zero : time;
    final ffi = _controller.soLoudFFI;

    // The sound is still fading out for an earlier seek: it goes to this
    // position instead.
    final pending = _pendingSeeks[handle];
    if (pending != null) {
      pending.time = newTime;
      if (fade > Duration.zero) pending.fade = fade;
      return pending.completer.future;
    }

    // Nothing fades, now or because of a pause: the sound is moved here.
    if (fade == Duration.zero &&
        ffi.getFadeOutTimeLeft(handle) == Duration.zero) {
      final error = PlayerErrors.values[ffi.seek(handle, newTime)];
      if (error != PlayerErrors.noError) {
        _log.severe(() => 'seek(): $error');
        throw SoLoudCppException.fromPlayerError(error);
      }
      return Future<void>.value();
    }

    final error = ffi.seekFadeOut(handle, fade);
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'seek(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
    final seek = _PendingSeek(newTime, fade);
    _pendingSeeks[handle] = seek;
    // A caller that does not wait for the seek must not get an unhandled
    // error from it: one that awaits the future still receives it.
    seek.completer.future.ignore();
    unawaited(_seekAfterFadeOut(handle, seek));
    return seek.completer.future;
  }

  /// The seeks with a fade whose sound has not been moved yet, by handle.
  final Map<SoundHandle, _PendingSeek> _pendingSeeks = {};

  /// How often a fade that should be over is asked for again.
  static const _fadePoll = Duration(milliseconds: 2);

  /// The second part of a [seek] with a fade: waits for the fade out of
  /// [handle], moves it to the position [seek] holds by then and fades it
  /// back in.
  Future<void> _seekAfterFadeOut(SoundHandle handle, _PendingSeek seek) async {
    final ffi = _controller.soLoudFFI;
    final generation = _lifecycleGeneration;
    // False once the engine has been deinitialized: the handle may then be
    // the one of another sound.
    bool current() =>
        isInitialized &&
        generation == _lifecycleGeneration &&
        identical(_pendingSeeks[handle], seek);

    Object? failure;
    try {
      // The fade advances with the mixer, so the time it reports is of
      // audio still to be mixed: wait for it and ask again. A mixer that
      // has stopped (the audio device was stopped or interrupted) must not
      // keep the seek waiting: past the limit the sound is moved anyway.
      final watch = Stopwatch()..start();
      Duration? limit;
      while (current()) {
        final left = ffi.getFadeOutTimeLeft(handle);
        if (left == Duration.zero) break;
        limit ??= left + _voiceEndedTimeout;
        final remaining = limit - watch.elapsed;
        if (remaining <= Duration.zero) break;
        var wait = left < _fadePoll ? _fadePoll : left;
        if (wait > remaining) wait = remaining;
        await Future<void>.delayed(wait);
      }
      // A sound that ended or was stopped meanwhile is not moved: this is
      // then the error of a seek of a sound that has ended.
      if (current()) {
        final error = PlayerErrors.values[ffi.seek(handle, seek.time)];
        if (error != PlayerErrors.noError) {
          // The end of a sound is no fault: only the future tells of it.
          final ended = !ffi.getIsValidVoiceHandle(handle);
          _log.log(ended ? Level.FINE : Level.SEVERE, () => 'seek(): $error');
          failure = SoLoudCppException.fromPlayerError(error);
        }
      }
    } finally {
      if (current()) {
        _pendingSeeks.remove(handle);
        // Also when the seek failed: the sound must not stay silent.
        ffi.seekFadeIn(handle, seek.fade);
      }
      if (failure == null) {
        seek.completer.complete();
      } else {
        seek.completer.completeError(failure);
      }
    }
  }

  /// Get the current sound position of a sound instance (provided via its
  /// [handle]).
  /// *NOTE*: if this handle belongs to a buffer stream of
  /// [BufferingType.released] type, please use [getStreamTimeConsumed] instead.
  ///
  /// Returns the position as a [Duration]. For example,
  /// `Duration(milliseconds: 200)` means that the play head is currently
  /// 200 milliseconds into the audio source. It goes down while the sound
  /// plays backwards (see [setReverse]).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Duration getPosition(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getPosition(handle);
  }

  /// Gets the current global volume.
  ///
  /// Return the volume as a [double], with `0.0` meaning silence
  /// and `1.0` meaning full volume.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Note that if you `setGlobalVolume()` to `0.8` and then
  /// `getGlobalVolume()`, you might get a slightly different number,
  /// such as `0.800000042353`.
  /// This is expected since the internal audio engine uses float
  /// instead of double, and so there are rounding errors.
  double getGlobalVolume() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getGlobalVolume();
  }

  /// Sets the global volume which affects all sounds.
  ///
  /// The value of [volume] can range from `0.0` (meaning everything is muted)
  /// to `1.0` (meaning full volume).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [volume] is NaN or infinite.
  ///
  /// Note that if you `setGlobalVolume()` to `0.8` and then
  /// `getGlobalVolume()`, you might get a slightly different number,
  /// such as `0.800000042353`.
  /// This is expected since the internal audio engine uses float
  /// instead of double, and so there are rounding errors.
  void setGlobalVolume(double volume) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(volume, 'volume');
    final ret = _controller.soLoudFFI.setGlobalVolume(volume);
    final error = PlayerErrors.values[ret];
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'setGlobalVolume(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Get the volume of the currently playing sound instance, provided
  /// via its [handle].
  ///
  /// Returns the volume as a [double], where `0.0` means the sound is muted,
  /// and `1.0` means its playing at full volume.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Note that if you `setVolume()` to `0.8` and then `getVolume()`, you might
  /// get a slightly different number, such as `0.800000042353`.
  /// This is expected since the internal audio engine uses float
  /// instead of double, and so there are rounding errors.
  double getVolume(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getVolume(handle);
  }

  /// Set the volume for a currently playing sound instance, provided
  /// via its [handle].
  ///
  /// The value of [volume] can range from `0.0` (meaning the sound is muted)
  /// to `1.0` (meaning it should play at full volume).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [volume] is NaN or infinite.
  ///
  /// Note that if you `setVolume()` to `0.8` and then `getVolume()`, you might
  /// get a slightly different number, such as `0.800000042353`.
  /// This is expected since the internal audio engine uses float
  /// instead of double, and so there are rounding errors.
  void setVolume(SoundHandle handle, double volume) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(volume, 'volume');
    _controller.soLoudFFI.setVolume(handle, volume);
  }

  /// Get a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// Returns the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Note that if you `setPan()` to `0.8` and then `getPan()`, you might
  /// get a slightly different number, such as `0.800000042353`.
  /// This is expected since the internal audio engine uses float
  /// instead of double, and so there are rounding errors.
  double getPan(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return SoLoudController().soLoudFFI.getPan(handle);
  }

  /// Set a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// [pan] the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [pan] is NaN or infinite.
  ///
  /// Note that if you `setPan()` to `0.8` and then `getPan()`, you might
  /// get a slightly different number, such as `0.800000042353`.
  /// This is expected since the internal audio engine uses float
  /// instead of double, and so there are rounding errors.
  void setPan(SoundHandle handle, double pan) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(pan, 'pan');
    assert(
      pan >= -1 && pan <= 1,
      'The pan argument must be in range -1 to 1 inclusive!',
    );
    return SoLoudController().soLoudFFI.setPan(handle, pan.clamp(-1, 1));
  }

  /// Set the left/right volumes directly.
  /// Note that this does not affect the value returned by getPan.
  ///
  /// [handle] the sound handle.
  ///
  /// [panLeft] value for the left pan. Must be >= -1 and <= 1.
  ///
  /// [panRight] value for the right pan. Must be >= -1 and <= 1.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [panLeft] or [panRight] is NaN or infinite.
  void setPanAbsolute(SoundHandle handle, double panLeft, double panRight) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(panLeft, 'panLeft');
    checkFinite(panRight, 'panRight');
    assert(
      panLeft >= -1 && panLeft <= 1,
      'The panLeft argument must be in range -1 to 1 inclusive!',
    );
    assert(
      panRight >= -1 && panRight <= 1,
      'The panRight argument must be in range -1 to 1 inclusive!',
    );
    return SoLoudController().soLoudFFI.setPanAbsolute(
      handle,
      panLeft.clamp(-1, 1),
      panRight.clamp(-1, 1),
    );
  }

  /// Check if the [handle] is still valid.
  ///
  /// Returns `true` if the sound instance identified by its [handle] is
  /// currently playing or paused. Returns `false` if it's been stopped
  /// or if it finished playing.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool getIsValidVoiceHandle(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getIsValidVoiceHandle(handle);
  }

  /// Returns the number of concurrent sounds that are playing at the moment.
  ///
  /// See also:
  ///
  ///  *  [getMaxActiveVoiceCount] gets the current maximum active voice count.
  ///  *  [setMaxActiveVoiceCount] sets the current maximum active voice count.
  ///  *  [getVoiceCount] the number of voices currently playing.
  ///  *  [countAudioSource] number of concurrent sounds that are playing a
  /// specific audio source.
  int getActiveVoiceCount() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getActiveVoiceCount();
  }

  /// Returns the number of concurrent sounds that are playing a
  /// specific audio source.
  ///
  /// See also:
  ///
  ///  *  [getMaxActiveVoiceCount] gets the current maximum active voice count.
  ///  *  [setMaxActiveVoiceCount] sets the current maximum active voice count.
  ///  *  [getActiveVoiceCount] concurrent sounds that are playing.
  ///  *  [getVoiceCount] the number of voices currently playing.
  /// specific audio source.
  int countAudioSource(AudioSource audioSource) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.countAudioSource(audioSource.soundHash);
  }

  /// Returns the number of voices the application has told SoLoud to play.
  ///
  /// See also:
  ///
  ///  *  [getMaxActiveVoiceCount] gets the current maximum active voice count.
  ///  *  [setMaxActiveVoiceCount] sets the current maximum active voice count.
  ///  *  [getActiveVoiceCount] concurrent sounds that are playing.
  ///  *  [countAudioSource] number of concurrent sounds that are playing a
  /// specific audio source.
  int getVoiceCount() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getVoiceCount();
  }

  /// Get a sound's protection state.
  ///
  /// See [setProtectVoice] for details]
  bool getProtectVoice(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getProtectVoice(handle);
  }

  /// Sets a sound instance's protection state.
  ///
  /// The sound is specified via its [handle].
  ///
  /// Normally, if you try to play more sounds than there are voices
  /// (a.k.a. "channels"),
  /// SoLoud will kill off the oldest playing sound to make room.
  /// This is normally okay _except_ when you have background music
  /// or ambience playing.
  /// These sounds will likely be the oldest playing sounds, and you don't
  /// want them to be stopped just because there's a lot of sound effects
  /// playing at the same time.
  ///
  /// You can solve this by protecting the sound instance.
  /// Normally, you'd want to call [setProtectVoice] on all long-running,
  /// looping or somehow especially important audio.
  ///
  /// A protected voice is never stopped to make room: if every voice that
  /// could be stopped is protected, the new sound does not play.
  /// The number of protected entries is inclusive in the
  /// maximum number of active voices [getMaxActiveVoiceCount].
  /// For example, when having max active voice count set to 16, and
  /// you want to play 20 other sounds, the protected voice will still play
  /// but you will hear only 15 of the other 20.
  void setProtectVoice(SoundHandle handle, bool protect) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setProtectVoice(handle, protect);
  }

  /// Set the inaudible behavior of a live 3D sound. By default,
  /// if a sound is inaudible, it's paused, and will resume when it
  /// becomes audible again. With this function you can tell SoLoud
  /// to either kill the sound if it becomes inaudible, or to keep
  /// ticking the sound even if it's inaudible.
  ///
  /// [handle] handle to check.
  /// [mustTick] whether to keep ticking or not when the sound becomes
  /// inaudible.
  /// [kill] whether to kill the sound or not when the sound becomes inaudible.
  ///
  /// **Example**:
  /// ```dart
  /// final sound = await SoLoud.instance.loadFile('path/to/sound.mp3');
  /// final handle = SoLoud.instance.play3d(sound, 0, 0, 0);
  /// double xPos = 0;
  ///
  /// // set the sound to be inaudible if it's more than 10 units away
  /// SoLoud.instance.set3dSourceMinMaxDistance(handle, 0, 10);
  /// // set the attenuation to `LINEAR_DISTANCE` and when its position
  /// // is 10 units away, the volume will be 0 (inaudible).
  /// SoLoud.instance.set3dSourceAttenuation(handle, 2, 1);
  ///
  /// // if the sound is inaudible, it will be killed and the [handle]
  /// // becomes invalid.
  /// SoLoud.instance.setInaudibleBehavior(handle, false, true);
  ///
  /// // here we shift the sound position away (up to you to cancel the Timer!)
  /// // When [xPos] reaches 10 units, the handle will stop.
  /// Timer.periodic(
  ///   const Duration(milliseconds: 100),
  ///   (timer) {
  ///       SoLoud.instance
  ///           .set3dSourcePosition(handle, xPos += 0.1, 0, 0);
  ///   },
  /// );
  /// ```
  @mustBeOverridden
  void setInaudibleBehavior(SoundHandle handle, bool mustTick, bool kill) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setInaudibleBehavior(handle, mustTick, kill);
  }

  /// Gets the current maximum active voice count.
  ///
  /// See also:
  ///
  ///  *  [setMaxActiveVoiceCount] sets the current maximum active voice count.
  ///  *  [getActiveVoiceCount] concurrent sounds that are playing.
  ///  *  [getVoiceCount] the number of voices currently playing.
  ///  *  [countAudioSource] number of concurrent sounds that are playing a
  /// specific audio source.
  int getMaxActiveVoiceCount() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.getMaxActiveVoiceCount();
  }

  /// Sets the current maximum active voice count.
  ///
  /// If voice count is higher than the maximum active voice count,
  /// SoLoud will pick the ones with the highest volume to actually play.
  ///
  /// NOTE: The number of concurrent voices is limited, as having unlimited
  /// voices would cause performance issues, and could lead unnecessary
  /// clipping. The default number of maximum concurrent voices is 16,
  /// but this can be adjusted at runtime using [setMaxActiveVoiceCount].
  ///
  /// The hard maximum count is 1023 (the engine's internal voice pool,
  /// `VOICE_COUNT`, holds 1024 voices). Passing a value of 0 or greater than
  /// 1023 is rejected by the native engine and silently ignored, leaving the
  /// previous count unchanged. But seriously, if you need more than 1023
  /// sounds playing _at once_, you're probably going to need some serious
  /// changes anyway.
  ///
  /// See also:
  ///
  ///  *  [getMaxActiveVoiceCount] gets the current maximum active voice count.
  ///  *  [getActiveVoiceCount] concurrent sounds that are playing.
  ///  *  [getVoiceCount] the number of voices currently playing.
  ///  *  [countAudioSource] number of concurrent sounds that are playing a
  /// specific audio source.
  void setMaxActiveVoiceCount(int maxVoiceCount) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setMaxActiveVoiceCount(maxVoiceCount);
  }

  /// Sets how long the audio output device keeps running while the engine is
  /// idle (no active voices) before it is automatically stopped, on every
  /// platform.
  ///
  /// Normally SoLoud stops the device shortly (~500 ms) after the last voice
  /// stops or pauses (on iOS/macOS/desktop/Android). This method makes that
  /// idle grace period configurable:
  ///
  ///  * A `null` [timeout] keeps the device running indefinitely while idle:
  ///    the idle-stop is suppressed and the device keeps rendering — silence
  ///    when nothing plays — so the OS keeps the app's audio session alive.
  ///    This is a device-level replacement for playing a silent looping sound
  ///    to keep an audio app running in the background (e.g. across gaps
  ///    between periodically scheduled sounds, or while a delayed-start timer
  ///    is pending). It also starts the device immediately (off the UI thread)
  ///    if it was stopped.
  ///  * [Duration.zero] stops the device as soon as possible once idle (still
  ///    asynchronously, off the UI thread).
  ///  * A positive [timeout] keeps the device running for that long after the
  ///    engine goes idle, then stops it.
  ///
  /// Any play/unpause before the deadline cancels the pending stop. If voices
  /// are still playing when this is called, the new timeout simply applies the
  /// next time the engine goes idle.
  ///
  /// This also applies right after [init]: the freshly initialized engine is
  /// treated as having just entered the idle state, so the device stops after
  /// [timeout] unless something starts playing first (or stays running with a
  /// `null` timeout).
  ///
  /// Note that while the device runs it holds the OS resources of an active
  /// audio output (on Android the audioserver `AudioMix` partial wakelock, on
  /// iOS an active audio session), so only keep it running while the user is
  /// actually playing something or expects playback to start. OS-initiated
  /// interruptions (e.g. a phone call) still stop the device regardless. When
  /// the interruption ends, it restarts only if active playback requires it or
  /// this timeout is `null`; otherwise it remains stopped until later playback
  /// or an explicit [startAudioDevice].
  ///
  /// Defaults to 500 ms. Can be called any time, before or after [init] (the
  /// setting persists across [deinit]/[init] cycles). A negative [timeout] is
  /// treated the same as [Duration.zero]. No effect on Web, where the device
  /// is always kept running.
  void setAudioDeviceIdleTimeout(Duration? timeout) {
    _controller.soLoudFFI.setAudioDeviceIdleTimeout(timeout);
  }

  /// Smooths the FFT data over time, for a less shaky visualization.
  ///
  /// With each analyzed window, the magnitude of a bin becomes
  /// `factor * old + (1 - factor) * new`. The factor is [smooth] for a bin
  /// that falls (the decay) and [attack] for a bin that rises. Both are in
  /// the 0.0 ~ 1.0 range, and a value outside it is clamped:
  /// - 0 = no smoothing: the bin follows the new magnitude at once
  /// - 1 = full smoothing: the bin does not move
  ///
  /// Before any call the bins fall with a factor of 0.8 and rise at once,
  /// so a beat shows as soon as it sounds and sinks back. Every call sets
  /// both factors: leaving [attack] out sets it to 0.
  ///
  /// ```dart
  /// SoLoud.instance.setFftSmoothing(0.9);              // slower fall
  /// SoLoud.instance.setFftSmoothing(0.8, attack: 0.5); // softer rise too
  /// SoLoud.instance.setFftSmoothing(0);                // raw data
  /// ```
  ///
  /// With [attack] equal to [smooth] this is the smoothing of the Web Audio
  /// API `AnalyserNode` (`smoothingTimeConstant`). The magnitudes are
  /// smoothed before they are converted to decibels.
  ///
  /// Applies to the engine output's visualization and to every bus's,
  /// except a bus that has a smoothing of its own ([Bus.setFftSmoothing]).
  /// [fftSmoothing] and [fftAttack] read the factors back.
  ///
  /// A call with a NaN or infinite value changes nothing.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void setFftSmoothing(double smooth, {double attack = 0.0}) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.setFftSmoothing(smooth, attack);
    // What the engine does with them: it ignores the call if either is not
    // finite, and clamps both.
    if (smooth.isFinite && attack.isFinite) {
      _fftSmoothing = smooth.clamp(0.0, 1.0);
      _fftAttack = attack.clamp(0.0, 1.0);
    }
  }

  double _fftSmoothing = 0.8;
  double _fftAttack = 0;

  /// The FFT smoothing factor for a bin that falls (the decay), from 0.0 to
  /// 1.0: the `smooth` last given to [setFftSmoothing], clamped, or 0.8
  /// before any call.
  ///
  /// With [fftAttack] it lets code that changes the smoothing for a while
  /// put it back as it was:
  ///
  /// ```dart
  /// final smooth = SoLoud.instance.fftSmoothing;
  /// final attack = SoLoud.instance.fftAttack;
  /// SoLoud.instance.setFftSmoothing(0);
  /// // ...
  /// SoLoud.instance.setFftSmoothing(smooth, attack: attack);
  /// ```
  double get fftSmoothing => _fftSmoothing;

  /// The FFT smoothing factor for a bin that rises, from 0.0 to 1.0: the
  /// `attack` of the last call to [setFftSmoothing], clamped, or 0.0 before
  /// any call.
  double get fftAttack => _fftAttack;

  double _minDecibels = -100;
  double _maxDecibels = -30;

  /// Minimum power value in decibels for FFT analysis data.
  /// Conforms to W3C Web Audio API (default is -100.0 dB).
  double get minDecibels => _minDecibels;

  /// Maximum power value in decibels for FFT analysis data.
  /// Conforms to W3C Web Audio API (default is -30.0 dB).
  double get maxDecibels => _maxDecibels;

  /// Sets the decibel range for FFT magnitude normalization.
  ///
  /// Conforms to the W3C Web Audio API AnalyserNode specification:
  /// - https://www.w3.org/TR/webaudio/#dom-analysernode-mindecibels
  /// - https://www.w3.org/TR/webaudio/#dom-analysernode-maxdecibels
  ///
  /// [minDecibels] default is -100.0 dB.
  /// [maxDecibels] default is -30.0 dB.
  ///
  /// Applies to the engine output's visualization and to every bus's.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [minDecibels] or [maxDecibels] is NaN or
  /// infinite.
  /// Throws [ArgumentError] if [minDecibels] >= [maxDecibels].
  void setFftDecibelRange(double minDecibels, double maxDecibels) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(minDecibels, 'minDecibels');
    checkFinite(maxDecibels, 'maxDecibels');
    if (minDecibels >= maxDecibels) {
      throw ArgumentError(
        'minDecibels ($minDecibels) must be less than '
        'maxDecibels ($maxDecibels)',
      );
    }
    _minDecibels = minDecibels;
    _maxDecibels = maxDecibels;
    _controller.soLoudFFI.setFftDecibelRange(minDecibels, maxDecibels);
  }

  // ///////////////////////////////////////
  //  voice groups
  // ///////////////////////////////////////

  /// Creates a new voice group and returns its handle.
  ///
  /// Throws [SoLoudCreateVoiceGroupDartException] if the group cannot be
  /// created, which includes calling this before the engine is initialized.
  SoundHandle createVoiceGroup() {
    final ret = _controller.soLoudFFI.createVoiceGroup();
    if (ret.isError) throw const SoLoudCreateVoiceGroupDartException();
    return ret;
  }

  /// Deallocates the voice group. Does not stop the voices attached to the
  /// voice group.
  ///
  /// [handle] the group handle to destroy.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void destroyVoiceGroup(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.destroyVoiceGroup(handle);
  }

  /// Adds voice handle to the voice group. The voice handles can still be
  /// used separate from the group.
  ///
  /// [voiceGroupHandle] the group handle to add the new [voiceHandles].
  ///
  /// [voiceHandles] voice handle to add to the [voiceGroupHandle].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void addVoicesToGroup(
    SoundHandle voiceGroupHandle,
    List<SoundHandle> voiceHandles,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.addVoicesToGroup(
      voiceGroupHandle,
      voiceHandles,
    );
  }

  /// Checks if the handle is a valid voice group. Does not care if the
  /// voice group is empty.
  ///
  /// [handle] the group handle to check.
  ///
  /// Return true if [handle] is a group handle.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool isVoiceGroup(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.isVoiceGroup(handle);
  }

  /// Checks whether a voice group is empty. SoLoud automatically trims
  /// the voice groups of voices that have ended, so the group may be
  /// empty even though you've added valid voice handles to it.
  ///
  /// [handle] group handle to check.
  ///
  /// Return true if the group handle doesn't have any voices.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool isVoiceGroupEmpty(SoundHandle handle) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.isVoiceGroupEmpty(handle);
  }

  // ///////////////////////////////////////
  // faders
  // //////////////////////////////////////

  /// Smoothly changes the global volume to the value of [to]
  /// over specified [time].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  void fadeGlobalVolume(double to, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.fadeGlobalVolume(to, time);
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'fadeGlobalVolume(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Throws for [error] from a per-voice fade, oscillation or schedule,
  /// except [PlayerErrors.soundHandleNotFound]: the voice may end at any
  /// moment, so these calls ignore a handle that is no longer playing, like
  /// [setVolume] does.
  void _checkVoiceCommand(String name, PlayerErrors error) {
    if (error == PlayerErrors.noError) return;
    if (error == PlayerErrors.soundHandleNotFound) {
      _log.fine(() => '$name(): the voice is no longer playing');
      return;
    }
    _log.severe(() => '$name(): $error');
    throw SoLoudCppException.fromPlayerError(error);
  }

  /// Smoothly changes a single sound instance's volume
  /// to the value of [to] over the specified [time].
  ///
  /// The sound instance is provided via its [handle].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// If [thenStop] is true the sound is stopped when the fade ends,
  /// whatever [to] is, as with [fadeScheduled]: a fade to 0 that also ends
  /// the sound, without a second call to [scheduleStop]. With a [time] of
  /// zero the sound is stopped at once. On a paused sound the fade and its
  /// stop wait until the sound is resumed. To stop a sound without a click,
  /// [stop] with its `fadeOut` is simpler, and it returns a future.
  ///
  /// ```dart
  /// SoLoud.instance.fadeVolume(
  ///   handle,
  ///   0,
  ///   const Duration(seconds: 2),
  ///   thenStop: true,
  /// );
  /// ```
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  void fadeVolume(
    SoundHandle handle,
    double to,
    Duration time, {
    bool thenStop = false,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    if (thenStop) {
      // A fade scheduled in the past starts now, and one call sets the fade
      // and its stop on the same clock.
      _controller.soLoudFFI.fadeScheduled(
        handle,
        Duration.zero,
        to,
        time,
        thenStop: true,
      );
      return;
    }
    final error = _controller.soLoudFFI.fadeVolume(handle, to, time);
    _checkVoiceCommand('fadeVolume', error);
  }

  /// Smoothly changes a currently playing sound's pan setting
  /// to the value of [to] over specified [time].
  ///
  /// The sound instance is provided via its [handle].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  void fadePan(SoundHandle handle, double to, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.fadePan(handle, to, time);
    _checkVoiceCommand('fadePan', error);
  }

  /// Smoothly changes a currently playing sound's relative play speed
  /// to the value of [to] over specified [time].
  ///
  /// The sound instance is provided via its [handle].
  ///
  /// The speeds are those of [setRelativePlaySpeed]: never slower than 0.05,
  /// so a fade to 0 slows the sound down to 0.05 and leaves it playing, and
  /// negative for a sound that plays backwards. A fade between the two
  /// directions slows the sound down to 0.05, turns it and speeds it up
  /// again, as a hand on a record does:
  ///
  /// ```dart
  /// SoLoud.instance.fadeRelativePlaySpeed(
  ///   handle,
  ///   -1,
  ///   const Duration(milliseconds: 800),
  /// );
  /// ```
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  ///
  /// Throws [SoLoudNotImplementedException] if [to] is negative and the sound
  /// cannot play backwards (see [setReverse]).
  void fadeRelativePlaySpeed(SoundHandle handle, double to, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.fadeRelativePlaySpeed(handle, to, time);
    _checkSpeedCommand('fadeRelativePlaySpeed', error);
  }

  /// Waits the specified [time], then pauses the currently playing sound.
  ///
  /// The sound instance is provided via its [handle].
  ///
  /// [time] counts while the sound plays: not while it is paused, nor while a
  /// stream waits for data. Pausing or resuming the sound with [setPause] or
  /// [pauseSwitch] before then cancels the scheduled pause.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  void schedulePause(SoundHandle handle, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final error = _controller.soLoudFFI.schedulePause(handle, time);
    _checkVoiceCommand('schedulePause', error);
  }

  /// Waits the specified [time], then stops the currently playing sound.
  ///
  /// The sound instance is provided via its [handle].
  ///
  /// [fadeOut] if greater than zero, the sound fades to silence before the
  /// stop instead of being cut, so the stop does not click. The fade _ends_
  /// when [time] has passed: it starts [fadeOut] earlier, or now when
  /// [time] is shorter than that, and then it takes the time there is. See
  /// [stopScheduled], whose notes about the fade hold here too.
  ///
  /// ```dart
  /// // Stop in two seconds, fading out over the last half second.
  /// SoLoud.instance.scheduleStop(
  ///   handle,
  ///   const Duration(seconds: 2),
  ///   fadeOut: const Duration(milliseconds: 500),
  /// );
  /// ```
  ///
  /// With a [fadeOut] the stop is on its exact sample, as with
  /// [stopScheduled]. Without one it is as precise as the audio buffer: the
  /// sound ends in the buffer after the one in which [time] falls.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  void scheduleStop(
    SoundHandle handle,
    Duration time, {
    Duration fadeOut = Duration.zero,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    final error = _controller.soLoudFFI.scheduleStop(
      handle,
      time,
      fadeOut: fadeOut,
    );
    _checkVoiceCommand('scheduleStop', error);
  }

  /// Sets fader to oscillate the volume at specified frequency.
  ///
  /// The sound instance is specified via its [handle].
  ///
  /// The value of [from] is the lowest value for the oscillation.
  ///
  /// The value of [to] is the highest value for the oscillation.
  ///
  /// The specified [time] is the period of oscillation.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  void oscillateVolume(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(from, 'from');
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.oscillateVolume(handle, from, to, time);
    _checkVoiceCommand('oscillateVolume', error);
  }

  /// Sets oscillation of the pan at specified frequency.
  ///
  /// The sound instance is specified via its [handle].
  ///
  /// The value of [from] is the leftmost value for the oscillation.
  ///
  /// The value of [to] is the rightmost value for the oscillation.
  ///
  /// The specified [time] is the period of oscillation.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  void oscillatePan(SoundHandle handle, double from, double to, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(from, 'from');
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.oscillatePan(handle, from, to, time);
    _checkVoiceCommand('oscillatePan', error);
  }

  /// Sets oscillation of the play speed at specified frequency.
  ///
  /// The sound instance is specified via its [handle].
  ///
  /// The value of [from] is the lowest value for the oscillation.
  ///
  /// The value of [to] is the highest value for the oscillation.
  ///
  /// The speeds are those of [setRelativePlaySpeed]: never slower than 0.05,
  /// and negative for a sound that plays backwards. Between two directions
  /// the sound goes back and forth, and turns at 0.05. A [from] or [to] of 0
  /// is 0.05 in the direction of the other one.
  ///
  /// The specified [time] is the period of oscillation.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Does nothing if [handle] is not a playing voice (for example a voice
  /// that has just ended).
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  ///
  /// Throws [SoLoudNotImplementedException] if [from] or [to] is negative and
  /// the sound cannot play backwards (see [setReverse]).
  void oscillateRelativePlaySpeed(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(from, 'from');
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.oscillateRelativePlaySpeed(
      handle,
      from,
      to,
      time,
    );
    _checkSpeedCommand('oscillateRelativePlaySpeed', error);
  }

  /// Set fader to oscillate the global volume at specified frequency.
  ///
  /// The value of [from] is the lowest value for the oscillation.
  ///
  /// The value of [to] is the highest value for the oscillation.
  ///
  /// The specified [time] is the period of oscillation.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  void oscillateGlobalVolume(double from, double to, Duration time) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(from, 'from');
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.oscillateGlobalVolume(from, to, time);
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'oscillateGlobalVolume(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Fade a parameter of a filter.
  ///
  /// It fades the global filter.
  ///
  /// [filterType] filter to modify a param.
  ///
  /// [attributeId] the attribute index to fade.
  ///
  /// [to] value the attribute should go in [time] duration. Outside
  /// the range of the parameter it is brought to its nearest limit.
  ///
  /// [time] the fade slope duration.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  void fadeGlobalFilterParameter(
    FilterType filterType,
    int attributeId,
    double to,
    Duration time,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.fadeFilterParameter(
      filterType,
      attributeId,
      to,
      time.toDouble(),
    );
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'fadeFilterParameter(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Oscillate a parameter of a filter.
  ///
  /// It fades the global filter.
  ///
  /// [filterType] filter to modify a param.
  ///
  /// [attributeId] the attribute index to fade.
  ///
  /// [from] the starting value the attribute sould start to oscillate.
  ///
  /// [to] the ending value the attribute sould end to oscillate.
  ///
  /// [from] and [to] outside the range of the parameter are brought to its
  /// nearest limit.
  ///
  /// [time] the fade slope duration.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  void oscillateGlobalFilterParameter(
    FilterType filterType,
    int attributeId,
    double from,
    double to,
    Duration time,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(from, 'from');
    checkFinite(to, 'to');
    final error = _controller.soLoudFFI.oscillateFilterParameter(
      filterType,
      attributeId,
      from,
      to,
      time.toDouble(),
    );
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'oscillateFilterParameter(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  // ////////////////////////////////////////////////
  // Below all the methods implemented with FFI for the 3D audio
  // more info: https://solhsa.com/soloud/core3d.html
  // ////////////////////////////////////////////////

  /// This function is the 3D version of the [play] call.
  ///
  /// The coordinate system is right handed.
  ///
  /// ```text
  ///           Y
  ///           ^
  ///           |
  ///           |
  ///           |
  ///           --------> X
  ///          /
  ///         /
  ///        Z
  /// ```
  ///
  /// The listener position is `(0, 0, 0)` by default but can be changed
  /// with [set3dListenerParameters].
  ///
  /// The parameters [posX], [posY] and [posZ] are the audio source's
  /// position coordinates.
  ///
  /// The parameters [velX], [velY] and [velZ] are the audio source's velocity.
  /// Defaults to `(0, 0, 0)`.
  ///
  /// [busId] is the bus on which to play the sound. By default it is 0,
  /// which means the sound will be played on the default player engine. If
  /// a mixing bus has already been created, you can provide its [busId] to
  /// play the sound on that bus or you can use the comfy [Bus.play] method.
  /// See [Bus] for more information.
  ///
  /// The rest of the parameters are equivalent to the non-3D version of this
  /// method ([play]).
  ///
  /// As with [play], the start of the sound is quantized to output buffer
  /// boundaries. Use [play3dClocked] when the *timing* of the sounds matters
  /// (scheduled or rhythmic playback); use [play3d] for one-shot, reactive
  /// 3D sounds where the lowest latency is preferred.
  ///
  /// **Note**: by default, the maximum number of sounds you can play is 16 and
  /// it can be changed with [setMaxActiveVoiceCount]. If this limit is reached
  /// and other instances of the same sound are played, the oldest one will be
  /// stopped to make room to play the new sound. If there are no instances of
  /// the sound and the max limit is reached, a warning will be printed and the
  /// sound will not play. This is not an error: no exception is thrown and the
  /// returned handle does not address any voice.
  ///
  /// An unpaused voice requests output-device startup only after it has been
  /// created successfully, and that startup runs off the UI thread. This method
  /// therefore does not report output-device failures; with [paused] set to
  /// `true` no device is requested at all. Use [startAudioDevice] when you need
  /// to observe a device-start failure.
  ///
  /// [scale] relative playback speed multiplier (1.0 = normal speed). It is
  /// never slower than 0.05, as with [setRelativePlaySpeed], and a negative
  /// one is the same speed with [reverse].
  ///
  /// [reverse] whether the sound plays backwards, from its end or from the
  /// end of its loop region (see [play]).
  ///
  /// [loopingStartOffsetAt] optional exact frame offset to restart
  /// looping from.
  ///
  /// [loopingEndOffsetAt] optional exact frame offset to loop before.
  /// Note: frame offset looping and Duration-based looping are
  /// mutually exclusive.
  ///
  /// With [fadeIn] greater than zero the sound fades in from silence over
  /// that time instead of starting at its [volume] from the first sample,
  /// so that a sound which does not start from silence does not click: 10
  /// to 20 milliseconds are enough (see [play]).
  ///
  /// [preservePitch] if not `null`, the sound keeps its pitch from its first
  /// sample: its speed changes how long it lasts and not its pitch, with
  /// this mode (see [play]). The Doppler effect still changes the pitch.
  ///
  /// Returns the [SoundHandle] of this new sound.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY], [posZ], [velX], [velY], [velZ],
  /// [volume] or [scale] is NaN or infinite, or if [fadeIn] is negative.
  ///
  /// Throws [SoLoudBufferStreamCanBePlayedOnlyOnceCppException] if we try to
  /// play a BufferStream using `release` buffer type more than once.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this sound.
  ///
  /// Throws [SoLoudFileNotFoundException] if [sound] streams from a file
  /// ([LoadMode.disk]) that has been deleted or moved since it was loaded.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers for [preservePitch]
  /// could not be allocated, or the copies of the music mode would not fit
  /// in their room (see [setPreservePitch]): the sound does not play.
  ///
  /// Throws [SoLoudNotImplementedException] if the sound has to start
  /// backwards ([reverse], or a negative [scale]) and cannot (see
  /// [setReverse]), or [preservePitch] is given too.
  SoundHandle play3d(
    AudioSource sound,
    double posX,
    double posY,
    double posZ, {
    double velX = 0,
    double velY = 0,
    double velZ = 0,
    int busId = 0,
    double volume = 1,
    bool paused = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    double scale = 1,
    bool reverse = false,
    Duration fadeIn = Duration.zero,
    PreservePitchMode? preservePitch,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    checkFinite(velX, 'velX');
    checkFinite(velY, 'velY');
    checkFinite(velZ, 'velZ');
    checkFinite(volume, 'volume');
    checkFinite(scale, 'scale');
    if (fadeIn.isNegative) {
      throw ArgumentError.value(fadeIn, 'fadeIn', 'must not be negative');
    }
    validateLoopRegion(
      start: loopingStartAt,
      end: loopingEndAt,
      startOffset: loopingStartOffsetAt,
      endOffset: loopingEndOffsetAt,
    );

    _checkNotFadingToDispose(sound, from: 'play3d()');
    final ret = _controller.soLoudFFI.play3d(
      sound.soundHash,
      posX,
      posY,
      posZ,
      velX: velX,
      velY: velY,
      velZ: velZ,
      busId: busId,
      volume: volume,
      paused: paused,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      scale: _signedScale(scale, reverse: reverse),
      fadeIn: fadeIn,
      preservePitch: preservePitch,
    );

    if (!_checkPlaybackResult(
      ret,
      from: 'play3d()',
      reverse: reverse || scale < 0,
      preservePitch: preservePitch,
    )) {
      // Non-blocking failure: nothing is playing, so don't register
      // the zeroed handle against the audio source.
      return ret.newHandle;
    }

    _registerHandle(sound, ret.newHandle, from: 'play3d()');
    return ret.newHandle;
  }

  /// play3dClocked() is the 3d version of the [playClocked] call.
  ///
  /// Instead of panning like with the "2d" version of the call, the 3d
  /// version requires 3d position and optionally velocity vector. Like its
  /// 2d version, this one delays the start of the sound based on the
  /// [soundTime] parameter, so that firing off sounds rapidly won't cause
  /// the sounds to "clump" together at the start of the next sound buffer.
  ///
  /// [soundTime] is your app's "physics time". The engine will use that time
  /// (as well as the time previously used) to calculate the delay between
  /// two sound effects.
  ///
  /// The scheduling behavior and the pros/cons versus [play3d] are the same
  /// as for [playClocked] (see its documentation): sample-accurate spacing
  /// at the cost of a constant ~2 output buffers of latency, a monotonically
  /// increasing time to provide, and no `paused` parameter.
  ///
  /// [busId] if not 0, the sound will be played on the mixing bus with this
  /// ID instead of the main engine. See [Bus.play3dClocked].
  ///
  /// The rest of the parameters are equivalent to [play3d].
  ///
  /// The schedule is expressed in samples against the engine clock, which only
  /// advances while the output device is mixing, so a voice scheduled against a
  /// stopped device keeps its exact offset and starts counting down once the
  /// device runs. Device startup is therefore queued rather than performed
  /// inline, and this method does not report output-device failures — listen to
  /// [audioDeviceStartFailures] for those.
  /// [scale] relative playback speed multiplier (1.0 = normal speed). It is
  /// never slower than 0.05, as with [setRelativePlaySpeed], and a negative
  /// one is the same speed with [reverse].
  ///
  /// [reverse] whether the sound plays backwards, from its end or from the
  /// end of its loop region (see [play]).
  ///
  /// [looping] whether the sound should loop when reaching the end.
  ///
  /// [loopingStartAt] time position to restart playback when looping.
  ///
  /// [loopingEndAt] optional exclusive end point for looping.
  ///
  /// [loopingStartOffsetAt] optional exact frame offset to restart
  /// looping from.
  ///
  /// [loopingEndOffsetAt] optional exact frame offset to loop before.
  /// Note: frame offset looping and Duration-based looping are mutually
  /// exclusive.
  ///
  /// [preservePitch] if not `null`, the sound keeps its pitch from its first
  /// sample: its speed changes how long it lasts and not its pitch, with
  /// this mode (see [play]). The Doppler effect still changes the pitch.
  ///
  /// [repeatEvery] if given, the sound starts again every that long until
  /// the returned handle is stopped, as in [playClocked] (see its
  /// documentation). Every pass sounds from the position of the voice, which
  /// the 3D setters move for all of them.
  ///
  /// Returns the [SoundHandle] of this new sound.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY], [posZ], [velX], [velY], [velZ],
  /// [volume] or [scale] is NaN or infinite.
  ///
  /// Throws [SoLoudBufferStreamCanBePlayedOnlyOnceCppException] if we try to
  /// play a BufferStream using `release` buffer type more than once.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the given [sound]
  /// is not found.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this sound.
  ///
  /// Throws [SoLoudFileNotFoundException] if [sound] streams from a file
  /// ([LoadMode.disk]) that has been deleted or moved since it was loaded.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers for [preservePitch]
  /// could not be allocated, or the copies of the music mode would not fit
  /// in their room (see [setPreservePitch]): the sound does not play.
  ///
  /// Throws [ArgumentError] if [repeatEvery] is zero or negative, or is given
  /// together with [looping].
  ///
  /// Throws [SoLoudNotImplementedException] if [repeatEvery] is given for a
  /// sound that is not held decoded in memory: a [LoadMode.disk] stream, a
  /// buffer stream that is [BufferingType.released] or still receives data,
  /// a waveform. Also if the sound has to start backwards ([reverse], or a
  /// negative [scale]) and cannot (see [setReverse]), or [repeatEvery] or
  /// [preservePitch] is given too.
  ///
  /// Throws [SoLoudInvalidParameterException] if [repeatEvery] is shorter
  /// than one frame of the sound, or so short that more than 256 passes
  /// would sound at once.
  SoundHandle play3dClocked(
    AudioSource sound,
    Duration soundTime,
    double posX,
    double posY,
    double posZ, {
    double velX = 0,
    double velY = 0,
    double velZ = 0,
    int busId = 0,
    double volume = 1,
    double scale = 1,
    bool reverse = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    checkFinite(velX, 'velX');
    checkFinite(velY, 'velY');
    checkFinite(velZ, 'velZ');
    checkFinite(volume, 'volume');
    checkFinite(scale, 'scale');
    validateLoopRegion(
      start: loopingStartAt,
      end: loopingEndAt,
      startOffset: loopingStartOffsetAt,
      endOffset: loopingEndOffsetAt,
    );
    checkRepeatEvery(repeatEvery, looping: looping);

    _checkNotFadingToDispose(sound, from: 'play3dClocked()');
    final ret = _controller.soLoudFFI.play3dClocked(
      sound.soundHash,
      soundTime,
      posX,
      posY,
      posZ,
      velX: velX,
      velY: velY,
      velZ: velZ,
      busId: busId,
      volume: volume,
      scale: _signedScale(scale, reverse: reverse),
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );

    if (!_checkPlaybackResult(
      ret,
      from: 'play3dClocked()',
      reverse: reverse || scale < 0,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    )) {
      // Non-blocking failure: nothing is playing, so don't register
      // the zeroed handle against the audio source.
      return ret.newHandle;
    }

    _registerHandle(sound, ret.newHandle, from: 'play3dClocked()');
    return ret.newHandle;
  }

  /// play3dScheduled() is the 3d version of the [playScheduled] call.
  ///
  /// Instead of panning like with the "2d" version of the call, the 3d
  /// version requires 3d position and optionally velocity vector. Like its
  /// 2d version, this one starts playing a sound at an absolute engine time
  /// (see [getEngineTime]), with sample accuracy.
  ///
  /// [sound] the audio source to play.
  ///
  /// [atTime] the absolute engine time at which the sound should start.
  ///
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  ///
  /// [duration] if provided, the sound is automatically stopped at
  /// [atTime] + [duration], scheduled atomically on the native side in the
  /// same call (unlike [scheduleStop], which measures from call time).
  ///
  /// [fadeOut] if greater than zero, the sound fades to silence over the
  /// last [fadeOut] of its [duration] instead of being cut there, so the
  /// stop does not click (see [playScheduled]). Without [duration] it does
  /// nothing. Throws [ArgumentError] if it is negative.
  ///
  /// [velX], [velY], [velZ] are the audio source velocity.
  ///
  /// [busId] if not 0, the sound will be played on the mixing bus with this
  /// ID instead of the main engine. See [Bus.play3dScheduled].
  ///
  /// [volume] 1.0 full volume.
  ///
  /// [scale] relative playback speed multiplier (1.0 = normal speed). It is
  /// never slower than 0.05, as with [setRelativePlaySpeed], and a negative
  /// one is the same speed with [reverse].
  ///
  /// [reverse] whether the sound plays backwards, from its end or from the
  /// end of its loop region (see [play]).
  ///
  /// [looping] whether the sound should loop when reaching the end.
  ///
  /// [loopingStartAt] time position to restart playback when looping.
  ///
  /// [loopingEndAt] optional exclusive end point for looping.
  ///
  /// [loopingStartOffsetAt] optional exact frame offset to restart looping
  /// from.
  ///
  /// [loopingEndOffsetAt] optional exact frame offset to loop before.
  /// Note: frame offset looping and Duration-based looping are mutually
  /// exclusive.
  ///
  /// [preservePitch] if not `null`, the sound keeps its pitch from its first
  /// sample: its speed changes how long it lasts and not its pitch, with
  /// this mode (see [play]). The Doppler effect still changes the pitch.
  ///
  /// [repeatEvery] if given, the sound starts again every that long until
  /// the returned handle is stopped, as in [playScheduled] (see its
  /// documentation). Every pass sounds from the position of the voice, which
  /// the 3D setters move for all of them.
  ///
  /// Returns the [SoundHandle] of this new sound.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY], [posZ], [velX], [velY], [velZ],
  /// [volume] or [scale] is NaN or infinite.
  ///
  /// Throws [SoLoudBufferStreamCanBePlayedOnlyOnceCppException] if we try to
  /// play a BufferStream using `release` buffer type more than once.
  ///
  /// Throws [SoLoudSoundHashNotFoundDartException] if the given [sound]
  /// is not found.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this sound.
  ///
  /// Throws [SoLoudFileNotFoundException] if [sound] streams from a file
  /// ([LoadMode.disk]) that has been deleted or moved since it was loaded.
  ///
  /// Throws [SoLoudOutOfMemoryException] if the buffers for [preservePitch]
  /// could not be allocated, or the copies of the music mode would not fit
  /// in their room (see [setPreservePitch]): the sound does not play.
  ///
  /// Throws [ArgumentError] if [repeatEvery] is zero or negative, or is given
  /// together with [looping].
  ///
  /// Throws [SoLoudNotImplementedException] if [repeatEvery] is given for a
  /// sound that is not held decoded in memory: a [LoadMode.disk] stream, a
  /// buffer stream that is [BufferingType.released] or still receives data,
  /// a waveform. Also if the sound has to start backwards ([reverse], or a
  /// negative [scale]) and cannot (see [setReverse]), or [repeatEvery] or
  /// [preservePitch] is given too.
  ///
  /// Throws [SoLoudInvalidParameterException] if [repeatEvery] is shorter
  /// than one frame of the sound, or so short that more than 256 passes
  /// would sound at once.
  ///
  /// The schedule is expressed in samples against the engine clock, which only
  /// advances while the output device is mixing, so a voice scheduled against a
  /// stopped device keeps its exact offset and starts counting down once the
  /// device runs. Device startup is therefore queued rather than performed
  /// inline, and this method does not report output-device failures — listen to
  /// [audioDeviceStartFailures] for those.
  SoundHandle play3dScheduled(
    AudioSource sound,
    Duration atTime,
    double posX,
    double posY,
    double posZ, {
    Duration? duration,
    Duration fadeOut = Duration.zero,
    double velX = 0,
    double velY = 0,
    double velZ = 0,
    int busId = 0,
    double volume = 1,
    double scale = 1,
    bool reverse = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    checkFinite(velX, 'velX');
    checkFinite(velY, 'velY');
    checkFinite(velZ, 'velZ');
    checkFinite(volume, 'volume');
    checkFinite(scale, 'scale');
    validateLoopRegion(
      start: loopingStartAt,
      end: loopingEndAt,
      startOffset: loopingStartOffsetAt,
      endOffset: loopingEndOffsetAt,
    );
    checkRepeatEvery(repeatEvery, looping: looping);
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }

    _checkNotFadingToDispose(sound, from: 'play3dScheduled()');
    // The stop of a duration with a fade is scheduled below.
    final fadedStop = _fadedStopOf(duration, fadeOut);
    final ret = _controller.soLoudFFI.play3dScheduled(
      sound.soundHash,
      atTime,
      posX,
      posY,
      posZ,
      duration: fadedStop != null ? Duration.zero : duration ?? Duration.zero,
      velX: velX,
      velY: velY,
      velZ: velZ,
      busId: busId,
      volume: volume,
      scale: _signedScale(scale, reverse: reverse),
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );

    if (!_checkPlaybackResult(
      ret,
      from: 'play3dScheduled()',
      reverse: reverse || scale < 0,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    )) {
      // Non-blocking failure: nothing is playing, so don't register
      // the zeroed handle against the audio source.
      return ret.newHandle;
    }

    _registerHandle(sound, ret.newHandle, from: 'play3dScheduled()');
    if (fadedStop != null) {
      _controller.soLoudFFI.stopScheduled(
        ret.newHandle,
        atTime + duration!,
        fadeOut: fadedStop,
      );
    }
    return ret.newHandle;
  }

  /// Since SoLoud has no knowledge of the scale of your coordinates,
  /// you may need to adjust the speed of sound for these effects
  /// to work correctly. The default value is 343, which assumes
  /// that your world coordinates are in meters (where 1 unit is 1 meter),
  /// and that the environment is dry air at around 20 degrees Celsius.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [speed] is NaN or infinite.
  void set3dSoundSpeed(double speed) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(speed, 'speed');
    _controller.soLoudFFI.set3dSoundSpeed(speed);
  }

  /// Gets the speed of sound.
  ///
  /// See [set3dSoundSpeed] for details.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  double get3dSoundSpeed() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.get3dSoundSpeed();
  }

  /// Sets the position, at-vector, up-vector and velocity
  /// parameters of the 3D audio listener with one call.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY], [posZ], [atX], [atY], [atZ],
  /// [upX], [upY], [upZ], [velocityX], [velocityY] or [velocityZ] is NaN or
  /// infinite.
  void set3dListenerParameters(
    double posX,
    double posY,
    double posZ,
    double atX,
    double atY,
    double atZ,
    double upX,
    double upY,
    double upZ,
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    checkFinite(atX, 'atX');
    checkFinite(atY, 'atY');
    checkFinite(atZ, 'atZ');
    checkFinite(upX, 'upX');
    checkFinite(upY, 'upY');
    checkFinite(upZ, 'upZ');
    checkFinite(velocityX, 'velocityX');
    checkFinite(velocityY, 'velocityY');
    checkFinite(velocityZ, 'velocityZ');
    _controller.soLoudFFI.set3dListenerParameters(
      posX,
      posY,
      posZ,
      atX,
      atY,
      atZ,
      upX,
      upY,
      upZ,
      velocityX,
      velocityY,
      velocityZ,
    );
  }

  /// Sets the position parameter of the 3D audio listener.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY] or [posZ] is NaN or infinite.
  void set3dListenerPosition(double posX, double posY, double posZ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    _controller.soLoudFFI.set3dListenerPosition(posX, posY, posZ);
  }

  /// Sets the at-vector of the 3D audio listener: the direction it looks at
  /// (not its position, see [set3dListenerPosition]).
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [atX], [atY] or [atZ] is NaN or infinite.
  void set3dListenerAt(double atX, double atY, double atZ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(atX, 'atX');
    checkFinite(atY, 'atY');
    checkFinite(atZ, 'atZ');
    _controller.soLoudFFI.set3dListenerAt(atX, atY, atZ);
  }

  /// Sets the up-vector parameter of the 3D audio listener.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [upX], [upY] or [upZ] is NaN or infinite.
  void set3dListenerUp(double upX, double upY, double upZ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(upX, 'upX');
    checkFinite(upY, 'upY');
    checkFinite(upZ, 'upZ');
    _controller.soLoudFFI.set3dListenerUp(upX, upY, upZ);
  }

  /// Sets the 3D listener's velocity vector.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [velocityX], [velocityY] or [velocityZ] is NaN
  /// or infinite.
  void set3dListenerVelocity(
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(velocityX, 'velocityX');
    checkFinite(velocityY, 'velocityY');
    checkFinite(velocityZ, 'velocityZ');
    _controller.soLoudFFI.set3dListenerVelocity(
      velocityX,
      velocityY,
      velocityZ,
    );
  }

  /// Sets the position and velocity parameters of a live
  /// 3D audio source with one call.
  ///
  /// The sound instance is provided via its [handle].
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY], [posZ], [velocityX], [velocityY]
  /// or [velocityZ] is NaN or infinite.
  void set3dSourceParameters(
    SoundHandle handle,
    double posX,
    double posY,
    double posZ,
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    checkFinite(velocityX, 'velocityX');
    checkFinite(velocityY, 'velocityY');
    checkFinite(velocityZ, 'velocityZ');
    _controller.soLoudFFI.set3dSourceParameters(
      handle,
      posX,
      posY,
      posZ,
      velocityX,
      velocityY,
      velocityZ,
    );
  }

  /// Sets the position of a live 3D audio source.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [posX], [posY] or [posZ] is NaN or infinite.
  void set3dSourcePosition(
    SoundHandle handle,
    double posX,
    double posY,
    double posZ,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(posX, 'posX');
    checkFinite(posY, 'posY');
    checkFinite(posZ, 'posZ');
    _controller.soLoudFFI.set3dSourcePosition(handle, posX, posY, posZ);
  }

  /// Set the velocity parameter of a live 3D audio source.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [velocityX], [velocityY] or [velocityZ] is NaN
  /// or infinite.
  void set3dSourceVelocity(
    SoundHandle handle,
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(velocityX, 'velocityX');
    checkFinite(velocityY, 'velocityY');
    checkFinite(velocityZ, 'velocityZ');
    _controller.soLoudFFI.set3dSourceVelocity(
      handle,
      velocityX,
      velocityY,
      velocityZ,
    );
  }

  /// Sets the minimum and maximum distance parameters
  /// of a live 3D audio source.
  ///
  /// Default values are 1 and 1000000.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [minDistance] or [maxDistance] is NaN or
  /// infinite.
  void set3dSourceMinMaxDistance(
    SoundHandle handle,
    double minDistance,
    double maxDistance,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(minDistance, 'minDistance');
    checkFinite(maxDistance, 'maxDistance');
    _controller.soLoudFFI.set3dSourceMinMaxDistance(
      handle,
      minDistance,
      maxDistance,
    );
  }

  /// You can change the attenuation model and rolloff factor parameters of
  /// a live 3D audio source.
  ///
  /// ```text
  /// 0 NO_ATTENUATION        No attenuation
  /// 1 INVERSE_DISTANCE      Inverse distance attenuation model
  /// 2 LINEAR_DISTANCE       Linear distance attenuation model
  /// 3 EXPONENTIAL_DISTANCE  Exponential distance attenuation model
  /// ```
  /// The default values are NO_ATTENUATION and 1.
  ///
  /// See https://solhsa.com/soloud/concepts3d.html.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [attenuationRolloffFactor] is NaN or infinite.
  void set3dSourceAttenuation(
    SoundHandle handle,
    int attenuationModel,
    double attenuationRolloffFactor,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(attenuationRolloffFactor, 'attenuationRolloffFactor');
    _controller.soLoudFFI.set3dSourceAttenuation(
      handle,
      attenuationModel,
      attenuationRolloffFactor,
    );
  }

  /// Sets the doppler factor of a live 3D audio source.
  /// 0 = disable, 1 = normal, >1 = exaggerated
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [dopplerFactor] is NaN or infinite.
  void set3dSourceDopplerFactor(SoundHandle handle, double dopplerFactor) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(dopplerFactor, 'dopplerFactor');
    _controller.soLoudFFI.set3dSourceDopplerFactor(handle, dopplerFactor);
  }

  /// Sets the minimum and maximum distance that every 3D voice started later
  /// from [sound] begins with.
  ///
  /// The handle setters ([set3dSourceMinMaxDistance] and the others) act on
  /// one voice that already exists, so they have to be repeated after every
  /// `play3d` and the voice can be heard for a moment without them. The
  /// `set3dDefault*` methods set the values once on the sound: every voice
  /// created by `play3d`, `play3dClocked` or `play3dScheduled` copies them
  /// when it is created, so they hold from its first sample (also while the
  /// automatic 3D update is disabled, see [set3dAutoUpdate]).
  ///
  /// ```dart
  /// final torch = await SoLoud.instance.loadAsset('assets/torch.ogg');
  /// SoLoud.instance
  ///   ..set3dDefaultAttenuation(torch, 2, 1) // linear
  ///   ..set3dDefaultMinMaxDistance(torch, 1, 30);
  /// // Every torch now gets quieter with distance, with no call on its handle.
  /// SoLoud.instance.play3d(torch, x, y, z, looping: true);
  /// ```
  ///
  /// Voices of [sound] that are already playing keep their values, and a
  /// handle setter still changes a single voice afterwards. Nothing happens
  /// if [sound] is not loaded.
  ///
  /// The defaults are `1` and `1000000`.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [minDistance] or [maxDistance] is NaN or
  /// infinite.
  void set3dDefaultMinMaxDistance(
    AudioSource sound,
    double minDistance,
    double maxDistance,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(minDistance, 'minDistance');
    checkFinite(maxDistance, 'maxDistance');
    _controller.soLoudFFI.set3dDefaultMinMaxDistance(
      sound.soundHash,
      minDistance,
      maxDistance,
    );
  }

  /// Sets the attenuation model and rolloff factor that every 3D voice
  /// started later from [sound] begins with.
  ///
  /// [attenuationModel] is the same as in [set3dSourceAttenuation]:
  /// `0` no attenuation (the default), `1` inverse distance, `2` linear
  /// distance, `3` exponential distance. The default rolloff factor is `1`.
  ///
  /// See [set3dDefaultMinMaxDistance] for how the defaults of a sound work.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [attenuationRolloffFactor] is NaN or infinite.
  void set3dDefaultAttenuation(
    AudioSource sound,
    int attenuationModel,
    double attenuationRolloffFactor,
  ) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(attenuationRolloffFactor, 'attenuationRolloffFactor');
    _controller.soLoudFFI.set3dDefaultAttenuation(
      sound.soundHash,
      attenuationModel,
      attenuationRolloffFactor,
    );
  }

  /// Sets the doppler factor that every 3D voice started later from [sound]
  /// begins with. 0 = disable, 1 = normal (the default), >1 = exaggerated.
  ///
  /// See [set3dDefaultMinMaxDistance] for how the defaults of a sound work.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  ///
  /// Throws [ArgumentError] if [dopplerFactor] is NaN or infinite.
  void set3dDefaultDopplerFactor(AudioSource sound, double dopplerFactor) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(dopplerFactor, 'dopplerFactor');
    _controller.soLoudFFI.set3dDefaultDopplerFactor(
      sound.soundHash,
      dopplerFactor,
    );
  }

  /// Sets whether every 3D setter applies its change at once.
  ///
  /// By default (`true`) each 3D setter (the `set3dListener*` and
  /// `set3dSource*` methods and [set3dSoundSpeed]) recomputes the panning,
  /// attenuation and doppler of all the 3D voices before it returns. A game
  /// that moves many sources calls these setters many times per frame, and
  /// each call is a full pass over the 3D voices.
  ///
  /// With `false` the setters only store their values, and nothing is heard
  /// of them until [update3dAudio] is called. Call it once per frame, after
  /// the listener and all the sources have been updated:
  ///
  /// ```dart
  /// SoLoud.instance.set3dAutoUpdate(false); // once, after init()
  ///
  /// void update(double dt) {
  ///   SoLoud.instance.set3dListenerParameters(/* ... */);
  ///   for (final e in movingEmitters) {
  ///     SoLoud.instance.set3dSourceParameters(e.handle, /* ... */);
  ///   }
  ///   SoLoud.instance.update3dAudio(); // one pass for all of them
  /// }
  /// ```
  ///
  /// A voice started with `play3d` and its variants is placed with the values
  /// passed to that call and the listener values set so far, in both modes.
  /// What is set on its handle afterwards (attenuation, distances, doppler
  /// factor) waits for [update3dAudio] like any other setter.
  ///
  /// Passing `true` applies the values stored in the meantime.
  /// [init] restores the default.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void set3dAutoUpdate(bool enabled) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.set3dAutoUpdate(enabled);
  }

  /// Whether every 3D setter applies its change at once.
  ///
  /// See [set3dAutoUpdate] for details.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  bool get3dAutoUpdate() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return _controller.soLoudFFI.get3dAutoUpdate();
  }

  /// Applies the values stored by the 3D setters to all the 3D voices, in
  /// one pass.
  ///
  /// Needed only after `set3dAutoUpdate(false)`: see [set3dAutoUpdate]. With
  /// the automatic update enabled every setter has already done it.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  void update3dAudio() {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    _controller.soLoudFFI.update3dAudio();
  }

  // ///////////////////////////////////////
  // waveform audio data
  // ///////////////////////////////////////

  /// Read [numSamplesNeeded] audio data from a file equally spaced in time.
  /// The returned Float32List is not guaranteed to be [numSamplesNeeded] long.
  /// Each value in the returned Float32List is in the range -1.0 to 1.0 (but
  /// not guaranteed). Their values are the average of audio data from the
  /// previous index sample if [average] is true.
  /// NOTE: this is not available on Web. Use [readSamplesFromMem] instead.
  ///
  /// [completeFileName] the complete path to the audio file.
  ///
  /// [numSamplesNeeded] is not guaranteed to be the same length as the returned
  /// Float32List. This could happen if the [endTime] is greater than the audio
  /// lenght.
  ///
  /// [startTime] in seconds. Defaults to 0.
  ///
  /// [endTime] in seconds. Defaults to -1. If -1, the audio will be read until
  /// the end of the file.
  ///
  /// [average] if true, the returned Float32List will be filled with the
  /// average of the samples from the previous index sample. Defaults to false.
  /// When true it does not affect performance much.
  ///
  /// Here a representation of the range [startTime] to [endTime] in the audio
  /// with [numSamplesNeeded]=10:
  ///
  /// 0      1      2      3      4      5      6      7      8      9
  /// |------|------|------|------|------|------|------|------|------|
  ///                ------- with [average]=true all the samples are the
  ///                        average of the samples from 2 to 3 and it is
  ///                        stored in the returned Float32List at index 3.
  ///                      - with [average]=false the value returned at index
  ///                        3 is the value got at 3.
  ///
  /// Throws [SoLoudReadSamplesNoBackendCppException] if an error occurred
  /// while initializing the backend to read samples.
  ///
  /// Throws [SoLoudReadSamplesFailedToGetDataFormatCppException] if an error
  /// occurred while reading the decoder data format.
  ///
  /// Throws [SoLoudReadSamplesFailedToSeekPcmCppException] if an error
  /// occurred when seeking audio data.
  ///
  /// Throws [SoLoudReadSamplesFailedToReadPcmFramesCppException] if an error
  /// occurred when reading PCM frames.
  ///
  /// See also [readSamplesFromMem].
  Future<Float32List> readSamplesFromFile(
    String completeFileName,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  }) async {
    assert(
      endTime == -1 || endTime > startTime,
      '[endTime] must be greater than [startTime].',
    );
    assert(startTime >= 0, '[startTime] must be greater than or equal to 0.');
    final samples = await compute(_readSamplesFromFile, {
      'completeFileName': completeFileName,
      'numSamplesNeeded': numSamplesNeeded,
      'startTime': startTime,
      'endTime': endTime,
      'average': average,
    });

    return samples;
  }

  /// Read [numSamplesNeeded] audio data from a audio buffer equally spaced
  /// in time.
  /// The returned Float32List is not guaranteed to be [numSamplesNeeded] long.
  /// Each value in the returned Float32List is in the range -1.0 to 1.0 (but
  /// not guaranteed). Their values are the average of audio data from the
  /// previous index sample if [average] is true.
  /// NOTE: on Web this is synchronous and could freeze the UI.
  ///
  /// [buffer] the audio file buffer.
  ///
  /// [numSamplesNeeded] is not guaranteed to be the same length as the returned
  /// Float32List. This could happen if the [endTime] is greater than the audio
  /// lenght.
  ///
  /// [startTime] in seconds. Defaults to 0.
  ///
  /// [endTime] in seconds. Defaults to -1. If -1, the audio will be read until
  /// the end of the file.
  ///
  /// [average] if true, the returned Float32List will be filled with the
  /// average of the samples from the previous index sample. Defaults to false.
  /// When true it does not affect performance much.
  ///
  /// Here a representation of the range [startTime] to [endTime] in the audio
  /// with [numSamplesNeeded]=10:
  ///
  /// 0      1      2      3      4      5      6      7      8      9
  /// |------|------|------|------|------|------|------|------|------|
  ///                ------- with [average]=true all the samples are the
  ///                        average of the samples from 2 to 3 and it is
  ///                        stored in the returned Float32List at index 3.
  ///                      - with [average]=false the value returned at index
  ///                        3 is the value got at 3.
  ///
  /// Throws [SoLoudReadSamplesNoBackendCppException] if an error occurred
  /// while initializing the backend to read samples.
  ///
  /// Throws [SoLoudReadSamplesFailedToGetDataFormatCppException] if an error
  /// occurred while reading the decoder data format.
  ///
  /// Throws [SoLoudReadSamplesFailedToSeekPcmCppException] if an error
  /// occurred when seeking audio data.
  ///
  /// Throws [SoLoudReadSamplesFailedToReadPcmFramesCppException] if an error
  /// occurred when reading PCM frames.
  ///
  /// See also [readSamplesFromFile].
  Future<Float32List> readSamplesFromMem(
    Uint8List buffer,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  }) async {
    assert(
      endTime == -1 || endTime > startTime,
      '[endTime] must be greater than [startTime].',
    );
    assert(startTime >= 0, '[startTime] must be greater than or equal to 0.');
    final samples = await compute(_readSamplesFromMem, {
      'buffer': buffer,
      'numSamplesNeeded': numSamplesNeeded,
      'startTime': startTime,
      'endTime': endTime,
      'average': average,
    });

    return samples;
  }

  /////////////////////////////////////////
  /// Mixing Bus
  /// How it works:
  /// https://solhsa.com/soloud/mixbus.html
  /// https://solhsa.com/soloud/soloud_20200207.html#mixing-bus
  /////////////////////////////////////////

  /// Create a new mixing bus.
  ///
  /// [name] optional name of the bus to later identify it.
  ///
  /// Throws [SoLoudNotInitializedException] if the engine is not initialized.
  Bus createMixingBus({String name = ''}) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    return Bus(name: name);
  }

  // ////////////////////////////////////////////////
  // Realtime Stream & Custom DSP
  // ////////////////////////////////////////////////

  /// Creates a low-latency, lock-free real-time PCM stream (`RealtimeStream`)
  /// backed by a single-producer single-consumer (SPSC) planar ring buffer and
  /// a historical rewind window for instantaneous playing-window mixer
  /// injection.
  ///
  /// Unlike [setBufferStream] (which is designed for media/network streaming
  /// with decoders and buffering pauses), [setRealtimeStream] is designed for
  /// real-time interactive synthesis, drum machines, WebRTC/VoIP audio frames,
  /// and emulator audio:
  /// - Zero mutex contention on the audio thread (`std::memory_order_acquire` /
  ///   `release` atomic indices).
  /// - SIMD-accelerated de-interleaving (`SSE2`, `NEON`, `wasm_simd128`) on
  ///   the producer side.
  /// - Smooth 64-sample cosine fade-out on underrun and fade-in on recovery
  ///   (never auto-pauses the voice).
  /// - Instantaneous playing-window splice (`pushFloat32`,
  ///   `pushClockedFloat32`, `pushScheduledFloat32`) when `renderAheadFrames`
  ///   is enabled in [init].
  ///
  /// Parameters:
  /// - [sampleRate]: Stream sample rate in Hz (default `48000`). Match the
  ///   engine sample rate to bypass resampling overhead.
  /// - [channels]: Channel configuration (default [Channels.stereo]).
  /// - [format]: Input PCM format: [BufferType.f32le] (interleaved 32-bit
  ///   float, default), [BufferType.s16le] (interleaved 16-bit signed int), or
  ///   [BufferType.f32lePlanar] (contiguous channel-planar 32-bit float).
  /// - [bufferFrames]: Forward ring buffer capacity in frames (default
  ///   `2048`). Native code rounds it up to a power of two and raises it to at
  ///   least two engine mix quanta (the `bufferSize` given to [init], in
  ///   stream frames), so a feeder can always keep one quantum buffered.
  /// - [historyFrames]: Minimum historical rewind window in frames retained
  ///   so the mixer can retroactively re-mix the currently playing window when
  ///   new samples arrive (default `4096`). Native code raises it as needed to
  ///   cover the `renderAheadFrames` window given to [init] (plus two
  ///   resampler blocks), so a smaller value cannot break re-mixing.
  /// - [autoDispose]: Whether to automatically dispose the source when all
  ///   playing handles finish (default `false`).
  @experimental
  RealtimeStreamHandle setRealtimeStream({
    int sampleRate = 48000,
    Channels channels = Channels.stereo,
    BufferType format = BufferType.f32le,
    int bufferFrames = 2048,
    int historyFrames = 4096,
    bool autoDispose = false,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    if (format != BufferType.f32le &&
        format != BufferType.s16le &&
        format != BufferType.f32lePlanar) {
      throw ArgumentError.value(
        format,
        'format',
        'setRealtimeStream supports only BufferType.f32le, BufferType.s16le, '
            'or BufferType.f32lePlanar.',
      );
    }
    final ret = _controller.soLoudFFI.setRealtimeStream(
      sampleRate,
      channels.count,
      format.value,
      bufferFrames,
      historyFrames,
    );
    _logPlayerError(ret.error, from: 'setRealtimeStream() result');
    if (ret.error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(ret.error);
    }
    final newSound = _addNewSound(ret.error, '', ret.soundHash.hash)
      ..autoDispose = autoDispose;
    return RealtimeStreamHandle(
      source: newSound,
      sampleRate: sampleRate,
      channels: channels,
      format: format,
      bufferFrames: bufferFrames,
      historyFrames: historyFrames,
      engineQuantumFrames: _sampleRate > 0
          ? (_bufferSize * sampleRate / _sampleRate).ceil()
          : _bufferSize,
    );
  }

  /// Creates a procedural [AudioSource] (`CustomAudioSource`) whose audio
  /// frames are generated synchronously on the audio thread by a native
  /// C/C++/Rust callback or a Web JS/Wasm function.
  ///
  /// Every call to [play], [play3d], [playClocked], or [playScheduled] on the
  /// returned [AudioSource] spawns an independent voice instance (allowing full
  /// polyphony, per-voice 3D spatialization, pitch scaling, faders, and filter
  /// chains).
  ///
  /// Parameters:
  /// - [sampleRate]: Base sample rate of the procedural source in Hz (default
  ///   `48000`).
  /// - [channels]: Output channel configuration (default [Channels.stereo]).
  /// - [dspCallbackAddress]: Address of a native function with signature
  ///   `SoLoudSourceDspCallback_t` (`unsigned int (*)(float* buffer, unsigned
  ///   int samplesToRead, unsigned int bufferSize, unsigned int channels, float
  ///   sampleRate, double streamTime, double streamPosition, uint32_t*
  ///   outHasEnded, void* userData)`).
  /// - [onInstanceCreatedAddress]: Optional native lifecycle callback
  ///   (`void (*)(uint32_t isCreated, unsigned int playIndex, void*
  ///   userData)`) invoked once when a voice instance is created
  ///   (`isCreated == 1`) and once when it is destroyed (`isCreated == 0`).
  /// - [onInstanceDestroyedAddress]: The same lifecycle callback, accepted
  ///   under this name too. If both are given they must be the same address
  ///   (an [ArgumentError] is thrown otherwise).
  /// - [userdataAddress]: Optional opaque pointer passed to the callbacks.
  /// - [webJsFunctionName]: On Web, the name of a JavaScript function on
  ///   `globalThis` (e.g. `'myCustomSynthDsp'`) invoked synchronously from
  ///   WASM via `EM_ASM_INT`. Only the single-threaded WASM build can call
  ///   it: the multi-threaded build renders in an AudioWorklet, which does
  ///   not see the page's `globalThis`, so the source stays silent there (a
  ///   warning is logged). Set `self.flutter_soloud_force_single_threaded =
  ///   true` before loading `init_soloud.js` to use the single-threaded build.
  /// - [mustTickWhenInaudible]: Whether the voices keep advancing (calling
  ///   the DSP callback) while inaudible, e.g. at zero volume (default
  ///   `true`). Applies to every voice of this source; see
  ///   [setInaudibleBehavior] to change it per voice.
  /// - [killWhenInaudible]: Whether a voice is stopped once it becomes
  ///   inaudible (default `false`). As with [setInaudibleBehavior], the engine
  ///   evaluates this during its 3D audio update, so it only takes effect for
  ///   voices started with `play3d` (where distance attenuation makes them
  ///   inaudible); a 2D voice faded to zero volume keeps playing.
  /// - [autoDispose]: Whether to dispose the source automatically when all
  ///   voices finish (default `false`).
  /// - [singleInstance]: Whether playing the source stops the voice already
  ///   playing it (default `false`). Use it when the callback renders one
  ///   shared state, such as a synthesizer: every voice calls it once per
  ///   mix.
  @experimental
  AudioSource createCustomAudioSource({
    int sampleRate = 48000,
    Channels channels = Channels.stereo,
    int dspCallbackAddress = 0,
    int onInstanceCreatedAddress = 0,
    int onInstanceDestroyedAddress = 0,
    int userdataAddress = 0,
    String? webJsFunctionName,
    bool mustTickWhenInaudible = true,
    bool killWhenInaudible = false,
    bool autoDispose = false,
    bool singleInstance = false,
  }) {
    if (!isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    final ret = _controller.soLoudFFI.createCustomAudioSource(
      sampleRate: sampleRate,
      channels: channels.count,
      mustTickWhenInaudible: mustTickWhenInaudible,
      killWhenInaudible: killWhenInaudible,
      dspCallbackAddress: dspCallbackAddress,
      onInstanceCreatedAddress: onInstanceCreatedAddress,
      onInstanceDestroyedAddress: onInstanceDestroyedAddress,
      userdataAddress: userdataAddress,
      webJsFunctionName: webJsFunctionName,
      singleInstance: singleInstance,
    );
    _logPlayerError(ret.error, from: 'createCustomAudioSource() result');
    if (ret.error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(ret.error);
    }
    final newSound = _addNewSound(ret.error, '', ret.soundHash.hash)
      ..autoDispose = autoDispose;
    return newSound;
  }

  /// The `scale` of a play as the native side takes it, with the direction the
  /// sound starts in as its sign. 0 has none: it is raised here, as the
  /// native side does with every speed that is too slow.
  static double _signedScale(double scale, {required bool reverse}) =>
      reverse ? -math.max(scale.abs(), _minPlaySpeed) : scale;

  /// The slowest play speed, in both directions (`MIN_PLAY_SPEED` in the
  /// native code).
  static const _minPlaySpeed = 0.05;

  /// Why a play that starts a sound backwards has been refused.
  static String _whyNotReversed({
    required Duration? repeatEvery,
    required PreservePitchMode? preservePitch,
  }) {
    if (repeatEvery != null) {
      return 'a sound that repeats (repeatEvery) cannot play backwards.';
    }
    if (preservePitch != null) {
      return 'a sound that keeps its pitch (preservePitch) cannot play '
          'backwards.';
    }
    return 'only a sound held decoded in memory can play backwards: one '
        'loaded with LoadMode.memory, or a preserved buffer stream that has '
        'all its data (setDataIsEnded). A disk stream, a stream that still '
        'receives data or a waveform cannot.';
  }

  /// [_checkVoiceCommand] for the calls that set the speed of a sound, which
  /// can ask one that cannot play backwards to do it.
  void _checkSpeedCommand(String name, PlayerErrors error) {
    if (error != PlayerErrors.notImplemented) {
      _checkVoiceCommand(name, error);
      return;
    }
    const message =
        'this sound cannot play backwards: its audio must be held decoded in '
        'memory (LoadMode.memory, or a preserved buffer stream), and it must '
        'not repeat (repeatEvery) nor keep its pitch (setPreservePitch).';
    _log.severe(() => '$name(): $message');
    throw const SoLoudNotImplementedException(message);
  }

  /// Throws, with the reason, for the two errors that only the `repeatEvery`
  /// argument of the clocked and the scheduled plays can cause; any other
  /// [error] is left to [_checkPlaybackResult].
  void _throwRepeatError(
    PlayerErrors error,
    Duration repeatEvery, {
    required String from,
  }) {
    final String message;
    switch (error) {
      case PlayerErrors.notImplemented:
        message =
            'repeatEvery needs a sound held decoded in memory: one loaded '
            'with LoadMode.memory, or a preserved buffer stream after '
            'setDataIsEnded. A disk stream, a stream that still receives '
            'data or a waveform cannot repeat.';
      case PlayerErrors.invalidParameter:
        message =
            'repeatEvery ($repeatEvery) is too short for this sound: it '
            'must last at least one frame of the sound, and at most 256 '
            'passes may sound at once (the length of the sound divided by '
            'repeatEvery).';
      // The other errors are not about the repetition.
      // ignore: no_default_cases
      default:
        return;
    }
    _log.severe(() => '$from: $message');
    throw switch (error) {
      PlayerErrors.notImplemented => SoLoudNotImplementedException(message),
      _ => SoLoudInvalidParameterException(message),
    };
  }

  /// Utility method used by every playback method to check a native result.
  ///
  /// The C++ side only reports [PlayerErrors.noError] when it actually
  /// created a valid voice, so anything else means the sound is not playing
  /// and the returned handle must never be used nor stored.
  ///
  /// Returns whether playback started.
  /// [PlayerErrors.maxActiveVoiceCountReached] is non-blocking by design: it
  /// is logged and reported as "not started", but it is never thrown. Every
  /// other error is thrown.
  ///
  /// [reverse], [repeatEvery] and [preservePitch] are what the play asked
  /// for: the errors they cause are thrown with the reason. A voice played
  /// with [preservePitch] that does not keep its pitch is not an error: a
  /// warning goes to the log.
  bool _checkPlaybackResult(
    ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch}) ret, {
    required String from,
    required bool reverse,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    if (reverse && ret.error == PlayerErrors.notImplemented) {
      final message = _whyNotReversed(
        repeatEvery: repeatEvery,
        preservePitch: preservePitch,
      );
      _log.severe(() => '$from: $message');
      throw SoLoudNotImplementedException(message);
    }
    if (repeatEvery != null) {
      _throwRepeatError(ret.error, repeatEvery, from: from);
    }
    _logPlayerError(ret.error, from: from);
    if (ret.error == PlayerErrors.maxActiveVoiceCountReached) {
      // The sound did not play, but this is a warning, not a failure: the
      // caller gets the zeroed handle back and no bookkeeping is created.
      return false;
    }
    if (ret.error != PlayerErrors.noError) {
      throw SoLoudCppException.fromPlayerError(ret.error);
    }
    if (ret.newHandle.id == 0) {
      // Defensive: the native side promises a valid voice handle together
      // with `noError`. Never hand back (or register) a handle that cannot
      // address a voice.
      _log.severe(() => '$from: no valid handle was returned');
      throw const SoLoudFailedToStartPlaybackCppException();
    }
    if (preservePitch != null && !ret.preservesPitch) {
      _log.warning(
        '$from: preservePitch has no effect on this sound (a realtime '
        'stream, a custom audio source, or a sample rate below 8 kHz or '
        'above 192 kHz): its speed changes its pitch',
      );
    }
    return true;
  }

  /// Utility method that logs a [Level.SEVERE] message if [playerError]
  /// is anything other than [PlayerErrors.noError] or [Level.INFO] if
  /// the error is [PlayerErrors.maxActiveVoiceCountReached].
  ///
  /// Optionally takes a [from] string, so that it can construct messages
  /// with more context:
  ///
  /// ```dart
  /// _logPlayerError(result, from: 'play()');
  /// ```
  ///
  /// The code above may produce a log record such as:
  ///
  /// ```text
  /// [SoLoud] play(): PlayerError.invalidParameter
  /// ```
  void _logPlayerError(PlayerErrors playerError, {String? from}) {
    if (playerError == PlayerErrors.noError) {
      return;
    }

    // Do not do extra work if the logger isn't listening
    // to the appropriate level.
    final logLevel = playerError == PlayerErrors.maxActiveVoiceCountReached
        ? Level.INFO
        : Level.SEVERE;

    if (!_log.isLoggable(logLevel)) {
      return;
    }

    final strBuf = StringBuffer();
    if (from != null) {
      strBuf.write('$from: ');
    }
    strBuf.write(playerError.toString());
    _log.log(logLevel, strBuf.toString());
  }
}

/// A [SoLoud.seek] with a fade whose sound is still fading out.
class _PendingSeek {
  _PendingSeek(this.time, this.fade);

  /// Where the sound goes. A seek that arrives meanwhile replaces it.
  Duration time;

  /// The fade back in.
  Duration fade;

  final completer = Completer<void>();
}
