import 'dart:async';

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_soloud/src/bindings/soloud_controller.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:logging/logging.dart';
import 'package:meta/meta.dart';

/// A singleton helper class to manage all active mixing buses.
///
/// Provides methods to look up a [Bus] by its name or ID.
class Buses {
  /// The singleton instance of this class.
  factory Buses() => _instance;

  Buses._internal();

  static final Buses _instance = Buses._internal();

  /// The list of all buses.
  final List<Bus> buses = [];

  /// Get a bus by name.
  ///
  /// [name] the name of the bus.
  /// [orElse] the function to call if the bus is not found.
  Bus? byName(String name, {Bus Function()? orElse}) {
    return buses.firstWhere((bus) => bus.name == name, orElse: orElse);
  }

  /// Get a bus by ID.
  ///
  /// [id] the ID of the bus.
  /// [orElse] the function to call if the bus is not found.
  Bus? byId(int id, {Bus Function()? orElse}) {
    return buses.firstWhere((bus) => bus.busId == id, orElse: orElse);
  }

  /// Invalidate every bus after the engine has been deinitialized.
  ///
  /// The native buses are already gone, and the next engine numbers its buses
  /// from 1 again, so a stale [Bus] must not stay registered nor usable.
  @internal
  void invalidateAll() {
    final stale = List<Bus>.of(buses);
    buses.clear();
    for (final bus in stale) {
      bus._invalidate();
    }
  }

  /// Hand a visualization packet from native to the bus it belongs to. It is
  /// dropped when that bus has been disposed meanwhile.
  @internal
  void dispatchVisualizationData(int busId, AudioVisualizationData data) {
    for (final bus in buses) {
      if (bus.busId == busId) {
        bus._addVisualizationData(data);
        return;
      }
    }
  }
}

/// A mixing bus to have control over a group of audio sources.
///
/// A mixing bus is a special audio source that plays other audio sources
/// through it. It is particularly useful for grouped volume control, per-bus
/// filtering, and routing of multiple sounds. You can play multiple sounds
/// on a single bus and apply effects or adjust the volume of the entire bus
/// at once.
///
/// Refer to the official SoLoud documentation for more information on
/// mixing buses:
/// https://solhsa.com/soloud/mixbus.html
///
/// **Workflow example:**
/// ```dart
/// // 1. Create a new mixing bus
/// final myBus = SoLoud.instance.createMixingBus();
///
/// // 2. Play the bus on the SoLoud engine so its output becomes audible
/// myBus.playOnEngine();
///
/// // 3. Play sounds through the bus
/// final sound = await SoLoud.instance.loadAsset('audio.mp3');
/// myBus.play(sound);
///
/// // 4. Apply filters or change volume to affect all sounds on the bus
/// SoLoud.instance.setVolume(myBus.soundHandle!, 0.5);
/// myBus.filters.echoFilter.activate();
///
/// // 5. Visualize what plays through the bus
/// myBus.setVisualizationEnabled(true);
/// myBus.audioVisualizationEvents.listen((data) {
///   // data.waveData, data.fftData
/// });
/// ```
///
/// See also:
/// - [SoLoud.createMixingBus] to create a new bus.
class Bus {
  /// Creates a new bus.
  Bus({this.name = ''}) {
    busId = SoLoudController().soLoudFFI.createBus();
    if (busId > 0) {
      _isValid = true;
      Buses().buses.add(this);
    }
    filters = FiltersSingle(busId: busId);
  }

  static final Logger _log = Logger('flutter_soloud.Bus');

  /// The filters for this bus.
  ///
  /// They can be activated before the bus plays, but their parameters can be
  /// set, read, faded or oscillated only once it plays (see [playOnEngine]):
  /// until then that throws a [SoLoudCppException].
  ///
  /// Please see [SoLoud.filters]
  late FiltersSingle filters;

  /// The sound handle of the bus itself once it's playing on the engine.
  SoundHandle? soundHandle;

  /// The name of this bus.
  final String name;

  /// The ID of this bus.
  /// Internally managed on native side. The first bus has ID 1.
  late final int busId;

  /// Whether this bus is valid.
  bool _isValid = false;

  /// Whether this bus is active (playOnEngine alredy called successfully).
  bool get isActive => soundHandle != null && soundHandle!.id > 0;

  /// The number of channels of this bus.
  var _channels = Channels.stereo;

