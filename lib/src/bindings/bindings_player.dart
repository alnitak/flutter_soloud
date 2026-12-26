// ignore_for_file: avoid_positional_boolean_parameters

import 'dart:async';
import 'dart:typed_data';

import 'package:flutter_soloud/src/audio_visualization_data.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/helpers/playback_device.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:meta/meta.dart';

/// Callback set in `setBufferStream` for the `onBuffering` closure.
typedef OnBufferingCallbackTFunction =
    void Function(bool isBuffering, int handle, double time);

/// Callback set in `setBufferStream` for the `onMetadata` closure.
typedef OnMetadataCallbackTFunction = void Function(dynamic metadata);

/// A voice that ended: its handle and the position it ended at.
typedef VoiceEndedEvent = ({int handle, Duration position});

/// Callback set in `setPullBufferStream` for the `onAudioDuration` closure.
typedef OnAudioDurationCallbackTFunction = void Function(double duration);

/// Callback set in `setPullBufferStream` for the `onMoreDataIsNeeded` closure.
/// [offset] is the byte position in the original encoded stream.
typedef OnMoreDataIsNeededCallbackTFunction = void Function(int offset);

/// Picks the single native lifecycle callback of a custom audio source.
///
/// Native code has one lifecycle callback that receives both events (its
/// `aIsCreated` argument is 1 on creation and 0 on destruction), so the two
/// Dart-side addresses can only name the same function. Rejecting two
/// different ones beats silently never calling one of them.
@internal
int customSourceLifecycleAddress(int createdAddress, int destroyedAddress) {
  if (createdAddress != 0 &&
      destroyedAddress != 0 &&
      createdAddress != destroyedAddress) {
    throw ArgumentError(
      'onInstanceCreatedAddress and onInstanceDestroyedAddress must be the '
      'same lifecycle callback: it receives aIsCreated = 1 when a voice '
      'instance is created and 0 when it is destroyed.',
    );
  }
  return createdAddress != 0 ? createdAddress : destroyedAddress;
}

/// What a stopped mixer capture handed over, as its stream delivers it: in
/// pieces of [chunkBytes] when the capture emitted fixed-size chunks, so the
/// queued chunks keep their size and only the last piece can be shorter, and
/// otherwise in one piece.
@internal
List<Uint8List> splitStoppedMixerOutput(Uint8List bytes, int chunkBytes) {
  if (bytes.isEmpty) return const [];
  if (chunkBytes <= 0 || bytes.length <= chunkBytes) return [bytes];
  return [
    for (var start = 0; start < bytes.length; start += chunkBytes)
      bytes.sublist(
        start,
        start + chunkBytes < bytes.length ? start + chunkBytes : bytes.length,
      ),
  ];
}

/// Abstract class defining the interface for the platform-specific
/// implementations.
abstract class FlutterSoLoud {
  /// Controller to listen to voice ended events.
  late final StreamController<VoiceEndedEvent> voiceEndedEventController =
      StreamController.broadcast();

  /// Listener for voices ended.
  Stream<VoiceEndedEvent> get voiceEndedEvents =>
      voiceEndedEventController.stream;

  /// Controller to listen to file loaded events.
  /// Not used on the web.
  late final StreamController<Map<String, dynamic>> fileLoadedEventsController =
      StreamController.broadcast();

  /// Listener for file loaded.
  /// Not used on the web.
  Stream<Map<String, dynamic>> get fileLoadedEvents =>
      fileLoadedEventsController.stream;

  /// Controller to listen to voice ended events.
  /// Not used on the web.
  @experimental
  late final StreamController<PlayerStateNotification> stateChangedController =
      StreamController.broadcast();

  /// listener for voices ended.
  /// Not used on the web.
  @experimental
  Stream<PlayerStateNotification> get stateChangedEvents =>
      stateChangedController.stream;

  /// Used with FFI only to close NativeCallable callbacks after native code
  /// has unregistered them during teardown.
  @mustBeOverridden
  void disposeNativeCallables();

  /// Used with FFI only to make native forget every Dart callback pointer.
  @mustBeOverridden
  void clearDartCallbackRegistrations();

  /// Set Dart functions to call when an event occurs.
  ///
  /// On the web, only the `voiceEndedCallback` is supported. On the other
  /// platform there are also `fileLoadedCallback` and `stateChangedCallback`.
  @mustBeOverridden
  Future<void> setDartEventCallbacks();

  /// Check if the libopus and libogg are available at build time.
  @mustBeOverridden
  bool areXiphLibsAvailable();

  /// Controller that fires copied mixer output chunks.
  ///
  /// Platform implementations copy data out of the native circular buffer
  /// and advance the read position before emitting here. This provides a
  /// single, safe stream for `SoLoud.startMixerOutputStream`.
  late final StreamController<Uint8List> mixerOutputChunkController =
      StreamController.broadcast();

  /// Stream of copied mixer output chunks.
  Stream<Uint8List> get mixerOutputChunkEvents =>
      mixerOutputChunkController.stream;

  /// Register the mixer output callback so that this isolate's
  /// [mixerOutputChunkEvents] stream receives copied chunks.
  ///
  /// This is intended for non-main isolates that want to start capture after
  /// the engine has been initialized in the main isolate. It does not touch the
  /// voice-ended, file-loaded, or state-changed callbacks, which must remain
  /// owned by the main isolate. Implementations must be idempotent.
  @mustBeOverridden
  void registerMixerOutputCallback();

  /// Start capturing the master mixer output.
  ///
  /// [format] the desired output format.
  /// [sampleRate] the sample rate. Use -1 to follow the engine rate.
  /// [channels] the channel count. Use -1 to follow the engine channels.
  /// [bufferSizeBytes] total size of the circular capture buffer.
  /// [notificationThresholdBytes] bytes that must be available before
  /// [mixerOutputChunkEvents] fires. Used for compressed formats.
  /// [chunkPCMFrames] fixed number of PCM frames per emitted chunk.
  /// Used for PCM formats; -1 to disable.
  ///
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  PlayerErrors startMixerOutputCapture(
    MixerOutputFormat format,
    int sampleRate,
    int channels,
    int bufferSizeBytes,
    int notificationThresholdBytes,
    int chunkPCMFrames,
  );

  /// Stop capturing the master mixer output.
  ///
  /// Only one capture runs at a time, whichever isolate started it. With
  /// [onlyOwned] this stops only a capture this binding started and that is
  /// still the running one, so it cannot end another isolate's capture.
  @mustBeOverridden
  void stopMixerOutputCapture({bool onlyOwned = false});

  /// Hands over, once, what the last stop of a capture this binding started
  /// collected for that capture's stream, in order: the chunks notified but
  /// not delivered yet, then the tail that never reached the notification
  /// threshold or filled a chunk. Empty when there is nothing (left).
  ///
  /// A stop of a capture this binding did not start collects nothing and
  /// leaves what an earlier stop collected for the stream manager.
  @mustBeOverridden
  List<Uint8List> takeStoppedMixerOutput();

  /// Whether mixer output capture is currently active.
  @mustBeOverridden
  bool isMixerOutputCaptureRunning();

  /// Whether the running capture is the one this binding started.
  @mustBeOverridden
  bool isCurrentMixerOutputCapture();

  /// Total size of the native capture buffer in bytes.
  @mustBeOverridden
  int getMixerOutputBufferSize();

  /// Number of unread bytes currently available in the capture buffer.
  @mustBeOverridden
  int getMixerOutputAvailableBytes();

  /// Current read offset in the capture buffer.
  @mustBeOverridden
  int getMixerOutputReadOffset();

  /// Advance the read position by [bytes].
  @mustBeOverridden
  void advanceMixerOutputReadPosition(int bytes);

  /// Copy [length] bytes from the native capture buffer starting at [offset].
  @mustBeOverridden
  Uint8List copyMixerOutputBuffer(int offset, int length);

  /// Returns the current 44-byte WAV header for the active capture session.
  ///
  /// This is only meaningful when the capture format is
  /// [MixerOutputFormat.wav].
  /// The header's size fields reflect the PCM data emitted so far; callers
  /// should overwrite the first 44 bytes of the saved file with the returned
  /// header after stopping capture to ensure the WAV file is valid.
  @mustBeOverridden
  Uint8List getMixerOutputWavHeader();

  /// Initialize the player. Must be called before any other player functions.
  ///
  /// [deviceId] the device ID. -1 for default OS output device.
  /// [sampleRate] the sample rate. Usually is 22050, 44100 (CD quality)
  /// or 48000.
  /// [bufferSize] the audio buffer size. Usually is 2048, but can be also be
  /// lowered if less latency is needed.
  /// [channels] mono, stereo, quad, 5.1, 7.1.
  /// [devicePeriodFrames] small output device period used when
  /// [renderAheadFrames] enables the render-ahead ring; 0 = default (512).
  /// Ignored on web.
  /// [renderAheadFrames] depth of the engine-owned render-ahead ring in
  /// frames; 0 (the default) disables it and keeps direct-to-device mixing.
  /// Ignored on web.
  ///
  /// Returns [PlayerErrors.noError] if success.
  ///
  /// On web with the multi-threaded (AudioWorklet) WASM build this completes
  /// asynchronously: starting the worklet thread suspends the WASM call with
  /// ASYNCIFY, so the web implementation returns a [Future]. Native
  /// implementations return the result synchronously.
  ///
  /// The blocking native engine/device initialization runs off the UI thread so
  /// it does not freeze the app (#481); the future completes once the engine is
  /// initialized.
  @mustBeOverridden
  FutureOr<PlayerErrors> initEngine(
    int deviceId,
    int sampleRate,
    int bufferSize,
    Channels channels,
    bool lowLatency, {
    int devicePeriodFrames = 0,
    int renderAheadFrames = 0,
  });

  /// Android only: how SoLoud tags the AAudio stream, an
  /// `AndroidAAudioAttributes.value`: 1 media/music (default), 0 left unset so
  /// the app can manage AudioAttributes externally (e.g. via audio_session),
  /// 2 voice communication/speech. Only affects the native backends with
  /// low-latency disabled; call before [initEngine]. No effect on web.
  @mustBeOverridden
  void setAndroidAAudioAttributes(int attributes);

  /// Linux only: choose the audio backend ([LinuxAudioBackend.auto],
  /// [LinuxAudioBackend.alsa], [LinuxAudioBackend.pulseAudio], or
  /// [LinuxAudioBackend.jack]).
  /// When called before [initEngine], sets the backend for initialization.
  /// When called while the engine is running, dynamically switches the output
  /// device. No effect on other platforms.
  @mustBeOverridden
  FutureOr<PlayerErrors> setLinuxAudioBackend(LinuxAudioBackend backend);

  /// Set how long the audio output device keeps running while the engine is
  /// idle (no active voices) before it is automatically stopped, on every
  /// platform. A `null` [timeout] keeps the device running indefinitely while
  /// idle (the deferred idle-pause is suppressed, so the device keeps rendering
  /// silence and the app keeps its OS audio session alive) and starts it
  /// immediately if it was stopped. [Duration.zero] stops the device as soon as
  /// possible once idle. A positive [timeout] keeps it running for that long
  /// after going idle. Any play/unpause before the deadline cancels the pending
  /// stop. Defaults to 500 ms. Can be called any time. No effect on web (the
  /// device is always kept running there).
  @mustBeOverridden
  void setAudioDeviceIdleTimeout(Duration? timeout);

  /// Stop the audio output device without deinitializing the engine. By default
  /// this is a successful no-op while voices are active. Set [force] to stop
  /// the device during active playback without pausing or mutating voices.
  ///
  /// The blocking native device call runs off the UI thread so it does not
  /// freeze the app; the returned future completes once the conditional check
  /// and any resulting device stop have finished.
  @mustBeOverridden
  Future<PlayerErrors> stopAudioDevice({bool force = false});

  /// Restart the audio output device previously stopped by [stopAudioDevice],
  /// so existing voices and loaded sounds keep operating. Idempotent: a no-op
  /// if the device is already started.
  ///
  /// The blocking native device call runs off the UI thread so it does not
  /// freeze the app; the returned future completes once the device is running.
  @mustBeOverridden
  Future<PlayerErrors> startAudioDevice();

  /// Get the current state of the audio output device. Returns
  /// [AudioDeviceState.uninitialized] if the engine is not initialized.
  @mustBeOverridden
  AudioDeviceState getAudioDeviceState();

  /// Change the playback device.
  ///
  /// [deviceId] the device ID. -1 for default OS output device.
  ///
  /// On web with the multi-threaded (AudioWorklet) WASM build this completes
  /// asynchronously (see [initEngine]); native implementations return the
  /// result synchronously.
  @mustBeOverridden
  FutureOr<PlayerErrors> changeDevice(int deviceId);

  /// List available playback devices.
  List<PlaybackDevice> listPlaybackDevices();

  /// The sample rate, in Hz, the playback device [deviceId] works at now, or
  /// 0 when it is not known. -1 is the default OS output device.
  ///
  /// Reading the rate can open the device, which on Android takes more than
  /// 100 ms, so native implementations run the call off the UI isolate. On
  /// the web it waits for the engine operations in flight (see [initEngine]).
  @mustBeOverridden
  Future<int> getPlaybackDeviceSampleRate(int deviceId);

  /// Must be called when the player is no more needed or when closing the app.
  @mustBeOverridden
  void deinit();

  /// Dispose the native engine without blocking the calling isolate.
  @mustBeOverridden
  Future<void> deinitAsync();

  /// Prepare native init state before dispatching an asynchronous init.
  ///
  /// On platforms with a FlutterEngine lifecycle this also claims the
  /// process-global native engine for the FlutterEngine that owns this isolate.
  /// The claim is taken here, before the initialization is dispatched, rather
  /// than when callbacks register: opening the audio device can take seconds,
  /// and an engine destroyed during that window still has to be able to tear
  /// down what it just built.
  ///
  /// Synchronous everywhere except iOS: see [usesAsyncEnginePrepare].
  @mustBeOverridden
  void prepareEngineInit();

  /// Whether this platform must claim the engine through
  /// [prepareEngineInitAsync] instead of [prepareEngineInit].
  ///
  /// True only on iOS, where the plugin that observes FlutterEngine destruction
  /// has to be the one that takes the claim — it cannot discover the engine id
  /// by itself — which means a round trip to the platform thread. Everywhere
  /// else the claim is taken synchronously, with no suspension point between
  /// deciding to initialize and owning the engine.
  @mustBeOverridden
  bool get usesAsyncEnginePrepare;

  /// Claim the engine by way of the platform, for [usesAsyncEnginePrepare].
  ///
  /// Throws `SoLoudInitializationStoppedByDeinitException` when the claim was
  /// refused — most often because a `deinit()` ran while this was in flight and
  /// superseded it. Falls back to the synchronous claim, without throwing, when
  /// the platform channel was definitively unusable.
  @mustBeOverridden
  Future<void> prepareEngineInitAsync();

  /// Publish a native shutdown request before dispatching asynchronous dispose.
  @mustBeOverridden
  void requestEngineShutdown();

  /// Gets the state of player
  ///
  /// Return true if initilized
  @mustBeOverridden
  bool isInited();

  /// Load a new sound to be played once or multiple times later.
  /// This is not supported on the web, use [loadMem] instead.
  ///
  /// After loading the file, the "_fileLoadedCallback" will call the
  /// Dart function defined with "_setDartEventCallback" which gives back
  /// the error and the new hash.
  ///
  /// [completeFileName] the complete file path.
  /// [LoadMode] if `LoadMode.memory`, Soloud::wav will be used which loads
  /// all audio data into memory. Used to prevent gaps or lags
  /// when seeking/starting a sound (less CPU, more memory allocated).
  /// If `LoadMode.disk` is used, the audio data is loaded
  /// from the given file when needed (more CPU, less memory allocated).
  /// See the [seek] note problem when using [LoadMode] = `LoadMode.disk`.
  /// `soundHash` return hash of the sound.
  @mustBeOverridden
  void loadFile(String completeFileName, LoadMode mode, int counter);