  /// Backing controller for [audioVisualizationEvents].
  final StreamController<AudioVisualizationData>
  _audioVisualizationEventsController =
      StreamController<AudioVisualizationData>.broadcast();

  /// Stream of this bus's visualization packets (wave and/or FFT), emitted
  /// while visualization is enabled with [setVisualizationEnabled].
  ///
  /// See [setVisualizationEnabled] for what the packets contain and when
  /// they are emitted. The stream is closed when the bus is disposed.
  Stream<AudioVisualizationData> get audioVisualizationEvents =>
      _audioVisualizationEventsController.stream;

  void _addVisualizationData(AudioVisualizationData data) {
    if (_audioVisualizationEventsController.hasListener) {
      _audioVisualizationEventsController.add(data);
    }
  }

  // Equality is identity: there is one Bus object per native bus, and a new
  // engine reuses the native ids, so a Bus of a previous engine must not
  // equal the Bus that now has its id.

  /// Destroys this bus.
  ///
  /// All the sounds playing through this bus will be stopped, its
  /// visualization is disabled and [audioVisualizationEvents] is closed.
  ///
  /// The sounds that play through the bus are cut where they are, which is
  /// often heard as a click. With [fadeOut] greater than zero the output of
  /// the bus fades to silence over that time first (see [SoLoud.stop],
  /// whose notes about the fade hold here too), and the bus is destroyed at
  /// the end of the fade:
  ///
  /// ```dart
  /// await bus.dispose(fadeOut: const Duration(milliseconds: 20));
  /// ```
  ///
  /// The bus counts as disposed from the call: during the fade its methods
  /// throw [SoLoudBusDisposedDartException].
  ///
  /// The returned future completes when the bus has been destroyed. Without
  /// [fadeOut] that happens before this method returns, so the future does
  /// not need to be awaited.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  ///
  /// Throws [ArgumentError] if [fadeOut] is negative.
  Future<void> dispose({Duration fadeOut = Duration.zero}) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    if (fadeOut.isNegative) {
      throw ArgumentError.value(fadeOut, 'fadeOut', 'must not be negative');
    }
    final handle = soundHandle;
    // A bus that does not play has nothing to fade out.
    if (fadeOut == Duration.zero || handle == null || !isActive) {
      _destroy();
      return Future<void>.value();
    }
    return _disposeAfterFadeOut(handle, fadeOut);
  }

  /// Fades out and stops the voice of this bus, then destroys the bus.
  Future<void> _disposeAfterFadeOut(
    SoundHandle handle,
    Duration fadeOut,
  ) async {
    // Disposed for the caller from now on. The bus stays registered until
    // it is destroyed, which is how [_destroy] knows that its engine is
    // still there.
    _isValid = false;
    try {
      await SoLoud.instance.stop(handle, fadeOut: fadeOut);
    } finally {
      _destroy();
    }
  }

  /// Destroys the native bus, unless it died with its engine meanwhile: the
  /// next engine numbers its buses from 1 again, and [busId] may by then be
  /// the one of another bus.
  void _destroy() {
    if (Buses().buses.remove(this)) {
      SoLoudController().soLoudFFI.destroyBus(busId);
    }
    _invalidate();
  }

  void _invalidate() {
    _isValid = false;
    soundHandle = const SoundHandle.error();
    unawaited(_audioVisualizationEventsController.close());
  }

  /// Play the bus itself on the main SoLoud engine so it becomes audible.
  /// You must call this before sounds routed through the bus can be heard.
  ///
  /// Only one instance of a mixing bus can play at the same time.
  /// Trying to play the same bus several times stops the earlier instance.
  ///
  /// [volume] playback volume (1.0 = full).
  /// [paused] whether to start paused.
  /// Returns the voice handle for the bus.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  ///
  /// Throws [SoLoudBackendNotInitedException] if the engine is not
  /// initialized.
  ///
  /// Throws [SoLoudBusIdNotFoundCppException] if this bus is not known to the
  /// C++ side.
  ///
  /// Throws [SoLoudFailedToStartPlaybackCppException] if the audio engine
  /// could not create a voice for this bus.
  ///
  /// When [paused] is false the output device is started off the UI thread
  /// after the bus voice has been created, so this does not report
  /// output-device failures.
  SoundHandle playOnEngine({double volume = 1.0, bool paused = false}) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    final ret = SoLoudController().soLoudFFI.busPlayOnEngine(
      busId,
      volume,
      paused,
    );
    if (ret.error != PlayerErrors.noError) {
      _log.severe(() => 'playOnEngine(): ${ret.error}');
      throw SoLoudCppException.fromPlayerError(ret.error);
    }
    soundHandle = ret.handle;
    return soundHandle!;
  }

  /// Play an audio source through a mixing bus.
  ///
  /// This is a convenience method that calls [SoLoud.play] with its
  /// [busId] set to this bus.
  ///
  /// Please see [SoLoud.play] for more information on the parameters.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  SoundHandle play(
    AudioSource sound, {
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
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoud.instance.play(
      sound,
      busId: busId,
      volume: volume,
      pan: pan,
      paused: paused,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      scale: scale,
      reverse: reverse,
      fadeIn: fadeIn,
      preservePitch: preservePitch,
    );
  }

  /// Variant of [play] that takes an additional parameter, the time offset
  /// for the sound.
  ///
  /// This is a convenience method that calls [SoLoud.playClocked] with its
  /// [busId] set to this bus.
  ///
  /// Please see [SoLoud.playClocked] for more information on the parameters.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  SoundHandle playClocked(
    AudioSource sound,
    Duration soundTime, {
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
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoud.instance.playClocked(
      sound,
      soundTime,
      busId: busId,
      volume: volume,
      pan: pan,
      scale: scale,
      reverse: reverse,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );
  }

  /// Start playing [sound] through this bus at an absolute engine time
  /// (see [SoLoud.getEngineTime]), with sample accuracy.
  ///
  /// This is a convenience method that calls [SoLoud.playScheduled] with
  /// its [busId] set to this bus.
  ///
  /// Please see [SoLoud.playScheduled] for more information on the
  /// parameters.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  SoundHandle playScheduled(
    AudioSource sound,
    Duration atTime, {
    Duration? duration,
    Duration fadeOut = Duration.zero,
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
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoud.instance.playScheduled(
      sound,
      atTime,
      duration: duration,
      fadeOut: fadeOut,
      busId: busId,
      volume: volume,
      pan: pan,
      scale: scale,
      reverse: reverse,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );
  }

  /// This function is the 3D version of the [play] call.
  ///
  /// This is a convenience method that calls [SoLoud.play3d] with the
  /// [busId] set to this bus.
  ///
  /// Please see [SoLoud.play3d] for more information on the parameters.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  SoundHandle play3d(
    AudioSource sound,
    double posX,
    double posY,
    double posZ, {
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
    bool reverse = false,
    Duration fadeIn = Duration.zero,
    PreservePitchMode? preservePitch,
  }) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoud.instance.play3d(
      sound,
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
      scale: scale,
      reverse: reverse,
      fadeIn: fadeIn,
      preservePitch: preservePitch,
    );
  }

  /// This function is the 3D version of the [playClocked] call.
  ///
  /// This is a convenience method that calls [SoLoud.play3dClocked] with the
  /// [busId] set to this bus.
  ///
  /// Please see [SoLoud.play3dClocked] for more information on the
  /// parameters.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  SoundHandle play3dClocked(
    AudioSource sound,
    Duration soundTime,
    double posX,
    double posY,
    double posZ, {
    double velX = 0,
    double velY = 0,
    double velZ = 0,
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
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoud.instance.play3dClocked(
      sound,
      soundTime,
      posX,
      posY,
      posZ,
      velX: velX,
      velY: velY,
      velZ: velZ,
      busId: busId,
      volume: volume,
      scale: scale,
      reverse: reverse,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );
  }

  /// Start playing [sound] through this bus in 3D space at an absolute
  /// engine time (see [SoLoud.getEngineTime]), with sample accuracy.
  ///
  /// This is a convenience method that calls [SoLoud.play3dScheduled] with
  /// the [busId] set to this bus.
  ///
  /// Please see [SoLoud.play3dScheduled] for more information on the
  /// parameters.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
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
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoud.instance.play3dScheduled(
      sound,
      atTime,
      posX,
      posY,
      posZ,
      duration: duration,
      fadeOut: fadeOut,
      velX: velX,
      velY: velY,
      velZ: velZ,
      busId: busId,
      volume: volume,
      scale: scale,
      reverse: reverse,
      looping: looping,
      loopingStartAt: loopingStartAt,
      loopingEndAt: loopingEndAt,
      loopingStartOffsetAt: loopingStartOffsetAt,
      loopingEndOffsetAt: loopingEndOffsetAt,
      repeatEvery: repeatEvery,
      preservePitch: preservePitch,
    );
  }

  /// Set the number of output channels for the bus (default is 2 = stereo).
  ///
  /// A running visualization (see [setVisualizationEnabled]) restarts for the
  /// new count with the same settings, or is disabled if the channel it was
  /// set to no longer exists.
  ///
  /// [channels] number of channels.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  void setChannels({Channels channels = Channels.stereo}) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    _channels = channels;
    SoLoudController().soLoudFFI.busSetChannels(busId, channels.count);
  }

  /// Enable or disable the visualization of this bus.
  ///
  /// While enabled, [audioVisualizationEvents] emits packets (wave and/or
  /// FFT) of the audio that leaves this bus, like
  /// [SoLoud.audioVisualizationEvents] does for the engine output:
  ///
  /// - The data is what leaves the bus: after its own filters, scaled by its
  ///   volume (fades included), before its pan. A low-pass on a music bus
  ///   removes the treble from its data too, and a bus faded out reads
  ///   silence.
  /// - Packets come only from newly mixed audio. Nothing is emitted while
  ///   nothing is mixed through the bus: before [playOnEngine], while the bus
  ///   or an outer bus it plays through is paused or stopped, or while the
  ///   output device is stopped. A playing bus with no sound in it emits
  ///   silent packets, so silence and "not playing" can be told apart.
  /// - A bus mixes at the engine's sample rate ([SoLoud.sampleRate]), so FFT
  ///   bin `k` is centered at `k * sampleRate / windowSize` Hz.
  /// - The packets are in time with what is heard. When the engine renders
  ///   ahead (`renderAheadFrames` in [SoLoud.init]) the bus is mixed ahead of
  ///   the device, and each window analyzed ends at the frame the device has
  ///   just read: a sound started now shows up when it is heard, and a new
  ///   window comes with every device period, as for the engine output.
  ///
  /// The visualization belongs to the bus: it survives the bus voice being
  /// stopped and played again, and stays enabled until it is disabled here,
  /// the bus is disposed, or the engine is deinitialized. The decibel range
  /// is shared with the engine output's visualization
  /// ([SoLoud.setFftDecibelRange]), and so is the smoothing
  /// ([SoLoud.setFftSmoothing]) unless the bus has its own
  /// ([setFftSmoothing]).
  ///
  /// Calling this while enabled restarts the visualization with the new
  /// settings.
  ///
  /// [enabled] whether to enable or disable the visualization.
  ///
  /// [windowSize] power of two window size from 128 to 8192 (default 256).
  ///
  /// [kind] whether to compute wave, FFT, or both (default
  /// [VisualizationKind.waveAndFft]).
  ///
  /// [channel] channel selection: [VisualizationChannel.merged] (-1, default),
  /// [VisualizationChannel.all] (-2), or a specific 0-based channel index of
  /// this bus, below its channel count (see [setChannels]).
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  ///
  /// Throws [SoLoudCppException] if the engine is not initialized, the
  /// parameters are invalid, or the native setup fails. Invalid parameters
  /// leave a running visualization as it was.
  void setVisualizationEnabled(
    // Positional, like SoLoud.setVisualizationEnabled.
    // ignore: avoid_positional_boolean_parameters
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  }) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    final error = SoLoudController().soLoudFFI.busSetVisualizationEnabled(
      busId,
      enabled,
      windowSize: windowSize,
      kind: kind,
      channel: channel,
    );
    if (error != PlayerErrors.noError) {
      _log.severe(() => 'setVisualizationEnabled(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Whether the visualization of this bus is enabled.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  bool getVisualizationEnabled() {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    return SoLoudController().soLoudFFI.busGetVisualizationEnabled(busId);
  }

  /// Smooths the FFT data of this bus with factors of its own, in place of
  /// those of [SoLoud.setFftSmoothing], which this bus no longer follows.
  ///
  /// [smooth] is the factor for a bin that falls (the decay) and [attack]
  /// the one for a bin that rises, both from 0.0 (follow the new magnitude
  /// at once) to 1.0 (never move), as in [SoLoud.setFftSmoothing]. A value
  /// outside that range is clamped. Every call sets both factors: leaving
  /// [attack] out sets it to 0.
  ///
  /// ```dart
  /// // The music bars sink slowly, whatever the other visualizations use.
  /// musicBus.setFftSmoothing(0.9);
  /// // Raw data from this bus only, for code that smooths it itself.
  /// analyzedBus.setFftSmoothing(0);
  /// ```
  ///
  /// The factors belong to the bus: they can be set before its visualization
  /// is enabled, and they are kept while it is disabled and enabled again,
  /// until [resetFftSmoothing] or until the bus is disposed. [fftSmoothing]
  /// and [fftAttack] read them back.
  ///
  /// A call with a NaN or infinite value changes nothing.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  void setFftSmoothing(double smooth, {double attack = 0.0}) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    SoLoudController().soLoudFFI.busSetFftSmoothing(busId, smooth, attack);
    // What the engine does with them: it ignores the call if either is not
    // finite, and clamps both.
    if (smooth.isFinite && attack.isFinite) {
      _fftSmoothing = smooth.clamp(0.0, 1.0);
      _fftAttack = attack.clamp(0.0, 1.0);
    }
  }

  double? _fftSmoothing;
  double? _fftAttack;

  /// The FFT smoothing factor of this bus for a bin that falls (the decay),
  /// from 0.0 to 1.0, or null while the bus has none of its own and follows
  /// [SoLoud.fftSmoothing].
  ///
  /// With [fftAttack] it lets code that takes over the smoothing of a bus
  /// for a while put it back as it was:
  ///
  /// ```dart
  /// final smooth = bus.fftSmoothing;
  /// final attack = bus.fftAttack;
  /// bus.setFftSmoothing(0);
  /// // ...
  /// if (smooth == null) {
  ///   bus.resetFftSmoothing();
  /// } else {
  ///   bus.setFftSmoothing(smooth, attack: attack!);
  /// }
  /// ```
  double? get fftSmoothing => _fftSmoothing;

  /// The FFT smoothing factor of this bus for a bin that rises, from 0.0 to
  /// 1.0, or null while the bus has none of its own and follows
  /// [SoLoud.fftAttack]. It is null exactly when [fftSmoothing] is.
  double? get fftAttack => _fftAttack;

  /// Makes the FFT data of this bus follow [SoLoud.setFftSmoothing] again,
  /// as before any call to [setFftSmoothing].
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  void resetFftSmoothing() {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    SoLoudController().soLoudFFI.busResetFftSmoothing(busId);
    _fftSmoothing = null;
    _fftAttack = null;
  }

  /// Get the approximate output volume for a specific channel of this bus.
  /// Useful for VU meters or level indicators.
  ///
  /// This is the peak (largest absolute sample) of [channel] over the latest
  /// window analyzed by the bus visualization, so it needs
  /// [setVisualizationEnabled] first and reads 0 while that is disabled.
  /// Like the visualization it is taken after the bus's own filters and
  /// volume, before its pan, and it holds its last value while nothing is
  /// mixed through the bus.
  ///
  /// [channel] the output channel index (0 = left, 1 = right, etc.).
  /// Returns the approximate volume, or 0 if the bus is not found.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  double getChannelVolume(int channel) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    if (channel < 0 || channel >= _channels.count) {
      return 0;
    }
    return SoLoudController().soLoudFFI.busGetApproximateVolume(busId, channel);
  }

  /// Move a live voice (identified by its handle) into this bus.
  /// The voice will be reparented so it plays through the bus.
  /// Useful for dynamically routing sounds in/out of filtered busses.
  ///
  /// Does nothing while the bus isn't playing: before [playOnEngine], or once
  /// its voice has been stopped (for example by [SoLoud.stopAll]). The voice
  /// then keeps playing where it was.
  ///
  /// [handle] handle of the voice to annex.
  ///
  /// Throws [SoLoudBusDisposedDartException] if the bus has already
  /// been disposed.
  void annexSound(SoundHandle handle) {
    if (!_isValid) {
      _log.warning('bus $busId is already disposed');
      throw const SoLoudBusDisposedDartException();
    }
    SoLoudController().soLoudFFI.busAnnexSound(busId, handle.id);
  }

  /// Get the number of voices currently playing through this bus.
  ///
  /// Returns the active voice count, or 0 if the bus is not found on not ready.
  int getActiveVoiceCount() {
    if (!isActive) {
      // _log.warning('bus $busId is already disposed');
      return 0;
    }
    return SoLoudController().soLoudFFI.busGetActiveVoiceCount(busId);
  }
}