  /// Load a new sound stored into [buffer] as file bytes to be played once
  /// or multiple times later.
  /// This is used on the web instead of [loadFile] because the browsers are
  /// not allowed to read files directly, but it works also on the other
  /// platforms.
  ///
  /// [uniqueName] the unique name of the sound. Used only to have the
  /// [SoundHash].
  /// [buffer] the audio data. These contains the audio file bytes.
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) loadMem(
    String uniqueName,
    Uint8List buffer,
    LoadMode mode,
  );

  /// Load two audio files stored into [bufferLeft] and [bufferRight] as
  /// file bytes, convert them to mono if needed, resample to the engine's
  /// sample rate, and join them into a single stereo sound (left and right
  /// channels).
  ///
  /// [uniqueName] the unique name of the sound. Used only to have the
  /// [SoundHash].
  /// [bufferLeft] the audio data for the left channel.
  /// [bufferRight] the audio data for the right channel.
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) joinTwoSources(
    String uniqueName,
    Uint8List bufferLeft,
    Uint8List bufferRight,
  );

  /// Set up an audio stream.
  ///
  /// [maxBufferSize] the max buffer size in bytes.
  /// [bufferingType] enum to choose how the buffering will work while playing
  /// [bufferingTimeNeeds] the buffering time needed in seconds. If a handle
  /// reaches the current buffer length, it will start to buffer pausing it and
  /// waiting until the buffer will have enough data to cover this time.
  /// [sampleRate], [channels], [format] must be set in the case the
  /// audio data is PCM format.
  /// [format]: 0 = f32le, 1 = s8, 2 = s16le, 3 = s32le, 4 = Opus
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) setBufferStream(
    int maxBufferSize,
    BufferingType bufferingType,
    double bufferingTimeNeeds,
    int sampleRate,
    int channels,
    int format,
    OnBufferingCallbackTFunction? onBuffering,
    OnMetadataCallbackTFunction? onMetadata,
  );

  /// Reset the buffer of the audio stream.
  /// [soundHash] the hash of the stream sound.
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  PlayerErrors resetBufferStream(SoundHash soundHash);

  /// Decodes in-memory audio data using browser Web Audio API on the web.
  /// Returns null on non-web platforms or when decoding fails.
  @mustBeOverridden
  Future<({int sampleRate, int channels, Float32List samples})?>
  decodeAudioDataWeb(Uint8List bytes);

  /// Get the current stream time consumed in seconds of this sound of
  /// type `BufferingType.RELEASED` with hash [soundHash].
  @mustBeOverridden
  ({PlayerErrors error, double value}) getStreamTimeConsumed(
    SoundHash soundHash,
  );

  /// Set the icy metadata integer value. Must be set once before calling
  /// the first time [addAudioDataStream] to be able to get MP3 and Flac
  /// metadata of a stream.
  ///
  /// [soundHash] the hash of the stream sound.
  /// [icyMetaInt] the icy metadata integer value (16000 is a common value).
  /// There is no default: nothing is stripped until a value > 0 is set.
  @mustBeOverridden
  PlayerErrors setBufferIcyMetaInt(SoundHash soundHash, int icyMetaInt);

  /// Add a chunk of audio data to the buffer stream.
  ///
  /// [hash] the hash of the sound.
  /// [audioChunk] the audio data to add.
  @mustBeOverridden
  PlayerErrors addAudioDataStream(int hash, Uint8List audioChunk);

  /// Set the end of the data stream.
  /// [soundHash] the hash of the stream sound.
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  PlayerErrors setDataIsEnded(SoundHash soundHash);

  /// Get the current buffer size in bytes of this sound with hash [soundHash].
  /// [soundHash] the hash of the stream sound.
  @mustBeOverridden
  ({PlayerErrors error, int sizeInBytes}) getBufferSize(SoundHash soundHash);

  /// Set up a pull-based audio stream.
  ///
  /// [bufferSizeBytes] the decoded circular buffer size in bytes.
  /// [bufferTriggerPosition] normalized fraction in `[0.0, 1.0]` that controls
  /// when [onMoreDataIsNeeded] is fired.
  /// [sampleRate] the sample rate of the decoded audio.
  /// [channels] the number of channels.
  /// [format] the audio format (PCM variants or AUTO).
  /// [audioSizeBytes] total encoded or PCM file size in bytes.
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) setPullBufferStream(
    int bufferSizeBytes,
    double bufferTriggerPosition,
    int sampleRate,
    int channels,
    int format,
    int audioSizeBytes,
    OnBufferingCallbackTFunction? onBuffering,
    OnMetadataCallbackTFunction? onMetadata,
    OnMoreDataIsNeededCallbackTFunction? onMoreDataIsNeeded,
    OnAudioDurationCallbackTFunction? onAudioDuration,
  );

  /// Reset the pull buffer stream.
  /// [soundHash] the hash of the stream sound.
  @mustBeOverridden
  PlayerErrors resetPullBufferStream(SoundHash soundHash);

  /// Add a chunk of audio data to the pull buffer stream.
  ///
  /// [hash] the hash of the sound.
  /// [audioChunk] the audio data to add.
  /// [offset] the byte offset of this chunk in the original stream, 0
  /// included, or null for the next sequential chunk wherever the feed
  /// stands (UINT64_MAX in C).
  ///
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  PlayerErrors addPullBufferDataStream(
    int hash,
    Uint8List audioChunk, {
    int? offset,
  });

  /// Get the decoded time range of the pull buffer stream.
  ///
  /// [hash] the hash of the sound.
  /// Returns a record with the player error and the decoded buffer start/end
  /// positions in seconds.
  @mustBeOverridden
  ({PlayerErrors error, double startTime, double endTime})
  getPullBufferTimeRange(int hash);

  /// Load a new waveform to be played once or multiple times later.
  ///
  /// [waveform]
  /// [superWave]
  /// [scale]
  /// [detune]
  /// `soundHash` return hash of the sound.
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) loadWaveform(
    WaveForm waveform,
    bool superWave,
    double scale,
    double detune,
  );

  /// Set the scale of an already loaded waveform identified by [hash].
  ///
  /// [hash] the unique sound hash of a waveform sound.
  /// [newScale] the new scale of the wave.
  @mustBeOverridden
  void setWaveformScale(SoundHash hash, double newScale);

  /// Set the detune of an already loaded waveform identified by [hash].
  ///
  /// [hash] the unique sound hash of a waveform sound.
  /// [newDetune] the new detune of the wave.
  @mustBeOverridden
  void setWaveformDetune(SoundHash hash, double newDetune);

  /// Set a new frequency of an already loaded waveform identified by [hash].
  ///
  /// [hash] the unique sound hash of a waveform sound.
  /// [newFreq] the new frequence of the wave.
  @mustBeOverridden
  void setWaveformFreq(SoundHash hash, double newFreq);

  /// Set a new frequence of an already loaded waveform identified by [hash].
  ///
  /// [hash] the unique sound hash of a waveform sound.
  /// [superwave] 1 if using the super wave.
  @mustBeOverridden
  void setWaveformSuperWave(SoundHash hash, int superwave);

  /// Set a new wave form of an already loaded waveform identified by [hash].
  ///
  /// [hash] the unique sound hash of a waveform sound.
  /// [newWaveform] the new kind of [WaveForm] to be used.
  @mustBeOverridden
  void setWaveform(SoundHash hash, WaveForm newWaveform);

  /// Speech the text given.
  ///
  /// [textToSpeech] the text to be spoken.
  /// Returns [PlayerErrors.noError] if success and handle sound identifier.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle handle}) speechText(String textToSpeech);

  /// Switch pause state of an already loaded sound identified by [handle].
  ///
  /// [handle] the sound handle.
  /// Returns [PlayerErrors.noError] if success,
  /// [PlayerErrors.backendNotInited] if the engine is not initialized,
  /// [PlayerErrors.soundHandleNotFound] if [handle] is not valid.
  /// Unpausing posts an asynchronous device start, so this never reports
  /// [PlayerErrors.audioDeviceFailedToStart].
  @mustBeOverridden
  PlayerErrors pauseSwitch(SoundHandle handle);

  /// Pause or unpause already loaded sound identified by [handle].
  ///
  /// [handle] the sound handle.
  /// [pause] the new state.
  /// [fade] if greater than zero, a voice that is being heard fades to
  /// silence over this time before it is paused, and a paused one fades in
  /// from silence when it resumes. A voice that is not heard, and every
  /// voice while the audio device is not running, is paused at once.
  /// Returns [PlayerErrors.noError] if success,
  /// [PlayerErrors.backendNotInited] if the engine is not initialized,
  /// [PlayerErrors.invalidParameter] if [fade] is negative,
  /// [PlayerErrors.soundHandleNotFound] if [handle] is not valid.
  /// Unpausing posts an asynchronous device start, so this never reports
  /// [PlayerErrors.audioDeviceFailedToStart].
  @mustBeOverridden
  PlayerErrors setPause(
    SoundHandle handle,
    int pause, {
    Duration fade = Duration.zero,
  });

  /// Gets the pause state.
  ///
  /// [handle] the sound handle.
  /// Return true if paused.
  @mustBeOverridden
  bool getPause(SoundHandle handle);

  /// Set a sound's relative play speed.
  /// A negative speed plays the sound backwards from where it is, at that
  /// speed. A speed slower than 0.05 in either direction is raised to 0.05,
  /// and 0 is 0.05 in the direction the sound has.
  /// Change the relative play speed of a sample. This changes the effective
  /// sample rate while leaving the base sample rate alone.
  ///
  /// Note that playing a sound at a higher sample rate will require SoLoud
  /// to request more samples from the sound source, which will require more
  /// memory and more processing power. Playing at a slower sample
  /// rate is cheaper.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [speed] the new speed.
  /// Returns [PlayerErrors.noError], [PlayerErrors.backendNotInited],
  /// [PlayerErrors.soundHandleNotFound], [PlayerErrors.invalidParameter] for
  /// a speed that is not finite or [PlayerErrors.notImplemented], with the
  /// sound left as it is, for a negative speed on a sound that cannot play
  /// backwards: its audio is not held decoded in memory, it repeats or it
  /// keeps its pitch.
  @mustBeOverridden
  PlayerErrors setRelativePlaySpeed(SoundHandle handle, double speed);

  /// Plays a sound backwards, or forwards again, from where it is and at the
  /// speed it has. Returns the errors of [setRelativePlaySpeed].
  @mustBeOverridden
  PlayerErrors setReverse(SoundHandle handle, bool reverse);

  /// Puts a finger on a sound, as on a record that plays: it stops, and then
  /// goes where [scratchTo] says until [scratchEnd]. The `position` returned,
  /// in seconds, is where the finger stops it: the positions of [scratchTo]
  /// count from there.
  ///
  /// The errors are [PlayerErrors.backendNotInited],
  /// [PlayerErrors.soundHandleNotFound], [PlayerErrors.outOfMemory] and
  /// [PlayerErrors.notImplemented], with the sound left as it is, for one that
  /// cannot play backwards (see [setRelativePlaySpeed]).
  @mustBeOverridden
  ({PlayerErrors error, double position}) scratchBegin(SoundHandle handle);

  /// Says that the finger on a sound was at [position], in seconds of the
  /// sound, at [timeStamp], in seconds of a clock that all the calls share.
  @mustBeOverridden
  PlayerErrors scratchTo(SoundHandle handle, double position, double timeStamp);

  /// Takes the finger off a sound, which takes [inertia] seconds to change its
  /// speed by 1 on its way back to its own.
  @mustBeOverridden
  PlayerErrors scratchEnd(SoundHandle handle, double inertia);

  /// Return the current play speed: negative when the sound plays backwards.
  ///
  /// [handle] the sound handle.
  @mustBeOverridden
  double getRelativePlaySpeed(SoundHandle handle);

  /// Gets the approximate volume for output per output
  /// channel (i.e, per speaker): the peak of the channel over the latest
  /// window analyzed by the visualization, which must be enabled.
  ///
  /// [channel] the channel.
  /// Return zero for invalid parameters.
  @mustBeOverridden
  double getApproximateVolume(int channel);

  /// Play already loaded sound identified by [soundHash].
  ///
  /// [soundHash] the unique sound hash of a sound.
  /// [volume] 1.0 full volume.
  /// [pan] 0.0 centered.
  /// [paused] false not paused.
  /// [looping] whether to start the sound in looping state.
  /// [loopingStartAt] If looping is enabled, the loop point is, by default,
  /// the start of the stream. The loop start point can be set with this
  /// parameter. [loopingEndAt] optionally sets the exclusive end of the loop;
  /// when it is `null`, the stream's natural end is used.
  /// [fadeIn] if greater than zero, the sound goes from silence to its
  /// volume over that time, counted from its first sample.
  /// Return the error if any and a new `newHandle` of this sound.
  /// [preservePitch] if given, the voice keeps its pitch when its speed
  /// changes, from its first sample, with that algorithm (see
  /// [setPreservePitch]). `preservesPitch` in the result says whether it
  /// does: false where [setPreservePitch] has no effect, which is not an
  /// error. The error is [PlayerErrors.outOfMemory], with no voice, when the
  /// time stretch cannot be allocated.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch}) play(
    SoundHash soundHash, {
    int busId = 0,
    double volume = 1,
    double pan = 0,
    bool paused = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    double scale = 1,
    Duration fadeIn = Duration.zero,
    PreservePitchMode? preservePitch,
  });

  /// Variant of [play] that takes an additional parameter, the time offset
  /// for the sound.
  ///
  /// While the vanilla [play] tries to play sounds as soon as possible,
  /// [playClocked] will delay the start of sounds so that rapidly launched
  /// sounds don't all get clumped to the start of the next outgoing sound
  /// buffer.
  ///
  /// [soundHash] the unique sound hash of a sound.
  /// [soundTime] your app's "physics time". The engine will use that time
  /// (as well as the time previously used) to calculate the delay between
  /// two sound effects.
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [volume] 1.0 full volume.
  /// [pan] 0.0 centered.
  /// [scale] relative playback speed multiplier (1.0 = normal speed).
  /// [looping] whether the sound should loop when reaching the end.
  /// [loopingStartAt] time to seek to when looping.
  /// [repeatEvery] if given, the voice starts the sound again every that
  /// long, without cutting the passes that still sound, until it is stopped;
  /// the looping parameters are then ignored. The error is
  /// [PlayerErrors.notImplemented] for a sound that is not held in memory
  /// and [PlayerErrors.invalidParameter] for a period the sound cannot keep.
  /// Return the error if any and a new `newHandle` of this sound.
  /// [preservePitch] if given, the voice keeps its pitch when its speed
  /// changes, from its first sample, with that algorithm (see
  /// [setPreservePitch]). `preservesPitch` in the result says whether it
  /// does: false where [setPreservePitch] has no effect, which is not an
  /// error. The error is [PlayerErrors.outOfMemory], with no voice, when the
  /// time stretch cannot be allocated.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch})
  playClocked(
    SoundHash soundHash,
    Duration soundTime, {
    int busId = 0,
    double volume = 1,
    double pan = 0,
    double scale = 1,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  });

  /// Set the number of samples to delay before starting to play a sound.
  ///
  /// This is used internally by [playClocked]. In the unlikely event that
  /// you may want to use it manually, it's available here. Note that calling
  /// this on a "live" voice will cause silence to be inserted at the start
  /// of the next audio buffer.
  ///
  /// [handle] the sound handle.
  /// [samples] the number of samples to delay the sound with.
  @mustBeOverridden
  void setDelaySamples(SoundHandle handle, int samples);

  /// Get the current stream time of a voice.
  ///
  /// [handle] the sound handle.
  /// Returns the stream time. [Duration.zero] if [handle] is invalid.
  @mustBeOverridden
  Duration getStreamTime(SoundHandle handle);

  /// Reset the clock used by [playClocked] and [play3dClocked] to the state
  /// as if they were never called.
  ///
  /// The next clocked play will anchor the caller's "physics time" to the
  /// audio clock again (leading by two output buffers).
  @mustBeOverridden
  void resetStreamTime();

  /// Get the engine's global stream time.
  ///
  /// This is the clock the mixer advances at the start of every output
  /// buffer and the time base used by [playScheduled], [stopScheduled] and
  /// [fadeScheduled]. It only advances while the audio device is mixing.
  ///
  /// Returns the engine time.
  @mustBeOverridden
  Duration getEngineTime();

  /// Get the engine time of the sample currently reaching the output device:
  /// the mix clock (see [getEngineTime]) minus the render-ahead ring depth.
  ///
  /// Equals [getEngineTime] when the render-ahead ring is disabled (the
  /// default) and on web.
  @mustBeOverridden
  Duration getPlayheadTime();

  /// Estimated output latency: render-ahead ring depth plus one device
  /// period. [Duration.zero] when the render-ahead ring is disabled (the
  /// default) and on web.
  @mustBeOverridden
  Duration getOutputLatency();

  /// Estimated hardware output latency: the delay between audio leaving
  /// the engine and reaching the physical audio output (DAC, OS buffers,
  /// audio route). [Duration.zero] when not supported or during warm-up.
  @mustBeOverridden
  Duration getHardwareOutputLatency();

  /// Whether the render-ahead ring (the retroactive re-mix prerequisite) is
  /// active. Enabled at init time via [initEngine]'s `renderAheadFrames`.
  /// Always false on web.
  @mustBeOverridden
  bool isRenderAheadEnabled();

  /// Start playing a sound at an absolute engine time (see [getEngineTime]),
  /// with sample accuracy.
  ///
  /// Unlike [playClocked] there is no anchor and no re-anchor guard, so
  /// sounds can be scheduled arbitrarily far in the future. A time in the
  /// past plays as soon as possible.
  ///
  /// [soundHash] the unique sound hash of a sound.
  /// [atTime] the absolute engine time at which the sound should start.
  /// [duration] if greater than zero, the sound is automatically stopped
  /// at [atTime] + [duration].
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [volume] 1.0 full volume.
  /// [pan] 0.0 centered.
  /// [scale] relative playback speed multiplier (1.0 = normal speed).
  /// [looping] whether the sound should loop when reaching the end.
  /// [loopingStartAt] time to seek to when looping.
  /// [repeatEvery] if given, the voice starts the sound again every that
  /// long, without cutting the passes that still sound, until it is stopped;
  /// the looping parameters are then ignored. The error is
  /// [PlayerErrors.notImplemented] for a sound that is not held in memory
  /// and [PlayerErrors.invalidParameter] for a period the sound cannot keep.
  /// Return the error if any and a new `newHandle` of this sound.
  /// [preservePitch] if given, the voice keeps its pitch when its speed
  /// changes, from its first sample, with that algorithm (see
  /// [setPreservePitch]). `preservesPitch` in the result says whether it
  /// does: false where [setPreservePitch] has no effect, which is not an
  /// error. The error is [PlayerErrors.outOfMemory], with no voice, when the
  /// time stretch cannot be allocated.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch})
  playScheduled(
    SoundHash soundHash,
    Duration atTime, {
    Duration duration = Duration.zero,
    int busId = 0,
    double volume = 1,
    double pan = 0,
    double scale = 1,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  });

  /// Stop a sound at an absolute engine time (see [getEngineTime]).
  ///
  /// A time in the past stops the sound immediately.
  ///
  /// [handle] the sound handle.
  /// [atTime] the absolute engine time at which the sound should stop.
  /// [fadeOut] if greater than zero, the sound fades to silence over that
  /// time before the stop: the fade ends at [atTime].
  @mustBeOverridden
  void stopScheduled(
    SoundHandle handle,
    Duration atTime, {
    Duration fadeOut = Duration.zero,
  });

  /// Make a repeating voice (started with `repeatEvery`) start no further
  /// pass: the passes that sound play to their end, and the voice ends with
  /// the last of them. A voice that does not repeat is left alone.
  ///
  /// [handle] the sound handle.
  @mustBeOverridden
  void stopRepeating(SoundHandle handle);

  /// Fade the volume of a sound starting at an absolute engine time
  /// (see [getEngineTime]).
  ///
  /// The fade goes from the volume the sound has at call time to [to] over
  /// [time]. If [thenStop] is true, the sound is stopped when the fade
  /// ends (at [atTime] + [time]).
  ///
  /// [handle] the sound handle.
  /// [atTime] the absolute engine time at which the fade should start.
  /// A time in the past starts the fade immediately.
  /// [to] the ending volume of the fade.
  /// [time] the duration of the fade.
  /// [thenStop] whether to stop the sound when the fade ends.
  @mustBeOverridden
  void fadeScheduled(
    SoundHandle handle,
    Duration atTime,
    double to,
    Duration time, {
    bool thenStop = false,
  });

  /// Stop already loaded sound identified by [handle] and clear it.
  ///
  /// [handle] the sound handle.
  /// [fadeOut] if greater than zero, the voices that are being heard fade to
  /// silence over this time and stop at the end of the fade, instead of
  /// being cut. A voice that is not heard (paused, under a paused bus, not
  /// started yet, silent) stops at once, and so does every voice while the
  /// audio device is not running.
  /// Returns [PlayerErrors.noError] if success,
  /// [PlayerErrors.backendNotInited] if the engine is not initialized,
  /// [PlayerErrors.invalidParameter] if [fadeOut] is negative,
  /// [PlayerErrors.soundHandleNotFound] if [handle] is not valid (for
  /// example the voice has already ended).
  @mustBeOverridden
  PlayerErrors stop(SoundHandle handle, {Duration fadeOut = Duration.zero});

  /// Stop all playing voices without disposing the loaded sounds.
  ///
  /// Every stopped voice emits a voice-ended event, like calling [stop]
  /// on each playing handle.
  ///
  /// With [fadeOut] greater than zero the voices that are being heard fade
  /// to silence over that time and stop at the end of the fade, as with
  /// [stop].
  @mustBeOverridden
  void stopAll({Duration fadeOut = Duration.zero});

  /// Stop all voices playing the already loaded sound identified by
  /// [soundHash] without disposing the sound.
  ///
  /// Every stopped voice emits a voice-ended event, like calling [stop]
  /// on each of the sound's handles.
  ///
  /// With [fadeOut] greater than zero the voices that are being heard fade
  /// to silence over that time and stop at the end of the fade, as with
  /// [stop].
  @mustBeOverridden
  void stopAudioSource(SoundHash soundHash, {Duration fadeOut = Duration.zero});

  /// Stop all handles of the already loaded sound identified
  /// by [soundHash] and dispose it.
  ///
  /// [soundHash] the unique sound hash of a sound.
  @mustBeOverridden
  void disposeSound(SoundHash soundHash);

  /// Dispose all sounds already loaded.
  @mustBeOverridden
  void disposeAllSound();

  /// Query whether a sound is set to loop.
  ///
  /// [handle] the sound handle.
  /// Returns true if flagged for looping.
  @mustBeOverridden
  bool getLooping(SoundHandle handle);

  /// This function can be used to set a sample to play on repeat,
  /// instead of just playing it once.
  ///
  /// [handle] the sound handle.
  /// [enable] enable or not the looping.
  @mustBeOverridden
  void setLooping(SoundHandle handle, bool enable);

  /// Get sound loop point value.
  ///
  /// [handle] the sound handle.
  /// Returns the duration.
  @mustBeOverridden
  Duration getLoopPoint(SoundHandle handle);

  /// Set sound loop point value.
  ///
  /// [handle] the sound handle.
  /// [timestamp] the time in which the loop will restart.
  /// The requested value is visible immediately and takes effect on playback
  /// at the next 512-frame source refill.
  @mustBeOverridden
  void setLoopPoint(SoundHandle handle, Duration timestamp);

  /// Get the exclusive end point of the sound's looping region.
  ///
  /// Returns `null` when the stream's natural end is used.
  @mustBeOverridden
  Duration? getLoopEndPoint(SoundHandle handle);

  /// Set the exclusive end point of the sound's looping region.
  ///
  /// Set [timestamp] to `null` to use the stream's natural end.
  /// The requested value is visible immediately and takes effect on playback
  /// at the next 512-frame source refill.
  @mustBeOverridden
  void setLoopEndPoint(SoundHandle handle, Duration? timestamp);

  /// Get how long the sound fades at the wrap of its loop region.
  @mustBeOverridden
  Duration getLoopFadeTime(SoundHandle handle);

  /// Set how long the sound fades out before the end of its loop region and
  /// in after it wraps to the loop point, [Duration.zero] for a
  /// sample-exact wrap.
  @mustBeOverridden
  void setLoopFadeTime(SoundHandle handle, Duration time);

  /// Enable or disable audio visualization.
  ///
  /// [enabled] whether visualization is enabled.
  /// [windowSize] power of two window size from 128 to 8192 (default 256).
  /// [kind] whether to compute wave, FFT, or both.
  /// [channel] channel selection: [VisualizationChannel.merged] (-1, default),
  /// [VisualizationChannel.all] (-2), or a specific 0-based channel index.
  @mustBeOverridden
  PlayerErrors setVisualizationEnabled(
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  });

  /// Get visualization state.
  ///
  /// Return true if enabled.
  @mustBeOverridden
  bool getVisualizationEnabled();

  /// Smooth FFT data, of the engine output and of every bus.
  ///
  /// [smooth] is the factor for a bin that falls and [attack] the factor
  /// for a bin that rises, both in the [0.0 ~ 1.0] range.
  @mustBeOverridden
  void setFftSmoothing(double smooth, double attack);

  /// Sets the decibel range for FFT magnitude normalization, of the engine
  /// output and of every bus.
  @mustBeOverridden
  void setFftDecibelRange(double minDecibels, double maxDecibels);

  /// Sets the callback receiving audio visualization data packets from native.
  ///
  /// `sourceId` is 0 for the engine output, otherwise the id of the mixing
  /// bus the packet belongs to.
  @mustBeOverridden
  void setVisualizationCallback(
    void Function(int sourceId, AudioVisualizationData data)? callback,
  );

  /// Get the sound length.
  ///
  /// [soundHash] the sound hash.
  /// Returns sound length.
  @mustBeOverridden
  Duration getLength(SoundHash soundHash);

  /// Seek playing to [time] position.
  ///
  /// [time] the time position to seek to.
  /// [handle] the sound handle.
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  int seek(SoundHandle handle, Duration time);

  /// The first half of a seek with a fade: the voices of [handle] that are
  /// being heard fade to silence over [fade] and play on there, so that the
  /// [seek] that follows cuts nothing that is heard. The caller waits until
  /// [getFadeOutTimeLeft] is zero, calls [seek] and then [seekFadeIn].
  ///
  /// With [fade] zero, or while the audio device is not running, nothing
  /// fades; the checks are made all the same.
  /// Returns what [seek] would return for [handle] before seeking it.
  @mustBeOverridden
  PlayerErrors seekFadeOut(SoundHandle handle, Duration fade);

  /// The audio still to be mixed before the voices of [handle] that are
  /// fading to silence, for a seek ([seekFadeOut]) or for a pause with a
  /// fade ([setPause]), are silent. Zero when none is.
  @mustBeOverridden
  Duration getFadeOutTimeLeft(SoundHandle handle);

  /// The second half of a seek with a fade: the voices of [handle] that
  /// [seekFadeOut] silenced go back to full gain over [fade]. A paused voice
  /// starts from silence when it resumes.
  /// Returns [PlayerErrors.noError] if success,
  /// [PlayerErrors.backendNotInited] if the engine is not initialized.
  @mustBeOverridden
  PlayerErrors seekFadeIn(SoundHandle handle, Duration fade);

  /// Get current sound position..
  ///
  /// [handle] the sound handle.
  /// Returns time position.
  @mustBeOverridden
  Duration getPosition(SoundHandle handle);

  /// Get current Global volume.
  ///
  /// Returns the volume.
  @mustBeOverridden
  double getGlobalVolume();

  /// Set current Global volume.
  ///
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  int setGlobalVolume(double volume);

  /// Get current [handle] volume.
  ///
  /// Returns the volume.
  @mustBeOverridden
  double getVolume(SoundHandle handle);

  /// Set current [handle] volume.
  ///
  /// Returns [PlayerErrors.noError] if success.
  @mustBeOverridden
  int setVolume(SoundHandle handle, double volume);

  /// Get a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// Returns the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  @mustBeOverridden
  double getPan(SoundHandle handle);

  /// Set a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// [pan] the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  @mustBeOverridden
  void setPan(SoundHandle handle, double pan);

  /// Set the left/right volumes directly.
  /// Note that this does not affect the value returned by getPan.
  ///
  /// [handle] the sound handle.
  /// [panLeft] value for the left pan.
  /// [panRight] value for the right pan.
  @mustBeOverridden
  void setPanAbsolute(SoundHandle handle, double panLeft, double panRight);

  /// Check if the [handle] is still valid.
  ///
  /// [handle] handle to check.
  /// Return true if it still exists.
  @mustBeOverridden
  bool getIsValidVoiceHandle(SoundHandle handle);

  /// Returns the number of concurrent sounds that are playing at the moment.
  @mustBeOverridden
  int getActiveVoiceCount();

  /// Returns the number of concurrent sounds that are playing a
  /// specific audio source.
  @mustBeOverridden
  int countAudioSource(SoundHash soundHash);

  /// Returns the number of voices the application has told SoLoud to play.
  @mustBeOverridden
  int getVoiceCount();

  /// Get a sound's protection state.
  @mustBeOverridden
  bool getProtectVoice(SoundHandle handle);

  /// Makes the speed of the voice keep its pitch ([preserve] true), with
  /// the algorithm of [mode], or change it as by default.
  ///
  /// Returns [PlayerErrors.noError], [PlayerErrors.backendNotInited],
  /// [PlayerErrors.soundHandleNotFound], [PlayerErrors.notImplemented] for a
  /// voice it has no effect on (a bus, a realtime stream, a sample rate
  /// below 8 kHz or above 192 kHz) or [PlayerErrors.outOfMemory].
  @mustBeOverridden
  PlayerErrors setPreservePitch(
    SoundHandle handle,
    bool preserve,
    PreservePitchMode mode,
  );

  /// Whether the speed of the voice keeps its pitch. False for a handle that
  /// is not valid.
  @mustBeOverridden
  bool getPreservePitch(SoundHandle handle);

  /// Set the inaudible behavior of a live sound. By default,
  /// if a sound is inaudible, it's paused, and will resume when it
  /// becomes audible again. With this function you can tell SoLoud
  /// to either kill the sound if it becomes inaudible, or to keep
  /// ticking the sound even if it's inaudible.
  ///
  /// [handle] handle to check.
  /// [mustTick] whether to keep ticking or not when the sound becomes
  /// inaudible.
  /// [kill] whether to kill the sound or not when the sound becomes inaudible.
  @mustBeOverridden
  void setInaudibleBehavior(SoundHandle handle, bool mustTick, bool kill);

  /// Set a sound's protection state.
  ///
  /// Normally, if you try to play more sounds than there are voices,
  /// SoLoud will kill off the oldest playing sound to make room.
  /// This will most likely be your background music. This can be worked
  /// around by protecting the sound.
  /// If all voices are protected, the result will be undefined.
  ///
  /// [handle] handle to check.
  /// [protect] whether to protect or not.
  @mustBeOverridden
  void setProtectVoice(SoundHandle handle, bool protect);

  /// Get the current maximum active voice count.
  @mustBeOverridden
  int getMaxActiveVoiceCount();

  /// Set the current maximum active voice count.
  /// If voice count is higher than the maximum active voice count,
  /// SoLoud will pick the ones with the highest volume to actually play.
  /// [maxVoiceCount] the max concurrent sounds that can be played.
  ///
  /// NOTE: The number of concurrent voices is limited, as having unlimited
  /// voices would cause performance issues, as well as lead to unnecessary
  /// clipping. The default number of concurrent voices is 16, but this can be
  /// adjusted at runtime. The hard maximum number is 4095, but if more are
  /// required, SoLoud can be modified to support more. But seriously, if you
  /// need more than 4095 sounds at once, you're probably going to make
  /// some serious changes in any case.
  @mustBeOverridden
  void setMaxActiveVoiceCount(int maxVoiceCount);

  /////////////////////////////////////////
  /// voice groups
  /////////////////////////////////////////

  /// Used to create a new voice group. Returns 0 if not successful.
  SoundHandle createVoiceGroup();

  /// Deallocates the voice group. Does not stop the voices attached to the
  /// voice group.
  ///
  /// [handle] the group handle to destroy.
  void destroyVoiceGroup(SoundHandle handle);

  /// Adds voice handle to the voice group. The voice handles can still be
  /// used separate from the group.
  /// [voiceGroupHandle] the group handle to add the new [voiceHandles].
  /// [voiceHandles] voice handles list to add to the [voiceGroupHandle].
  void addVoicesToGroup(
    SoundHandle voiceGroupHandle,
    List<SoundHandle> voiceHandles,
  );

  /// Checks if the handle is a valid voice group. Does not care if the
  /// voice group is empty.
  ///
  /// [handle] the group handle to check.
  /// Return true if [handle] is a group handle.
  bool isVoiceGroup(SoundHandle handle);

  /// Checks whether a voice group is empty. SoLoud automatically trims
  /// the voice groups of voices that have ended, so the group may be
  /// empty even though you've added valid voice handles to it.
  ///
  /// [handle] group handle to check.
  /// Return true if the group handle doesn't have any voices.
  bool isVoiceGroupEmpty(SoundHandle handle);

  // ///////////////////////////////////////
  //  faders
  // ///////////////////////////////////////

  /// Smoothly change the global volume over specified [duration].
  @mustBeOverridden
  PlayerErrors fadeGlobalVolume(double to, Duration duration);

  /// Smoothly change a channel's volume over specified [duration].
  @mustBeOverridden
  PlayerErrors fadeVolume(SoundHandle handle, double to, Duration duration);

  /// Smoothly change a channel's pan setting over specified [duration].
  @mustBeOverridden
  PlayerErrors fadePan(SoundHandle handle, double to, Duration duration);

  /// Smoothly change a channel's relative play speed over specified time.
  /// A [to] below 0.05, 0 and negative values included, is raised to 0.05.
  @mustBeOverridden
  PlayerErrors fadeRelativePlaySpeed(
    SoundHandle handle,
    double to,
    Duration time,
  );

  /// After specified [duration], pause the channel.
  @mustBeOverridden
  PlayerErrors schedulePause(SoundHandle handle, Duration duration);

  /// After specified time, stop the channel.
  ///
  /// With [fadeOut] greater than zero the sound fades to silence over that
  /// time before the stop: the fade ends when [duration] has passed.
  @mustBeOverridden
  PlayerErrors scheduleStop(
    SoundHandle handle,
    Duration duration, {
    Duration fadeOut = Duration.zero,
  });

  /// Set fader to oscillate the volume at specified frequency.
  @mustBeOverridden
  PlayerErrors oscillateVolume(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  );

  /// Set fader to oscillate the panning at specified frequency.
  @mustBeOverridden
  PlayerErrors oscillatePan(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  );

  /// Set fader to oscillate the relative play speed at specified frequency.
  /// A [from] or [to] below 0.05, 0 and negative values included, is raised
  /// to 0.05.
  @mustBeOverridden
  PlayerErrors oscillateRelativePlaySpeed(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  );

  /// Set fader to oscillate the global volume at specified frequency.
  @mustBeOverridden
  PlayerErrors oscillateGlobalVolume(double from, double to, Duration time);

  /// Fade a parameter of a filter.
  ///
  /// [handle] the handle of the voice to apply the fade. If equal to 0,
  /// it fades the global filter.
  /// [filterType] filter to modify a param.
  /// [attributeId] the attribute index to fade.
  /// [to] value the attribute should go in [time] duration.
  /// [time] the fade slope duration.
  /// Returns [PlayerErrors.noError] if no errors.
  @mustBeOverridden
  PlayerErrors fadeFilterParameter(
    FilterType filterType,
    int attributeId,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  });

  /// Oscillate a parameter of a filter.
  ///
  /// [handle] the handle of the voice to apply the fade. If equal to 0,
  /// it fades the global filter.
  /// [filterType] filter to modify a param.
  /// [attributeId] the attribute index to fade.
  /// [from] the starting value the attribute sould start to oscillate.
  /// [to] the ending value the attribute sould end to oscillate.
  /// [time] the fade slope duration.
  /// Returns [PlayerErrors.noError] if no errors.
  @mustBeOverridden
  PlayerErrors oscillateFilterParameter(
    FilterType filterType,
    int attributeId,
    double from,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  });

  // ///////////////////////////////////////
  // Filters
  // ///////////////////////////////////////

  /// Check if the given filter is active or not.
  ///
  /// [filterType] filter to check.
  /// Returns [PlayerErrors.noError] if no errors and the index of
  /// the active filter (-1 if the filter is not active).
  @mustBeOverridden
  ({PlayerErrors error, int index}) isFilterActive(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
  });

  /// Get parameters names of the given filter.
  ///
  /// [filterType] filter to get param names.
  /// Returns [PlayerErrors.noError] if no errors and the list of param names.
  @mustBeOverridden
  ({PlayerErrors error, List<String> names}) getFilterParamNames(
    FilterType filterType,
  );

  /// Add the filter [filterType].
  ///
  /// [filterType] filter to add.
  /// [index] where to add it in the stack, `0` first: the filters from there
  /// move up by one. `-1` adds it last.
  /// Returns:
  /// [PlayerErrors.noError] if no errors.
  /// [PlayerErrors.filterNotFound] if the [filterType] does not exits.
  /// [PlayerErrors.filterAlreadyAdded] when trying to add an already
  /// added filter.
  /// [PlayerErrors.maxNumberOfFiltersReached] when the maximum number of
  /// filters has been reached (default is 8).
  /// [PlayerErrors.invalidParameter] when [index] is past the stack.
  ///
  /// With [fade] greater than zero the filter fades in over that time on
  /// what is playing. A filter that is fading out (see [fadeOutFilter]) is
  /// not added again: it fades back in, or is back at once without [fade].
  @mustBeOverridden
  PlayerErrors addFilter(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
    int index = -1,
    Duration fade = Duration.zero,
  });

  /// Start the fade out of the active filter [filterType] (the custom
  /// filter slot [customFilterId] for [FilterType.customFilter]) over
  /// [fade], before it is removed: what is playing fades to the unfiltered
  /// sound. The filter stays active: remove it when [getFilterFadeOutState]
  /// no longer reports that it is fading out.
  /// Returns:
  /// [PlayerErrors.noError] if no errors.
  /// [PlayerErrors.filterNotFound] if the filter is not active.
  @mustBeOverridden
  PlayerErrors fadeOutFilter(
    FilterType filterType,
    Duration fade, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  });

  /// Where the fade out started by [fadeOutFilter] is. `state` is 0 when
  /// the filter is not fading out (it is not active, or it was added again
  /// meanwhile), 1 while the fade is being mixed and 2 when it is over.
  @mustBeOverridden
  ({PlayerErrors error, int state}) getFilterFadeOutState(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  });

  /// Move the active filter [filterType] (the custom filter slot
  /// [customFilterId] for [FilterType.customFilter]) to [index] in its
  /// stack, `0` first. The filters between move by one, and every filter
  /// keeps its parameter values, fades and oscillations.
  /// Returns:
  /// [PlayerErrors.noError] if no errors.
  /// [PlayerErrors.filterNotFound] if the filter is not active.
  /// [PlayerErrors.invalidParameter] if [index] is not the index of an
  /// active filter.
  @mustBeOverridden
  PlayerErrors moveFilter(
    FilterType filterType,
    int index, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  });

  /// Remove the filter [filterType].
  ///
  /// [filterType] filter to remove.
  /// Returns [PlayerErrors.noError] if no errors.
  @mustBeOverridden
  PlayerErrors removeFilter(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
  });

  /// Set the effect parameter with id [attributeId] of [filterType]
  /// with [value] value.
  ///
  /// [handle] the handle to set the filter to. If equal to 0, the filter is
  /// applyed to the global filter.
  /// [filterType] filter to modify a param.
  /// Returns [PlayerErrors.noError] if no errors.
  @mustBeOverridden
  PlayerErrors setFilterParams(
    FilterType filterType,
    int attributeId,
    double value, {
    SoundHandle? handle,
    int? busId,
  });

  /// Get the effect parameter value with id [attributeId] of [filterType].
  ///
  /// [handle] the handle to get the attribute value from. If equal to 0,
  /// it gets the global filter.
  /// [filterType] the filter to modify a parameter.
  /// Returns the value of the parameter.
  @mustBeOverridden
  ({PlayerErrors error, double value}) getFilterParams(
    FilterType filterType,
    int attributeId, {
    SoundHandle? handle,
    int? busId,
  });

  // ///////////////////////////////////////
  //  3D audio methods
  // ///////////////////////////////////////

  /// play3d() is the 3d version of the play() call.
  ///
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [looping] whether to start the sound in looping state.
  /// [loopingStartAt] If looping is enabled, the loop point is, by default,
  /// the start of the stream. The loop start point can be set with this
  /// parameter. [loopingEndAt] optionally sets the exclusive end of the loop;
  /// when it is `null`, the stream's natural end is used.
  /// [fadeIn] if greater than zero, the sound goes from silence to its
  /// volume over that time, counted from its first sample.
  /// Returns the handle of the sound, 0 if error.
  /// [preservePitch] if given, the voice keeps its pitch when its speed
  /// changes, from its first sample, with that algorithm (see
  /// [setPreservePitch]). `preservesPitch` in the result says whether it
  /// does: false where [setPreservePitch] has no effect, which is not an
  /// error. The error is [PlayerErrors.outOfMemory], with no voice, when the
  /// time stretch cannot be allocated.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch}) play3d(
    SoundHash soundHash,
    double posX,
    double posY,
    double posZ, {
    int busId = 0,
    double velX = 0,
    double velY = 0,
    double velZ = 0,
    double volume = 1,
    bool paused = false,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    double scale = 1,
    Duration fadeIn = Duration.zero,
    PreservePitchMode? preservePitch,
  });

  /// play3dClocked() is the 3d version of the [playClocked] call.
  ///
  /// Instead of panning like with the "2d" version of the call, the 3d
  /// version requires 3d position and optionally velocity vector. Like its
  /// 2d version, this one delays the start of the sound based on the
  /// [soundTime] parameter, so that firing off sounds rapidly won't cause
  /// the sounds to "clump" together at the start of the next sound buffer.
  ///
  /// [soundHash] the unique sound hash of a sound.
  /// [soundTime] your app's "physics time".
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [volume] 1.0 full volume.
  /// [repeatEvery] if given, the voice starts the sound again every that
  /// long, without cutting the passes that still sound, until it is stopped;
  /// the looping parameters are then ignored. The error is
  /// [PlayerErrors.notImplemented] for a sound that is not held in memory
  /// and [PlayerErrors.invalidParameter] for a period the sound cannot keep.
  /// Return the error if any and a new `newHandle` of this sound.
  /// [preservePitch] if given, the voice keeps its pitch when its speed
  /// changes, from its first sample, with that algorithm (see
  /// [setPreservePitch]). `preservesPitch` in the result says whether it
  /// does: false where [setPreservePitch] has no effect, which is not an
  /// error. The error is [PlayerErrors.outOfMemory], with no voice, when the
  /// time stretch cannot be allocated.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch})
  play3dClocked(
    SoundHash soundHash,
    Duration soundTime,
    double posX,
    double posY,
    double posZ, {
    int busId = 0,
    double velX = 0,
    double velY = 0,
    double velZ = 0,
    double volume = 1,
    double scale = 1,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  });

  /// play3dScheduled() is the 3d version of the [playScheduled] call.
  ///
  /// Instead of panning like with the "2d" version of the call, the 3d
  /// version requires 3d position and optionally velocity vector. Like its
  /// 2d version, this one starts playing a sound at an absolute engine time
  /// (see [getEngineTime]), with sample accuracy.
  ///
  /// [soundHash] the unique sound hash of a sound.
  /// [atTime] the absolute engine time at which the sound should start.
  /// [duration] if non-zero, the sound is automatically stopped at
  /// `atTime + duration`.
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [volume] 1.0 full volume.
  /// [scale] relative playback speed multiplier (1.0 = normal speed).
  /// [looping] whether the sound should loop when reaching the end.
  /// [loopingStartAt] time to seek to when looping.
  /// [repeatEvery] if given, the voice starts the sound again every that
  /// long, without cutting the passes that still sound, until it is stopped;
  /// the looping parameters are then ignored. The error is
  /// [PlayerErrors.notImplemented] for a sound that is not held in memory
  /// and [PlayerErrors.invalidParameter] for a period the sound cannot keep.
  /// Return the error if any and a new `newHandle` of this sound.
  /// [preservePitch] if given, the voice keeps its pitch when its speed
  /// changes, from its first sample, with that algorithm (see
  /// [setPreservePitch]). `preservesPitch` in the result says whether it
  /// does: false where [setPreservePitch] has no effect, which is not an
  /// error. The error is [PlayerErrors.outOfMemory], with no voice, when the
  /// time stretch cannot be allocated.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch})
  play3dScheduled(
    SoundHash soundHash,
    Duration atTime,
    double posX,
    double posY,
    double posZ, {
    Duration duration = Duration.zero,
    int busId = 0,
    double velX = 0,
    double velY = 0,
    double velZ = 0,
    double volume = 1,
    double scale = 1,
    bool looping = false,
    Duration loopingStartAt = Duration.zero,
    Duration? loopingEndAt,
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  });

  /// Since SoLoud has no knowledge of the scale of your coordinates,
  /// you may need to adjust the speed of sound for these effects
  /// to work correctly. The default value is 343, which assumes
  /// that your world coordinates are in meters (where 1 unit is 1 meter),
  /// and that the environment is dry air at around 20 degrees Celsius.
  @mustBeOverridden
  void set3dSoundSpeed(double speed);

  /// Get the sound speed.
  @mustBeOverridden
  double get3dSoundSpeed();

  /// You can set the position, at-vector, up-vector and velocity parameters
  /// of the 3d audio listener with one call.
  @mustBeOverridden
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
  );

  /// You can set the position parameter of the 3d audio listener.
  @mustBeOverridden
  void set3dListenerPosition(double posX, double posY, double posZ);

  /// You can set the "at" vector parameter of the 3d audio listener.
  @mustBeOverridden
  void set3dListenerAt(double atX, double atY, double atZ);

  /// You can set the "up" vector parameter of the 3d audio listener.
  @mustBeOverridden
  void set3dListenerUp(double upX, double upY, double upZ);

  /// You can set the listener's velocity vector parameter.
  @mustBeOverridden
  void set3dListenerVelocity(
    double velocityX,
    double velocityY,
    double velocityZ,
  );

  /// You can set the position and velocity parameters of a live
  /// 3d audio source with one call.
  @mustBeOverridden
  void set3dSourceParameters(
    SoundHandle handle,
    double posX,
    double posY,
    double posZ,
    double velocityX,
    double velocityY,
    double velocityZ,
  );

  /// You can set the position parameters of a live 3d audio source.
  @mustBeOverridden
  void set3dSourcePosition(
    SoundHandle handle,
    double posX,
    double posY,
    double posZ,
  );

  /// You can set the velocity parameters of a live 3d audio source.
  @mustBeOverridden
  void set3dSourceVelocity(
    SoundHandle handle,
    double velocityX,
    double velocityY,
    double velocityZ,
  );

  /// You can set the minimum and maximum distance parameters
  /// of a live 3d audio source.
  @mustBeOverridden
  void set3dSourceMinMaxDistance(
    SoundHandle handle,
    double minDistance,
    double maxDistance,
  );

  /// You can change the attenuation model and rolloff factor parameters of
  /// a live 3d audio source.
  ///
  /// NO_ATTENUATION 	      No attenuation
  /// INVERSE_DISTANCE 	    Inverse distance attenuation model
  /// LINEAR_DISTANCE 	    Linear distance attenuation model
  /// EXPONENTIAL_DISTANCE 	Exponential distance attenuation model
  ///
  /// see https://solhsa.com/soloud/concepts3d.html
  @mustBeOverridden
  void set3dSourceAttenuation(
    SoundHandle handle,
    int attenuationModel,
    double attenuationRolloffFactor,
  );

  /// You can change the doppler factor of a live 3d audio source.
  @mustBeOverridden
  void set3dSourceDopplerFactor(SoundHandle handle, double dopplerFactor);

  /// Set the min and max distance the voices of a sound start with.
  @mustBeOverridden
  void set3dDefaultMinMaxDistance(
    SoundHash soundHash,
    double minDistance,
    double maxDistance,
  );

  /// Set the attenuation model and rolloff the voices of a sound start with.
  @mustBeOverridden
  void set3dDefaultAttenuation(
    SoundHash soundHash,
    int attenuationModel,
    double attenuationRolloffFactor,
  );

  /// Set the doppler factor the voices of a sound start with.
  @mustBeOverridden
  void set3dDefaultDopplerFactor(SoundHash soundHash, double dopplerFactor);

  /// Enable or disable the 3D update done by every 3D setter.
  @mustBeOverridden
  void set3dAutoUpdate(bool enabled);

  /// Whether every 3D setter applies its change at once.
  @mustBeOverridden
  bool get3dAutoUpdate();

  /// Apply the values stored by the 3D setters to all the 3D voices.
  @mustBeOverridden
  void update3dAudio();

  // ///////////////////////////////////////
  // waveform audio data
  // ///////////////////////////////////////

  /// See SoLoud.readSamplesFromFile for details.
  @mustBeOverridden
  Float32List readSamplesFromFile(
    String completeFileName,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  });

  /// See SoLoud.readSamplesFromMem for details.
  @mustBeOverridden
  Float32List readSamplesFromMem(
    Uint8List buffer,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  });

  /////////////////////////////////////////
  /// Mixing Bus
  /// https://solhsa.com/soloud/mixbus.html
  /// https://solhsa.com/soloud/soloud_20200207.html#mixing-bus
  /////////////////////////////////////////
  ///
  /// A mixing bus is a special audio source that plays other audio sources
  /// through it. Useful for grouped volume control, per-bus filtering,
  /// and per-bus visualization (FFT/wave). Busses can also be nested.
  /// Only one instance of a bus can play at a time.
  /// Busses are protected by default and marked as "must tick".
  /////////////////////////////////////////

  /// Create a new mixing bus.
  /// Returns a unique bus ID (>0) to reference this bus in other calls.
  @mustBeOverridden
  int createBus();

  /// Destroy a mixing bus by its ID.
  /// Does not stop voices that were playing through the bus.
  @mustBeOverridden
  void destroyBus(int busId);

  /// Play the bus itself on the main SoLoud engine so it becomes audible.
  /// You must call this before sounds routed through the bus can be heard.
  ///
  /// [busId] the bus ID returned by createBus.
  /// [volume] playback volume (1.0 = full).
  /// [paused] whether to start paused.
  /// When [paused] is false the output audio device is started off the UI
  /// thread after the bus voice has been created.
  ///
  /// Returns [PlayerErrors.noError] and the voice handle of the bus on
  /// success, or the error and a zeroed handle on failure.
  @mustBeOverridden
  ({PlayerErrors error, SoundHandle handle}) busPlayOnEngine(
    int busId,
    double volume,
    bool paused,
  );

  /// Set the number of output channels for the bus (default is 2 = stereo).
  ///
  /// [busId] the bus ID.
  /// [channels] number of channels (1 = mono, 2 = stereo (default), etc.).
  @mustBeOverridden
  void busSetChannels(int busId, int channels);

  /// Enable or disable visualization for this bus. Its packets go to the
  /// visualization callback with [busId] as source.
  ///
  /// [busId] the bus ID.
  /// [enabled] whether visualization is enabled.
  /// [windowSize] power of two window size from 128 to 8192 (default 256).
  /// [kind] whether to compute wave, FFT, or both.
  /// [channel] channel selection: [VisualizationChannel.merged] (-1, default),
  /// [VisualizationChannel.all] (-2), or a specific 0-based channel index.
  @mustBeOverridden
  PlayerErrors busSetVisualizationEnabled(
    int busId,
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  });

  /// Get the visualization state of this bus.
  ///
  /// [busId] the bus ID.
  /// Return true if enabled.
  @mustBeOverridden
  bool busGetVisualizationEnabled(int busId);

  /// Smooth the FFT data of this bus with factors of its own, in place of
  /// the ones of [setFftSmoothing].
  ///
  /// [busId] the bus ID.
  /// [smooth] the factor for a bin that falls, [attack] for one that rises.
  @mustBeOverridden
  void busSetFftSmoothing(int busId, double smooth, double attack);

  /// Make the FFT data of this bus follow [setFftSmoothing] again.
  ///
  /// [busId] the bus ID.
  @mustBeOverridden
  void busResetFftSmoothing(int busId);

  /// Get the approximate output volume for a specific channel of this bus:
  /// the peak of the channel over the latest window analyzed by the bus
  /// visualization, which must be enabled.
  /// Useful for VU meters or level indicators.
  ///
  /// [busId] the bus ID.
  /// [channel] the output channel index (0 = left, 1 = right, etc.).
  /// Returns the approximate volume, or 0 if the bus is not found.
  @mustBeOverridden
  double busGetApproximateVolume(int busId, int channel);

  /// Move a live voice (identified by its handle) into this bus.
  /// The voice will be reparented so it plays through the bus.
  /// Useful for dynamically routing sounds in/out of filtered busses.
  /// Does nothing while the bus is not playing.
  ///
  /// [busId] the bus ID.
  /// [voiceHandle] handle of the voice to annex.
  @mustBeOverridden
  void busAnnexSound(int busId, int voiceHandle);

  /// Get the number of voices currently playing through this bus.
  ///
  /// [busId] the bus ID.
  /// Returns the active voice count, or 0 if the bus is not found.
  @mustBeOverridden
  int busGetActiveVoiceCount(int busId);

  // ///////////////////////////////////////
  // Realtime Stream & Custom DSP
  // ///////////////////////////////////////

  /// Create a real-time PCM audio stream backed by a lock-free ring buffer.
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) setRealtimeStream(
    int sampleRate,
    int channels,
    int format,
    int bufferFrames,
    int historyFrames,
  );

  /// Reset the real-time stream's ring buffer.
  @mustBeOverridden
  PlayerErrors resetRealtimeStream(SoundHash soundHash);

  /// Push Float32 PCM samples immediately into a real-time stream.
  ///
  /// In all realtime pushes, native code rejects (returns `0`) a push whose
  /// `frameCount * channels` exceeds the samples available: `samples.length`,
  /// or `sampleCapacity` for the address variants.
  @mustBeOverridden
  int pushRealtimeFloat32(
    int hash,
    int handle,
    Float32List samples,
    int frameCount,
  );

  /// Push Float32 PCM samples from a native/WASM memory address immediately.
  @mustBeOverridden
  int pushRealtimeFloat32Address(
    int hash,
    int handle,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  );

  /// Push Int16 PCM samples immediately into a real-time stream.
  @mustBeOverridden
  int pushRealtimeInt16(
    int hash,
    int handle,
    Int16List samples,
    int frameCount,
  );

  /// Push Int16 PCM samples from a native/WASM memory address immediately.
  @mustBeOverridden
  int pushRealtimeInt16Address(
    int hash,
    int handle,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  );

  /// Push Float32 PCM samples with clocked sub-buffer offset calculation.
  @mustBeOverridden
  int pushRealtimeClockedFloat32(
    int hash,
    int handle,
    double soundTime,
    Float32List samples,
    int frameCount,
  );

  /// Push Float32 PCM samples from a native/WASM address with clocked offset.
  @mustBeOverridden
  int pushRealtimeClockedFloat32Address(
    int hash,
    int handle,
    double soundTime,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  );

  /// Push Float32 PCM samples scheduled at an absolute engine time.
  @mustBeOverridden
  int pushRealtimeScheduledFloat32(
    int hash,
    int handle,
    double atTime,
    Float32List samples,
    int frameCount,
  );

  /// Push Float32 PCM samples from a native/WASM address at an engine time.
  @mustBeOverridden
  int pushRealtimeScheduledFloat32Address(
    int hash,
    int handle,
    double atTime,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  );

  /// Get available frames to read in the real-time stream ring buffer.
  @mustBeOverridden
  int getRealtimeAvailableToRead(int hash);

  /// Get available frames to write in the real-time stream ring buffer.
  @mustBeOverridden
  int getRealtimeAvailableToWrite(int hash);

  /// Get underrun count for the real-time stream.
  @mustBeOverridden
  int getRealtimeUnderrunCount(int hash);

  /// Allocate a persistent native/WASM buffer for zero-copy real-time pushes.
  @mustBeOverridden
  int allocateRealtimeNativeBuffer(int byteLength);

  /// Free a buffer allocated with [allocateRealtimeNativeBuffer].
  @mustBeOverridden
  void freeRealtimeNativeBuffer(int address);

  /// Return a mutable [Float32List] view over a native/WASM buffer.
  @mustBeOverridden
  Float32List viewRealtimeFloat32Buffer(int address, int floatLength);

  /// Return a mutable [Int16List] view over a native/WASM buffer.
  @mustBeOverridden
  Int16List viewRealtimeInt16Buffer(int address, int int16Length);

  /// Create a custom procedural audio source driven by a DSP callback.
  @mustBeOverridden
  ({PlayerErrors error, SoundHash soundHash}) createCustomAudioSource({
    required int sampleRate,
    required int channels,
    required bool mustTickWhenInaudible,
    required bool killWhenInaudible,
    int dspCallbackAddress = 0,
    int onInstanceCreatedAddress = 0,
    int onInstanceDestroyedAddress = 0,
    int userdataAddress = 0,
    String? webJsFunctionName,
    bool singleInstance = false,
  });

  /// Add a custom filter slot (`0..7`) to global, bus, or single-sound scope,
  /// at [index] in the stack, with a fade in of [fade] (see [addFilter]).
  @mustBeOverridden
  PlayerErrors addCustomFilter(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
    int index = -1,
    Duration fade = Duration.zero,
  });

  /// Remove a custom filter slot (`0..7`).
  @mustBeOverridden
  PlayerErrors removeCustomFilter(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
  });

  /// Check if a custom filter slot (`0..7`) is active.
  @mustBeOverridden
  ({PlayerErrors error, int index}) isCustomFilterActive(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
  });

  /// Bind a native DSP function pointer or Web JS function to a custom filter.
  @mustBeOverridden
  PlayerErrors setCustomFilterCallback(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
    int callbackAddress = 0,
    int userdataAddress = 0,
    String? webJsFunctionName,
  });

  /// Configure parameter metadata on a custom filter slot.
  @mustBeOverridden
  PlayerErrors setCustomFilterParamDefinition(
    int customFilterId,
    int paramIndex,
    String name,
    double minVal,
    double maxVal,
    double defaultVal, {
    SoundHash? soundHash,
    int? busId,
  });

  /// Set a live parameter value on a custom filter slot.
  @mustBeOverridden
  PlayerErrors setCustomFilterParams(
    int customFilterId,
    int attributeId,
    double value, {
    SoundHandle? handle,
    int? busId,
  });

  /// Get a live parameter value from a custom filter slot.
  @mustBeOverridden
  ({PlayerErrors error, double value}) getCustomFilterParams(
    int customFilterId,
    int attributeId, {
    SoundHandle? handle,
    int? busId,
  });

  /// Fade a parameter on a custom filter slot.
  @mustBeOverridden
  PlayerErrors fadeCustomFilterParameter(
    int customFilterId,
    int attributeId,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  });

  /// Oscillate a parameter on a custom filter slot.
  @mustBeOverridden
  PlayerErrors oscillateCustomFilterParameter(
    int customFilterId,
    int attributeId,
    double from,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  });
}

/// Used for easier conversion from [double] to [Duration].
extension DoubleToDuration on double {
  /// Convert the double.
  Duration toDuration() {
    return Duration(
      microseconds: (this * Duration.microsecondsPerSecond).round(),
    );
  }
}

/// Used for easier conversion from [Duration] to [double].
extension DurationToDouble on Duration {
  /// Convert the duration.
  double toDouble() {
    return inMicroseconds / Duration.microsecondsPerSecond;
  }
}
