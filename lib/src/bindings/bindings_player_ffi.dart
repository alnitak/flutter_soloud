// Hand-written wrapper around the ffigen-generated @Native bindings in
// `package:flutter_soloud/src/bindings/flutter_soloud_ffigen.dart` (generated
// from `src/bindings.h` — regenerate with
// `dart run ffigen --config ffigen.yaml`).
// ignore_for_file: avoid_positional_boolean_parameters,require_trailing_commas
// ignore_for_file: omit_local_variable_types,public_member_api_docs

import 'dart:async';
import 'dart:ffi' as ffi;
import 'dart:isolate';
import 'dart:typed_data';
import 'dart:ui' as ui;

import 'package:ffi/ffi.dart';
import 'package:flutter_soloud/src/audio_visualization_data.dart';
import 'package:flutter_soloud/src/bindings/bindings_player.dart';
import 'package:flutter_soloud/src/bindings/darwin_engine_lifecycle.dart';
import 'package:flutter_soloud/src/bindings/flutter_soloud_ffigen.dart'
    as native;
import 'package:flutter_soloud/src/bindings/native_metadata_ffi.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_soloud/src/exceptions/exceptions.dart';
import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/helpers/playback_device.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:logging/logging.dart';
import 'package:meta/meta.dart';

typedef OnMetadataCallbackTFunction = void Function(NativeAudioMetadata);

typedef OnAudioDurationCallbackTFunction = void Function(double duration);

typedef OnMoreDataIsNeededCallbackTFunction = void Function(int offset);

final class _BufferStreamNativeCallbacks {
  _BufferStreamNativeCallbacks({
    this.onBuffering,
    this.onMetadata,
    this.onMoreDataIsNeeded,
    this.onAudioDuration,
  });

  final ffi.NativeCallable<native.dartOnBufferingCallback_tFunction>?
  onBuffering;
  final ffi.NativeCallable<native.dartOnMetadataCallback_tFunction>? onMetadata;
  final ffi.NativeCallable<native.dartOnMoreDataIsNeededCallback_tFunction>?
  onMoreDataIsNeeded;
  final ffi.NativeCallable<native.dartOnAudioDurationCallback_tFunction>?
  onAudioDuration;

  bool get hasCallbacks =>
      onBuffering != null ||
      onMetadata != null ||
      onMoreDataIsNeeded != null ||
      onAudioDuration != null;

  void close() {
    onBuffering?.close();
    onMetadata?.close();
    onMoreDataIsNeeded?.close();
    onAudioDuration?.close();
  }
}

final class _IsolateLifecycleToken implements ffi.Finalizable {}

/// FFI bindings to SoLoud
@internal
class FlutterSoLoudFfi extends FlutterSoLoud {
  static final Logger _log = Logger('flutter_soloud.FlutterSoLoudFfi');

  /// Sentinel used where no FlutterEngine lifecycle is available. Must match
  /// `kNoEngineId` in `src/bindings.cpp`.
  static const int noEngineId = -1;

  /// The FlutterEngine that owns this isolate, or [noEngineId] where the
  /// embedder does not expose one.
  ///
  /// Native code uses it to decide whether a detaching or hot-restarting
  /// FlutterEngine owns the registered callables and the native engine, and the
  /// Android plugin passes the same value down from
  /// `FlutterEngine.getEngineId()`.
  ///
  /// It must be read on the isolate the engine runs on:
  /// `PlatformDispatcher.instance.engineId` is set through an engine hook that
  /// only fires there, so a worker isolate would see `null`. Both call sites
  /// ([prepareEngineInit] and [setDartEventCallbacks]) run on that isolate,
  /// before any work is handed to `Isolate.run`.
  static int get currentEngineId =>
      ui.PlatformDispatcher.instance.engineId ?? noEngineId;

  // ////////////////////////////////////////////////
  // Callbacks impl
  // ////////////////////////////////////////////////

  ffi.NativeCallable<native.dartVoiceEndedCallback_tFunction>?
  nativeVoiceEndedCallable;
  ffi.NativeCallable<native.dartFileLoadedCallback_tFunction>?
  nativeFileLoadedCallable;
  ffi.NativeCallable<native.dartStateChangedCallback_tFunction>?
  nativeStateChangedCallable;

  /// Receives this isolate's capture packet tokens. A port rather than a
  /// NativeCallable: the capture can outlive this isolate, and posting to a
  /// closed port fails where calling a deleted callable aborts the VM.
  RawReceivePort? _mixerOutputPort;

  ffi.NativeCallable<native.dartVisualizationCallback_tFunction>?
  nativeVisualizationCallable;

  void Function(int sourceId, AudioVisualizationData data)?
  _visualizationCallback;

  /// Controller that fires whenever new mixer output data is available.
  ///
  /// Each event owns its bytes and stays valid after capture stops.
  late final StreamController<Uint8List> mixerOutputDataAvailableController =
      StreamController.broadcast();

  /// Stream of owned mixer output chunks.
  Stream<Uint8List> get mixerOutputDataAvailableEvents =>
      mixerOutputDataAvailableController.stream;

  final Map<int, _BufferStreamNativeCallbacks> _bufferStreamNativeCallables =
      {};

  void _disposeBufferStreamCallbacks(SoundHash soundHash) {
    _bufferStreamNativeCallables.remove(soundHash.hash)?.close();
  }

  void _disposeAllBufferStreamCallbacks() {
    for (final callbacks in _bufferStreamNativeCallables.values) {
      callbacks.close();
    }
    _bufferStreamNativeCallables.clear();
  }

  /// Wraps [onMetadata] for the native side, which passes a pointer to the
  /// metadata that is freed here once [onMetadata] has read it.
  void Function(ffi.Pointer<native.AudioMetadataFFI>) _metadataListener(
    OnMetadataCallbackTFunction onMetadata,
  ) => (metadata) {
    try {
      onMetadata(metadata.cast<NativeAudioMetadata>().ref);
    } finally {
      nativeFree(metadata.cast<ffi.Void>());
    }
  };

  void _voiceEndedCallback(int handle, double position) {
    voiceEndedEventController.add((
      handle: handle,
      position: position.toDuration(),
    ));
  }

  ///
  void _fileLoadedCallback(
    ffi.Pointer<ffi.UnsignedInt> error,
    ffi.Pointer<ffi.Char> completeFileName,
    ffi.Pointer<ffi.UnsignedInt> hash,
    ffi.Pointer<ffi.Uint64> counter,
  ) {
    _log.finest(
      () =>
          'FILE LOADED EVENT error: ${PlayerErrors.values[error.value].name}  '
          'hash: ${hash.value}  '
          'file: ${completeFileName.cast<Utf8>().toDartString()}  '
          'counter: ${counter.value}',
    );
    final result = <String, dynamic>{
      'error': error.value,
      'completeFileName': completeFileName.cast<Utf8>().toDartString(),
      'hash': hash.value,
      'counter': counter.value,
    };
    fileLoadedEventsController.add(result);
    // Must free a pointer made on cpp. On Windows this must be freed
    // there and cannot use `calloc.free(...)`
    nativeFree(error.cast<ffi.Void>());
    nativeFree(completeFileName.cast<ffi.Void>());
    nativeFree(hash.cast<ffi.Void>());
    nativeFree(counter.cast<ffi.Void>());
  }

  void _stateChangedCallback(ffi.Pointer<ffi.UnsignedInt> state) {
    final s = PlayerStateNotification.values[state.value];
    // Must free a pointer made on cpp. On Windows this must be freed
    // there and cannot use `calloc.free(state)`
    nativeFree(state.cast<ffi.Void>());
    _log.finest(() => 'STATE CHANGED EVENT state: $s');
    stateChangedController.add(s);
  }

  /// [message] is a native packet token, not memory to read: this runs later
  /// than the notification, when the capture may have moved on to its next
  /// chunk or been restarted. Claiming the packet hands over an owned copy of
  /// its bytes, and acknowledges a threshold-mode packet's bytes in the ring,
  /// so it is claimed even when nobody listens.
  void _mixerOutputPortMessage(Object? message) {
    if (message is! int || message == 0) return;
    final token = ffi.Pointer<ffi.UnsignedChar>.fromAddress(message);
    final captureId = calloc<ffi.UnsignedInt>();
    final claimed = calloc<ffi.Size>();
    final bytes = native.takeMixerOutputPacket(token, captureId, claimed);
    try {
      // A packet of another capture -- one that was stopped, or started by
      // another isolate -- is not this stream's data.
      if (bytes == ffi.nullptr || captureId.value != _mixerCaptureId) {
        return;
      }
      if (mixerOutputDataAvailableController.hasListener ||
          mixerOutputChunkController.hasListener) {
        final copy = Uint8List.fromList(
          bytes.cast<ffi.Uint8>().asTypedList(claimed.value),
        );
        if (mixerOutputDataAvailableController.hasListener) {
          mixerOutputDataAvailableController.add(copy);
        }
        if (mixerOutputChunkController.hasListener) {
          mixerOutputChunkController.add(copy);
        }
      }
    } finally {
      nativeFree(bytes.cast<ffi.Void>());
      calloc
        ..free(captureId)
        ..free(claimed);
    }
  }

  /// [data] is a native copy of the packet: [channelCount] wave windows of
  /// [waveSamples] floats followed by [channelCount] FFT windows of
  /// [fftSamples] floats. Handing it back frees it and lets [sourceId] send
  /// its next packet, which it holds back until then.
  void _visualizationDataCallback(
    int sourceId,
    int channelCount,
    ffi.Pointer<ffi.Float> data,
    int waveSamples,
    int fftSamples,
  ) {
    if (data == ffi.nullptr) return;
    try {
      final callback = _visualizationCallback;
      if (callback == null) return;

      final packet = data.asTypedList(
        channelCount * (waveSamples + fftSamples),
      );
      final fftStart = channelCount * waveSamples;
      callback(
        sourceId,
        AudioVisualizationData(
          channelCount: channelCount,
          wave: [
            for (var c = 0; c < channelCount && waveSamples > 0; c++)
              packet.sublist(c * waveSamples, (c + 1) * waveSamples),
          ],
          fft: [
            for (var c = 0; c < channelCount && fftSamples > 0; c++)
              packet.sublist(
                fftStart + c * fftSamples,
                fftStart + (c + 1) * fftSamples,
              ),
          ],
        ),
      );
    } finally {
      native.visualizationPacketDone(data);
    }
  }

  @override
  void setVisualizationCallback(
    void Function(int sourceId, AudioVisualizationData data)? callback,
  ) {
    _visualizationCallback = callback;
    if (callback != null) {
      _registerVisualizationCallback();
    }
  }

  void _registerVisualizationCallback() {
    nativeVisualizationCallable ??=
        ffi.NativeCallable<native.dartVisualizationCallback_tFunction>.listener(
          _visualizationDataCallback,
        );
    native.setVisualizationCallbackForEngine(
      nativeVisualizationCallable!.nativeFunction,
      currentEngineId,
    );
  }

  @override
  void disposeNativeCallables() {
    if (_lifecycleToken != null) {
      _isolateFinalizer.detach(_lifecycleToken!);
      _lifecycleToken = null;
    }
    _disposeAllBufferStreamCallbacks();
    nativeVoiceEndedCallable?.close();
    nativeVoiceEndedCallable = null;
    nativeFileLoadedCallable?.close();
    nativeFileLoadedCallable = null;
    nativeStateChangedCallable?.close();
    nativeStateChangedCallable = null;
    _mixerOutputPort?.close();
    _mixerOutputPort = null;
    nativeVisualizationCallable?.close();
    nativeVisualizationCallable = null;
  }

  @override
  void clearDartCallbackRegistrations() {
    native.clearDartCallbackRegistrations();
  }

  @override
  Future<void> setDartEventCallbacks() async {
    // Create a NativeCallable for the Dart functions
    nativeVoiceEndedCallable =
        ffi.NativeCallable<native.dartVoiceEndedCallback_tFunction>.listener(
          _voiceEndedCallback,
        );
    nativeFileLoadedCallable =
        ffi.NativeCallable<native.dartFileLoadedCallback_tFunction>.listener(
          _fileLoadedCallback,
        );
    nativeStateChangedCallable =
        ffi.NativeCallable<native.dartStateChangedCallback_tFunction>.listener(
          _stateChangedCallback,
        );
    nativeVisualizationCallable ??=
        ffi.NativeCallable<native.dartVisualizationCallback_tFunction>.listener(
          _visualizationDataCallback,
        );

    native.setDartEventCallback(
      nativeVoiceEndedCallable!.nativeFunction,
      nativeFileLoadedCallable!.nativeFunction,
      nativeStateChangedCallable!.nativeFunction,
      currentEngineId,
    );
    native.setVisualizationCallbackForEngine(
      nativeVisualizationCallable!.nativeFunction,
      currentEngineId,
    );

    if (_lifecycleToken != null) {
      _isolateFinalizer.detach(_lifecycleToken!);
    }
    _lifecycleToken = _IsolateLifecycleToken();
    _isolateFinalizer.attach(
      _lifecycleToken!,
      ffi.Pointer.fromAddress(currentEngineId),
      detach: _lifecycleToken,
    );
  }

  @override
  void registerMixerOutputCallback() {
    // Only prepares this isolate's port. Native code publishes it when, and
    // only if, this isolate's start is admitted: a start that is refused, or
    // never made, must not take a running capture's packets over.
    _mixerOutputPort ??= RawReceivePort(
      _mixerOutputPortMessage,
      'flutter_soloud mixer output',
    );
  }

  late final ffi.NativeFinalizer _isolateFinalizer = ffi.NativeFinalizer(
    ffi.Native.addressOf(native.retireDartCallbacksFinalizer),
  );
  _IsolateLifecycleToken? _lifecycleToken;

  // ////////////////////////////////////////////////
  // Mixer output capture bindings
  // ////////////////////////////////////////////////

  /// The capture this isolate started, whose packets it emits.
  int? _mixerCaptureId;

  @override
  PlayerErrors startMixerOutputCapture(
    MixerOutputFormat format,
    int sampleRate,
    int channels,
    int bufferSizeBytes,
    int notificationThresholdBytes,
    int chunkPCMFrames,
  ) {
    // Called from whichever isolate owns the capture, including a worker one
    // via `SoLoudIsolate.startMixerOutputStream()`. On a worker,
    // [currentEngineId] is the no-engine sentinel and native code joins the
    // port to whatever registration is live; with none live (the engine was
    // never initialized, has been deinitialized, or its FlutterEngine is
    // being destroyed) the start is refused with backendNotInited.
    registerMixerOutputCallback();
    final captureId = calloc<ffi.UnsignedInt>();
    try {
      final ret = native.startMixerCaptureOnPort(
        format.value,
        sampleRate,
        channels,
        bufferSizeBytes,
        notificationThresholdBytes,
        chunkPCMFrames,
        captureId,
        ffi.NativeApi.initializeApiDLData,
        ffi.NativePort(_mixerOutputPort!.sendPort).nativePort,
        currentEngineId,
      );
      if (ret == native.PlayerErrors.noError) {
        _mixerCaptureId = captureId.value;
      } else if (_mixerCaptureId == null) {
        _mixerOutputPort?.close();
        _mixerOutputPort = null;
      }
      return PlayerErrors.values[ret.value];
    } finally {
      calloc.free(captureId);
    }
  }

  /// What the last stop of this isolate's own capture collected for its
  /// stream, until [takeStoppedMixerOutput] hands it over.
  List<Uint8List> _stoppedMixerOutput = const [];

  @override
  void stopMixerOutputCapture({bool onlyOwned = false}) {
    final id = _mixerCaptureId;
    _mixerCaptureId = null;
    if (id != null) {
      // Native code compares the ids under the capture lifecycle lock: a
      // capture another isolate started since this one was stopped keeps
      // running. Only such a stop replaces what an earlier one collected:
      // the stream manager's stop after SoLoud.deinit() stopped the capture
      // finds no capture of its own and must still deliver that output.
      _stoppedMixerOutput = _stopAndDrainMixerCapture(id);
    }
    if (!onlyOwned) {
      native.stopMixerCapture();
    }
    // An open port keeps this isolate alive. Native code discards what is
    // posted to it once closed, and the next start what it was sent but
    // never handled. The packets it was sent for this capture have just
    // been drained.
    _mixerOutputPort?.close();
    _mixerOutputPort = null;
  }

  List<Uint8List> _stopAndDrainMixerCapture(int captureId) {
    final chunkBytes = calloc<ffi.Size>();
    final length = calloc<ffi.Size>();
    var bytes = ffi.nullptr.cast<ffi.UnsignedChar>();
    try {
      bytes = native.stopMixerCaptureAndDrain(captureId, chunkBytes, length);
      if (bytes == ffi.nullptr) return const [];
      return splitStoppedMixerOutput(
        Uint8List.fromList(bytes.cast<ffi.Uint8>().asTypedList(length.value)),
        chunkBytes.value,
      );
    } finally {
      if (bytes != ffi.nullptr) nativeFree(bytes.cast<ffi.Void>());
      calloc
        ..free(chunkBytes)
        ..free(length);
    }
  }

  @override
  List<Uint8List> takeStoppedMixerOutput() {
    final stopped = _stoppedMixerOutput;
    _stoppedMixerOutput = const [];
    return stopped;
  }

  @override
  bool isMixerOutputCaptureRunning() {
    return native.isMixerCaptureRunning() != 0;
  }

  @override
  bool isCurrentMixerOutputCapture() {
    final id = _mixerCaptureId;
    return id != null &&
        native.isMixerCaptureRunning() != 0 &&
        native.getMixerCaptureId() == id;
  }

  @override
  int getMixerOutputBufferSize() {
    return native.getMixerCaptureBufferSize();
  }

  @override
  int getMixerOutputAvailableBytes() {
    return native.getMixerCaptureAvailableBytes();
  }

  @override
  int getMixerOutputReadOffset() {
    return native.getMixerCaptureReadOffset();
  }

  @override
  void advanceMixerOutputReadPosition(int bytes) {
    native.advanceMixerCaptureReadPosition(bytes);
  }

  int getMixerOutputBufferPointer() {
    return native.getMixerCaptureBufferPointer().address;
  }

  @override
  Uint8List copyMixerOutputBuffer(int offset, int length) {
    if (length <= 0) {
      return Uint8List(0);
    }
    final ptr = native.getMixerCaptureBufferPointer();
    if (ptr == ffi.nullptr) {
      return Uint8List(0);
    }
    return Uint8List.fromList(
      (ptr + offset).cast<ffi.Uint8>().asTypedList(length),
    );
  }

  @override
  Uint8List getMixerOutputWavHeader() {
    final ptr = native.getMixerOutputWavHeader();
    if (ptr == ffi.nullptr) {
      return Uint8List(0);
    }
    final bytes = Uint8List.fromList(ptr.cast<ffi.Uint8>().asTypedList(44));
    nativeFree(ptr.cast<ffi.Void>());
    return bytes;
  }

  // ////////////////////////////////////////////////
  // Navtive bindings
  // ////////////////////////////////////////////////

  @override
  bool areXiphLibsAvailable() {
    return native.areXiphLibsAvailable();
  }

  /// When allocating memory in C code, more attention must be given when
  /// we are on Windows OS. It's not good to call `calloc.free()` because
  /// Windows could use different allocating methods for this and the same
  /// must be used freeing it. `calloc.free()` use the standard `free()` and
  /// doesn't have problems using it in other OSes.
  void nativeFree(ffi.Pointer<ffi.Void> pointer) {
    return native.nativeFree(pointer);
  }

  @override
  FutureOr<PlayerErrors> initEngine(
    int deviceId,
    int sampleRate,
    int bufferSize,
    Channels channels,
    bool lowLatency, {
    int devicePeriodFrames = 0,
    int renderAheadFrames = 0,
  }) async {
    // Run the blocking native engine/device initialization off the UI isolate
    // so it does not freeze the app (it can take seconds on Android/AAudio,
    // tripping the ANR watchdog — see #481). @Native external functions can
    // be called from any isolate, so the worker calls the generated binding
    // directly.
    final channelCount = channels.count;
    final lowLatencyValue = lowLatency ? 1 : 0;
    final result = await Isolate.run(
      () => native.initEngine(
        deviceId,
        sampleRate,
        bufferSize,
        channelCount,
        lowLatencyValue,
        devicePeriodFrames,
        renderAheadFrames,
      ),
    );
    return PlayerErrors.values[result.value];
  }

  @override
  void setAndroidAAudioAttributes(int attributes) {
    native.setAndroidAAudioAttributes(attributes);
  }

  @override
  Future<PlayerErrors> setLinuxAudioBackend(LinuxAudioBackend backend) async {
    final ret = await Isolate.run(
      () => native.setLinuxAudioBackend(backend.value),
    );
    return PlayerErrors.values[ret.value];
  }

  @override
  void setAudioDeviceIdleTimeout(Duration? timeout) {
    // Map the Dart Duration to the native signed-millisecond convention: null
    // (keep alive indefinitely) -> -1, and any finite duration to its
    // milliseconds, clamping negatives to 0 so only null means indefinite.
    final int timeoutMs = timeout == null
        ? -1
        : (timeout.inMilliseconds < 0 ? 0 : timeout.inMilliseconds);
    // The native call stores the policy and posts any required lifecycle
    // request. It does not start/stop the device or inspect SoLoud voice state
    // inline.
    native.setAudioDeviceIdleTimeout(timeoutMs);
  }

  /// The last output-device operation asked for, which the next one waits
  /// for (see [_runDeviceOperation]).
  Future<void> _deviceOperations = Future<void>.value();

  /// Runs [operation], a blocking native call on the output device, on a
  /// worker isolate, after the device operations asked for before it.
  ///
  /// Each operation gets its own short-lived isolate, and isolates do not
  /// start in the order they were spawned. Without the queue, a stop
  /// followed at once by a start could reach the native side as a start (a
  /// no-op, the device is running) followed by the stop, and leave the
  /// device stopped. The native side serializes the operations, but in the
  /// order they arrive.
  Future<R> _runDeviceOperation<R>(R Function() operation) {
    final result = _deviceOperations.then((_) => Isolate.run(operation));
    // A failed operation must not hold the ones after it.
    _deviceOperations = result.then<void>((_) {}, onError: (Object _) {});
    return result;
  }

  @override
  Future<PlayerErrors> stopAudioDevice({bool force = false}) async {
    // Run the blocking native ma_device_stop() off the UI isolate.
    final ret = await _runDeviceOperation(
      () => native.stopAudioDevice(force ? 1 : 0),
    );
    return PlayerErrors.values[ret.value];
  }

  @override
  Future<PlayerErrors> startAudioDevice() async {
    // Run the blocking native ma_device_start() off the UI isolate so the app
    // stays responsive (it can take tens of ms while the OS restarts the
    // device).
    final ret = await _runDeviceOperation(native.startAudioDevice);
    return PlayerErrors.values[ret.value];
  }

  @override
  AudioDeviceState getAudioDeviceState() {
    // Reading the device state is a cheap, non-blocking atomic load, so call
    // it directly on the UI isolate.
    return AudioDeviceState.fromValue(native.getAudioDeviceState().value);
  }

  /// Test-only interruption injection through the native notification path.
  void debugTriggerAudioInterruption({required bool began}) {
    native.debugTriggerAudioInterruption(began ? 1 : 0);
  }

  @override
  Future<PlayerErrors> changeDevice(int deviceId) async {
    final ret = await _runDeviceOperation(() => native.changeDevice(deviceId));
    return PlayerErrors.values[ret.value];
  }

  @override
  List<PlaybackDevice> listPlaybackDevices() {
    const capacity = 255;
    final deviceNames = calloc<ffi.Pointer<ffi.Char>>(capacity);
    final deviceIds = calloc<ffi.Pointer<ffi.Int>>(capacity);
    final deviceIsDefault = calloc<ffi.Pointer<ffi.Int>>(capacity);
    final nDevices = calloc<ffi.Int>();
    try {
      native.listPlaybackDevicesBounded(
        deviceNames,
        deviceIds,
        deviceIsDefault,
        nDevices,
        capacity,
      );
      final ndev = nDevices.value;
      final ret = <PlaybackDevice>[];
      for (var i = 0; i < ndev; i++) {
        final s = deviceNames[i].cast<Utf8>().toDartString();
        ret.add(
          PlaybackDevice(deviceIds[i].value, deviceIsDefault[i].value == 1, s),
        );
      }
      return ret;
    } finally {
      // The entries are allocated in C, so they are freed there: freeing them
      // from Dart does not work on Windows.
      native.freeListPlaybackDevices(
        deviceNames,
        deviceIds,
        deviceIsDefault,
        nDevices.value,
      );
      calloc
        ..free(deviceNames)
        ..free(deviceIds)
        ..free(deviceIsDefault)
        ..free(nDevices);
    }
  }

  @override
  Future<int> getPlaybackDeviceSampleRate(int deviceId) {
    // Off the UI isolate: where the backend opens the device to read its
    // rate the call blocks, on Android for 60 to 190 ms and for up to 500 ms
    // with a listed device (Galaxy S22 Ultra). It only reads, so it does not
    // wait in the queue of the device operations (see [_runDeviceOperation]):
    // the native side serializes it with them.
    return Isolate.run(() => native.getPlaybackDeviceSampleRate(deviceId));
  }

  void freeListPlaybackDevices(
    ffi.Pointer<ffi.Pointer<ffi.Char>> devicesName,
    ffi.Pointer<ffi.Pointer<ffi.Int>> deviceId,
    ffi.Pointer<ffi.Pointer<ffi.Int>> isDefault,
    int nDevices,
  ) {
    return native.freeListPlaybackDevices(
      devicesName,
      deviceId,
      isDefault,
      nDevices,
    );
  }

  @override
  void deinit() {
    _freeRealtimeScratch();
    return native.dispose();
  }

  @override
  Future<void> deinitAsync() async {
    _freeRealtimeScratch();
    await Isolate.run(native.dispose);
  }

  @override
  void prepareEngineInit() => native.prepareEngineInit(currentEngineId);

  @override
  bool get usesAsyncEnginePrepare => DarwinEngineLifecycle.isSupported;

  @override
  Future<void> prepareEngineInitAsync() async {
    final engineId = currentEngineId;

    // Read before the request goes out: `deinit()` can run while this is
    // suspended, and the claim must not land on the far side of the teardown
    // that superseded it. Native refuses a request whose epoch has moved.
    final shutdownEpoch = native.currentEngineShutdownEpoch();

    final result = await _iosEngineLifecycle.prepareEngineInit(
      engineId,
      shutdownEpoch,
    );

    switch (result) {
      case DarwinEnginePrepareResult.claimed:
        return;
      case DarwinEnginePrepareResult.unavailable:
        // Nothing was sent, so nothing was claimed: claim directly, exactly as
        // every other platform does. Automatic teardown is simply not armed.
        native.prepareEngineInit(engineId);
      case DarwinEnginePrepareResult.refused:
        // Either the platform said no, or a sent request's outcome is unknown.
        // Claiming again here could take the claim a second time on top of one
        // the platform may already have committed.
        throw const SoLoudInitializationStoppedByDeinitException();
    }
  }

  static const DarwinEngineLifecycle _iosEngineLifecycle =
      DarwinEngineLifecycle();

  @override
  void requestEngineShutdown() => native.requestEngineShutdown();

  @override
  bool isInited() {
    return native.isInited() == 1;
  }

  /// After loading the file, the [_fileLoadedCallback] will call the
  /// Dart function defined with [setDartEventCallbacks] which gives back
  /// the error and the new hash.
  @override
  void loadFile(String completeFileName, LoadMode mode, int counter) {
    final ffi.Pointer<Utf8> cString = completeFileName.toNativeUtf8();
    native.loadFile(cString.cast<ffi.Char>(), mode == LoadMode.memory, counter);
    calloc.free(cString);
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) loadMem(
    String uniqueName,
    Uint8List buffer,
    LoadMode mode,
  ) {
    // The native loader copies what it keeps, so the bytes are only lent for
    // the call: free them, whatever happens.
    final hash = calloc<ffi.UnsignedInt>();
    var bytes = ffi.nullptr.cast<ffi.Uint8>();
    var name = ffi.nullptr.cast<Utf8>();
    try {
      bytes = calloc<ffi.Uint8>(buffer.length);
      bytes.asTypedList(buffer.length).setAll(0, buffer);
      name = uniqueName.toNativeUtf8();
      final e = native.loadMem(
        name.cast<ffi.Char>(),
        bytes.cast<ffi.UnsignedChar>(),
        buffer.length,
        mode == LoadMode.memory ? 1 : 0,
        hash,
      );
      return (
        error: PlayerErrors.values[e.value],
        soundHash: SoundHash.fromValue(hash.value),
      );
    } finally {
      malloc.free(name);
      calloc
        ..free(bytes)
        ..free(hash);
    }
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) joinTwoSources(
    String uniqueName,
    Uint8List bufferLeft,
    Uint8List bufferRight,
  ) {
    final ffi.Pointer<ffi.UnsignedInt> hash = calloc(
      ffi.sizeOf<ffi.UnsignedInt>(),
    );
    final ffi.Pointer<ffi.Uint8> bufferLeftPtr = calloc(bufferLeft.length);
    for (var i = 0; i < bufferLeft.length; i++) {
      bufferLeftPtr[i] = bufferLeft[i];
    }
    final ffi.Pointer<ffi.Uint8> bufferRightPtr = calloc(bufferRight.length);
    for (var i = 0; i < bufferRight.length; i++) {
      bufferRightPtr[i] = bufferRight[i];
    }

    final ffi.Pointer<Utf8> cString = uniqueName.toNativeUtf8();
    final e = native.joinTwoSources(
      cString.cast<ffi.Char>(),
      bufferLeftPtr.cast<ffi.UnsignedChar>(),
      bufferRightPtr.cast<ffi.UnsignedChar>(),
      bufferLeft.length,
      bufferRight.length,
      hash,
    );
    final soundHash = SoundHash.fromValue(hash.value);
    final ret = (error: PlayerErrors.values[e.value], soundHash: soundHash);
    calloc
      ..free(hash)
      ..free(bufferLeftPtr)
      ..free(bufferRightPtr)
      ..free(cString);
    return ret;
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) setBufferStream(
    int maxBufferSize,
    BufferingType bufferingType,
    double bufferingTimeNeeds,
    int sampleRate,
    int channels,
    int format,
    OnBufferingCallbackTFunction? onBuffering,
    OnMetadataCallbackTFunction? onMetadata,
  ) {
    final nativeCallbacks = _BufferStreamNativeCallbacks(
      onBuffering: onBuffering == null
          ? null
          : ffi.NativeCallable<
              native.dartOnBufferingCallback_tFunction
            >.listener(onBuffering),
      onMetadata: onMetadata == null
          ? null
          : ffi.NativeCallable<
              native.dartOnMetadataCallback_tFunction
            >.listener(_metadataListener(onMetadata)),
    );

    final ffi.Pointer<ffi.UnsignedInt> hash = calloc(
      ffi.sizeOf<ffi.UnsignedInt>(),
    );
    final e = native.setBufferStream(
      hash,
      maxBufferSize,
      bufferingType.index,
      bufferingTimeNeeds,
      sampleRate,
      channels,
      format,
      nativeCallbacks.onBuffering?.nativeFunction ?? ffi.nullptr,
      nativeCallbacks.onMetadata?.nativeFunction ?? ffi.nullptr,
    );
    final soundHash = SoundHash.fromValue(hash.value);
    final ret = (error: PlayerErrors.values[e.value], soundHash: soundHash);
    if (ret.error == PlayerErrors.noError && nativeCallbacks.hasCallbacks) {
      _bufferStreamNativeCallables[soundHash.hash] = nativeCallbacks;
    } else {
      nativeCallbacks.close();
    }
    calloc.free(hash);
    return ret;
  }

  @override
  PlayerErrors resetBufferStream(SoundHash soundHash) {
    final e = native.resetBufferStream(soundHash.hash);
    return PlayerErrors.values[e.value];
  }

  @override
  Future<({int sampleRate, int channels, Float32List samples})?>
  decodeAudioDataWeb(Uint8List bytes) async => null;

  @override
  ({PlayerErrors error, double value}) getStreamTimeConsumed(
    SoundHash soundHash,
  ) {
    final ffi.Pointer<ffi.Float> paramValue = calloc();
    final error = native.getStreamTimeConsumed(soundHash.hash, paramValue);
    final ret = paramValue.value;
    calloc.free(paramValue);
    return (error: PlayerErrors.values[error.value], value: ret);
  }

  @override
  PlayerErrors setBufferIcyMetaInt(SoundHash soundHash, int icyMetaInt) {
    final e = native.setBufferIcyMetaInt(soundHash.hash, icyMetaInt);
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors addPullBufferDataStream(
    int hash,
    Uint8List audioChunk, {
    int? offset,
  }) {
    final ffi.Pointer<ffi.Uint8> audioChunkPtr = calloc(audioChunk.length);
    audioChunkPtr.asTypedList(audioChunk.length).setAll(0, audioChunk);
    final e = native.addPullBufferDataStream(
      hash,
      audioChunkPtr.cast<ffi.UnsignedChar>(),
      audioChunk.length,
      // The bits of -1 are UINT64_MAX, the offset that appends.
      offset ?? -1,
    );
    calloc.free(audioChunkPtr);
    return PlayerErrors.values[e.value];
  }

  @override
  ({PlayerErrors error, double startTime, double endTime})
  getPullBufferTimeRange(int hash) {
    final startTimePtr = calloc<ffi.Double>();
    final endTimePtr = calloc<ffi.Double>();
    final e = native.getPullBufferTimeRange(hash, startTimePtr, endTimePtr);
    final result = (
      error: PlayerErrors.values[e.value],
      startTime: startTimePtr.value,
      endTime: endTimePtr.value,
    );
    calloc
      ..free(startTimePtr)
      ..free(endTimePtr);
    return result;
  }

  @override
  PlayerErrors addAudioDataStream(int hash, Uint8List audioChunk) {
    final ffi.Pointer<ffi.Uint8> audioChunkPtr = calloc(audioChunk.length);
    audioChunkPtr.asTypedList(audioChunk.length).setAll(0, audioChunk);
    final e = native.addAudioDataStream(
      hash,
      audioChunkPtr.cast<ffi.UnsignedChar>(),
      audioChunk.length,
    );
    calloc.free(audioChunkPtr);
    return PlayerErrors.values[e.value];
  }

  @override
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
  ) {
    final nativeCallbacks = _BufferStreamNativeCallbacks(
      onBuffering: onBuffering == null
          ? null
          : ffi.NativeCallable<
              native.dartOnBufferingCallback_tFunction
            >.listener(onBuffering),
      onMetadata: onMetadata == null
          ? null
          : ffi.NativeCallable<
              native.dartOnMetadataCallback_tFunction
            >.listener(_metadataListener(onMetadata)),
      onMoreDataIsNeeded: onMoreDataIsNeeded == null
          ? null
          : ffi.NativeCallable<
              native.dartOnMoreDataIsNeededCallback_tFunction
            >.listener((int offset) => onMoreDataIsNeeded(offset)),
      onAudioDuration: onAudioDuration == null
          ? null
          : ffi.NativeCallable<
              native.dartOnAudioDurationCallback_tFunction
            >.listener((double duration) => onAudioDuration(duration)),
    );

    final ffi.Pointer<ffi.UnsignedInt> hash = calloc(
      ffi.sizeOf<ffi.UnsignedInt>(),
    );
    final e = native.setPullBufferStream(
      hash,
      bufferSizeBytes,
      bufferTriggerPosition,
      sampleRate,
      channels,
      format,
      audioSizeBytes,
      nativeCallbacks.onBuffering?.nativeFunction ?? ffi.nullptr,
      nativeCallbacks.onMetadata?.nativeFunction ?? ffi.nullptr,
      nativeCallbacks.onMoreDataIsNeeded?.nativeFunction ?? ffi.nullptr,
      nativeCallbacks.onAudioDuration?.nativeFunction ?? ffi.nullptr,
    );
    final soundHash = SoundHash.fromValue(hash.value);
    final ret = (error: PlayerErrors.values[e.value], soundHash: soundHash);
    if (ret.error == PlayerErrors.noError && nativeCallbacks.hasCallbacks) {
      _bufferStreamNativeCallables[soundHash.hash] = nativeCallbacks;
    } else {
      nativeCallbacks.close();
    }
    calloc.free(hash);
    return ret;
  }

  @override
  PlayerErrors resetPullBufferStream(SoundHash soundHash) {
    final e = native.resetPullBufferStream(soundHash.hash);
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors setDataIsEnded(SoundHash soundHash) {
    final e = native.setDataIsEnded(soundHash.hash);
    return PlayerErrors.values[e.value];
  }

  @override
  ({PlayerErrors error, int sizeInBytes}) getBufferSize(SoundHash soundHash) {
    final ffi.Pointer<ffi.UnsignedInt> size = calloc(
      ffi.sizeOf<ffi.UnsignedInt>(),
    );
    final e = native.getBufferSize(soundHash.hash, size);
    final ret = (error: PlayerErrors.values[e.value], sizeInBytes: size.value);
    calloc.free(size);
    return ret;
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) loadWaveform(
    WaveForm waveform,
    bool superWave,
    double scale,
    double detune,
  ) {
    final ffi.Pointer<ffi.UnsignedInt> h = calloc(
      ffi.sizeOf<ffi.UnsignedInt>(),
    );
    final e = native.loadWaveform(waveform.index, superWave, scale, detune, h);
    final soundHash = SoundHash.fromValue(h.value);
    final ret = (error: PlayerErrors.values[e.value], soundHash: soundHash);
    calloc.free(h);
    return ret;
  }

  @override
  void setWaveformScale(SoundHash hash, double newScale) {
    return native.setWaveformScale(hash.hash, newScale);
  }

  @override
  void setWaveformDetune(SoundHash hash, double newDetune) {
    return native.setWaveformDetune(hash.hash, newDetune);
  }

  @override
  void setWaveformFreq(SoundHash hash, double newFreq) {
    return native.setWaveformFreq(hash.hash, newFreq);
  }

  @override
  void setWaveformSuperWave(SoundHash hash, int superwave) {
    return native.setSuperWave(hash.hash, superwave != 0);
  }

  @override
  void setWaveform(SoundHash hash, WaveForm newWaveform) {
    return native.setWaveform(hash.hash, newWaveform.index);
  }

  @override
  ({PlayerErrors error, SoundHandle handle}) speechText(String textToSpeech) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<Utf8> cString = textToSpeech.toNativeUtf8();
    try {
      final e = native.speechText(cString.cast<ffi.Char>(), handle);
      return (
        error: PlayerErrors.values[e.value],
        handle: SoundHandle(handle.value),
      );
    } finally {
      calloc
        ..free(cString)
        ..free(handle);
    }
  }

  @override
  PlayerErrors pauseSwitch(SoundHandle handle) {
    return PlayerErrors.values[native.pauseSwitch(handle.id).value];
  }

  @override
  PlayerErrors setPause(
    SoundHandle handle,
    int pause, {
    Duration fade = Duration.zero,
  }) {
    if (fade == Duration.zero) {
      return PlayerErrors.values[native.setPause(handle.id, pause != 0).value];
    }
    return PlayerErrors.values[native
        .setPauseWithFade(handle.id, pause, fade.toDouble())
        .value];
  }

  @override
  bool getPause(SoundHandle handle) {
    return native.getPause(handle.id) == 1;
  }

  @override
  PlayerErrors setRelativePlaySpeed(SoundHandle handle, double speed) {
    return PlayerErrors.values[native
        .setRelativePlaySpeed(handle.id, speed)
        .value];
  }

  @override
  PlayerErrors setReverse(SoundHandle handle, bool reverse) {
    return PlayerErrors.values[native.setReverse(handle.id, reverse).value];
  }

  @override
  ({PlayerErrors error, double position}) scratchBegin(SoundHandle handle) {
    final positionPtr = calloc<ffi.Double>();
    final e = native.scratchBegin(handle.id, positionPtr);
    final result = (
      error: PlayerErrors.values[e.value],
      position: positionPtr.value,
    );
    calloc.free(positionPtr);
    return result;
  }

  @override
  PlayerErrors scratchTo(
    SoundHandle handle,
    double position,
    double timeStamp,
  ) {
    final e = native.scratchTo(handle.id, position, timeStamp);
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors scratchEnd(SoundHandle handle, double inertia) {
    return PlayerErrors.values[native.scratchEnd(handle.id, inertia).value];
  }

  @override
  double getRelativePlaySpeed(SoundHandle handle) {
    return native.getRelativePlaySpeed(handle.id);
  }

  @override
  double getApproximateVolume(int channel) {
    return native.getApproximateVolume(channel);
  }

  @override
  ({PlayerErrors error, SoundHandle newHandle, bool preservesPitch}) play(
    SoundHash soundHash, {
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
    Duration fadeIn = Duration.zero,
    PreservePitchMode? preservePitch,
  }) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<ffi.UnsignedInt> preserves = calloc();
    final hash = soundHash.hash;
    final e = preservePitch != null
        ? native.playWithPreservePitch(
            hash,
            busId,
            volume,
            pan,
            paused,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            fadeIn.toDouble(),
            preservePitch.value,
            handle,
            preserves,
          )
        : fadeIn > Duration.zero
        ? native.playWithFadeIn(
            hash,
            busId,
            volume,
            pan,
            paused,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            fadeIn.toDouble(),
            handle,
          )
        : native.play(
            hash,
            busId,
            volume,
            pan,
            paused,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            handle,
          );
    final ret = (
      error: PlayerErrors.values[e.value],
      newHandle: SoundHandle(handle.value),
      preservesPitch: preserves.value != 0,
    );
    calloc
      ..free(handle)
      ..free(preserves);
    return ret;
  }

  @override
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
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<ffi.UnsignedInt> preserves = calloc();
    final e = preservePitch != null
        ? native.playTimedWithPreservePitch(
            soundHash.hash,
            true,
            soundTime.toDouble(),
            0,
            busId,
            volume,
            pan,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            repeatEvery?.toDouble() ?? 0,
            preservePitch.value,
            handle,
            preserves,
          )
        : repeatEvery == null
        ? native.playClocked(
            soundHash.hash,
            soundTime.toDouble(),
            busId,
            volume,
            pan,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            handle,
          )
        : native.playRepeating(
            soundHash.hash,
            true,
            soundTime.toDouble(),
            0,
            repeatEvery.toDouble(),
            busId,
            volume,
            pan,
            scale,
            handle,
          );
    final ret = (
      error: PlayerErrors.values[e.value],
      newHandle: SoundHandle(handle.value),
      preservesPitch: preserves.value != 0,
    );
    calloc
      ..free(handle)
      ..free(preserves);
    return ret;
  }

  @override
  void setDelaySamples(SoundHandle handle, int samples) {
    native.setDelaySamples(handle.id, samples);
  }

  @override
  Duration getStreamTime(SoundHandle handle) {
    return native.getStreamTime(handle.id).toDuration();
  }

  @override
  void resetStreamTime() {
    native.resetStreamTime();
  }

  @override
  Duration getEngineTime() {
    return native.getEngineTime().toDuration();
  }

  @override
  Duration getPlayheadTime() {
    return native.getPlayheadTime().toDuration();
  }

  @override
  Duration getOutputLatency() {
    return native.getOutputLatency().toDuration();
  }

  @override
  Duration getHardwareOutputLatency() {
    try {
      return native.getHardwareOutputLatency().toDuration();
    } catch (_) {
      return Duration.zero;
    }
  }

  @override
  bool isRenderAheadEnabled() {
    return native.isRenderAheadEnabled() != 0;
  }

  @override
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
    int? loopingStartOffsetAt,
    int? loopingEndOffsetAt,
    Duration? repeatEvery,
    PreservePitchMode? preservePitch,
  }) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<ffi.UnsignedInt> preserves = calloc();
    final e = preservePitch != null
        ? native.playTimedWithPreservePitch(
            soundHash.hash,
            false,
            atTime.toDouble(),
            duration.toDouble(),
            busId,
            volume,
            pan,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            repeatEvery?.toDouble() ?? 0,
            preservePitch.value,
            handle,
            preserves,
          )
        : repeatEvery == null
        ? native.playScheduled(
            soundHash.hash,
            atTime.toDouble(),
            duration.toDouble(),
            busId,
            volume,
            pan,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            handle,
          )
        : native.playRepeating(
            soundHash.hash,
            false,
            atTime.toDouble(),
            duration.toDouble(),
            repeatEvery.toDouble(),
            busId,
            volume,
            pan,
            scale,
            handle,
          );
    final ret = (
      error: PlayerErrors.values[e.value],
      newHandle: SoundHandle(handle.value),
      preservesPitch: preserves.value != 0,
    );
    calloc
      ..free(handle)
      ..free(preserves);
    return ret;
  }

  @override
  void stopRepeating(SoundHandle handle) {
    native.stopRepeating(handle.id);
  }

  @override
  void stopScheduled(
    SoundHandle handle,
    Duration atTime, {
    Duration fadeOut = Duration.zero,
  }) {
    if (fadeOut == Duration.zero) {
      native.stopScheduled(handle.id, atTime.toDouble());
    } else {
      native.stopScheduledWithFade(
        handle.id,
        atTime.toDouble(),
        fadeOut.toDouble(),
      );
    }
  }

  @override
  void fadeScheduled(
    SoundHandle handle,
    Duration atTime,
    double to,
    Duration time, {
    bool thenStop = false,
  }) {
    native.fadeScheduled(
      handle.id,
      atTime.toDouble(),
      to,
      time.toDouble(),
      thenStop,
    );
  }

  @override
  PlayerErrors stop(SoundHandle handle, {Duration fadeOut = Duration.zero}) {
    if (fadeOut == Duration.zero) {
      return PlayerErrors.values[native.stop(handle.id).value];
    }
    return PlayerErrors.values[native
        .stopWithFade(handle.id, fadeOut.toDouble())
        .value];
  }

  @override
  void stopAll({Duration fadeOut = Duration.zero}) {
    if (fadeOut == Duration.zero) {
      native.stopAll();
    } else {
      native.stopAllWithFade(fadeOut.toDouble());
    }
  }

  @override
  void stopAudioSource(
    SoundHash soundHash, {
    Duration fadeOut = Duration.zero,
  }) {
    if (fadeOut == Duration.zero) {
      native.stopAudioSource(soundHash.hash);
    } else {
      native.stopAudioSourceWithFade(soundHash.hash, fadeOut.toDouble());
    }
  }

  @override
  void disposeSound(SoundHash soundHash) {
    native.disposeSound(soundHash.hash);
    _disposeBufferStreamCallbacks(soundHash);
  }

  @override
  void disposeAllSound() {
    native.disposeAllSound();
    _disposeAllBufferStreamCallbacks();
  }

  @override
  bool getLooping(SoundHandle handle) {
    return native.getLooping(handle.id) == 1;
  }

  @override
  void setLooping(SoundHandle handle, bool enable) {
    return native.setLooping(handle.id, enable);
  }

  @override
  Duration getLoopPoint(SoundHandle handle) {
    return native.getLoopPoint(handle.id).toDuration();
  }

  @override
  void setLoopPoint(SoundHandle handle, Duration timestamp) {
    native.setLoopPoint(handle.id, timestamp.toDouble());
  }

  @override
  Duration? getLoopEndPoint(SoundHandle handle) {
    final seconds = native.getLoopEndPoint(handle.id);
    return seconds > 0 ? seconds.toDuration() : null;
  }

  @override
  void setLoopEndPoint(SoundHandle handle, Duration? timestamp) {
    native.setLoopEndPoint(handle.id, timestamp?.toDouble() ?? 0);
  }

  @override
  Duration getLoopFadeTime(SoundHandle handle) {
    return native.getLoopFadeTime(handle.id).toDuration();
  }

  @override
  void setLoopFadeTime(SoundHandle handle, Duration time) {
    native.setLoopFadeTime(handle.id, time.toDouble());
  }

  @override
  PlayerErrors setVisualizationEnabled(
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  }) {
    if (enabled && _visualizationCallback != null) {
      _registerVisualizationCallback();
    }
    final ret = native.setVisualizationEnabled(
      enabled,
      windowSize,
      kind.value,
      channel,
    );
    return PlayerErrors.values[ret.value];
  }

  @override
  bool getVisualizationEnabled() {
    return native.getVisualizationEnabled() == 1;
  }

  @override
  void setFftSmoothing(double smooth, double attack) {
    return native.setFftSmoothing(smooth, attack);
  }

  @override
  void setFftDecibelRange(double minDecibels, double maxDecibels) {
    return native.setFftDecibelRange(minDecibels, maxDecibels);
  }

  @override
  Duration getLength(SoundHash soundHash) {
    return native.getLength(soundHash.hash).toDuration();
  }

  @override
  int seek(SoundHandle handle, Duration time) {
    return native.seek(handle.id, time.toDouble()).value;
  }

  @override
  PlayerErrors seekFadeOut(SoundHandle handle, Duration fade) {
    return PlayerErrors.values[native
        .seekFadeOut(handle.id, fade.toDouble())
        .value];
  }

  @override
  Duration getFadeOutTimeLeft(SoundHandle handle) {
    return native.getFadeOutTimeLeft(handle.id).toDuration();
  }

  @override
  PlayerErrors seekFadeIn(SoundHandle handle, Duration fade) {
    return PlayerErrors.values[native
        .seekFadeIn(handle.id, fade.toDouble())
        .value];
  }

  @override
  Duration getPosition(SoundHandle handle) {
    return native.getPosition(handle.id).toDuration();
  }

  @override
  double getGlobalVolume() {
    return native.getGlobalVolume();
  }

  @override
  int setGlobalVolume(double volume) {
    return native.setGlobalVolume(volume).value;
  }

  @override
  double getVolume(SoundHandle handle) {
    return native.getVolume(handle.id);
  }

  @override
  int setVolume(SoundHandle handle, double volume) {
    return native.setVolume(handle.id, volume).value;
  }

  /// Get a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// Returns the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  @override
  double getPan(SoundHandle handle) {
    // Note that because of the float<=>double conversion precision error
    // (SoLoud lib uses floats), the returned value is not precise.
    return native.getPan(handle.id);
  }

  /// Set a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// [pan] the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  @override
  void setPan(SoundHandle handle, double pan) {
    return native.setPan(handle.id, pan);
  }

  /// Set the left/right volumes directly.
  /// Note that this does not affect the value returned by getPan.
  ///
  /// [handle] the sound handle.
  /// [panLeft] value for the left pan.
  /// [panRight] value for the right pan.
  @override
  void setPanAbsolute(SoundHandle handle, double panLeft, double panRight) {
    return native.setPanAbsolute(handle.id, panLeft, panRight);
  }

  /// Check if a handle is still valid.
  ///
  /// [handle] handle to check
  /// Return true if it still exists
  @override
  bool getIsValidVoiceHandle(SoundHandle handle) {
    return native.getIsValidVoiceHandle(handle.id) == 1;
  }

  @override
  int getActiveVoiceCount() {
    return native.getActiveVoiceCount();
  }

  @override
  int countAudioSource(SoundHash soundHash) {
    return native.countAudioSource(soundHash.hash);
  }

  @override
  int getVoiceCount() {
    return native.getVoiceCount();
  }

  @override
  bool getProtectVoice(SoundHandle handle) {
    return native.getProtectVoice(handle.id);
  }

  @override
  PlayerErrors setPreservePitch(
    SoundHandle handle,
    bool preserve,
    PreservePitchMode mode,
  ) {
    return PlayerErrors.values[native
        .setPreservePitch(handle.id, preserve, mode.value)
        .value];
  }

  @override
  bool getPreservePitch(SoundHandle handle) {
    return native.getPreservePitch(handle.id);
  }

  @override
  void setProtectVoice(SoundHandle handle, bool protect) {
    return native.setProtectVoice(handle.id, protect);
  }

  @override
  void setInaudibleBehavior(SoundHandle handle, bool mustTick, bool kill) {
    return native.setInaudibleBehavior(handle.id, mustTick, kill);
  }

  @override
  int getMaxActiveVoiceCount() {
    return native.getMaxActiveVoiceCount();
  }

  @override
  void setMaxActiveVoiceCount(int maxVoiceCount) {
    return native.setMaxActiveVoiceCount(maxVoiceCount);
  }

  /////////////////////////////////////////
  /// voice groups
  /////////////////////////////////////////

  @override
  SoundHandle createVoiceGroup() {
    final ret = native.createVoiceGroup();
    return ret > 0 ? SoundHandle(ret) : const SoundHandle.error();
  }

  @override
  void destroyVoiceGroup(SoundHandle handle) {
    return native.destroyVoiceGroup(handle.id);
  }

  @override
  void addVoicesToGroup(
    SoundHandle voiceGroupHandle,
    List<SoundHandle> voiceHandles,
  ) {
    for (final handle in voiceHandles) {
      native.addVoiceToGroup(voiceGroupHandle.id, handle.id);
    }
  }

  @override
  bool isVoiceGroup(SoundHandle handle) {
    return native.isVoiceGroup(handle.id) == 1;
  }

  @override
  bool isVoiceGroupEmpty(SoundHandle handle) {
    return native.isVoiceGroupEmpty(handle.id) == 1;
  }

  /////////////////////////////////////////
  /// faders
  /////////////////////////////////////////

  @override
  PlayerErrors fadeGlobalVolume(double to, Duration duration) {
    final e = native.fadeGlobalVolume(to, duration.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors fadeVolume(SoundHandle handle, double to, Duration duration) {
    final e = native.fadeVolume(handle.id, to, duration.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors fadePan(SoundHandle handle, double to, Duration duration) {
    final e = native.fadePan(handle.id, to, duration.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors fadeRelativePlaySpeed(
    SoundHandle handle,
    double to,
    Duration time,
  ) {
    final e = native.fadeRelativePlaySpeed(handle.id, to, time.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors schedulePause(SoundHandle handle, Duration duration) {
    final e = native.schedulePause(handle.id, duration.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors scheduleStop(
    SoundHandle handle,
    Duration duration, {
    Duration fadeOut = Duration.zero,
  }) {
    final e = fadeOut == Duration.zero
        ? native.scheduleStop(handle.id, duration.toDouble())
        : native.scheduleStopWithFade(
            handle.id,
            duration.toDouble(),
            fadeOut.toDouble(),
          );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors oscillateVolume(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    final e = native.oscillateVolume(handle.id, from, to, time.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors oscillatePan(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    final e = native.oscillatePan(handle.id, from, to, time.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors oscillateRelativePlaySpeed(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    final e = native.oscillateRelativePlaySpeed(
      handle.id,
      from,
      to,
      time.toDouble(),
    );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors oscillateGlobalVolume(double from, double to, Duration time) {
    final e = native.oscillateGlobalVolume(from, to, time.toDouble());
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors fadeFilterParameter(
    FilterType filterType,
    int attributeId,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = native.fadeFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      attributeId,
      to,
      time,
    );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors oscillateFilterParameter(
    FilterType filterType,
    int attributeId,
    double from,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = native.oscillateFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      attributeId,
      from,
      to,
      time,
    );
    return PlayerErrors.values[e.value];
  }

  // ///////////////////////////////////////
  //  Filters
  // ///////////////////////////////////////

  @override
  ({PlayerErrors error, int index}) isFilterActive(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final ffi.Pointer<ffi.Int> id = calloc(ffi.sizeOf<ffi.Int>());
    final e = native.isFilterActive(
      soundHash?.hash ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      id,
    );
    final ret = (error: PlayerErrors.values[e.value], index: id.value);
    calloc.free(id);
    return ret;
  }

  @override
  ({PlayerErrors error, List<String> names}) getFilterParamNames(
    FilterType filterType,
  ) {
    final type = native.FilterType.fromValue(filterType.index);
    final ffi.Pointer<ffi.Int> paramsCount = calloc(ffi.sizeOf<ffi.Int>());
    try {
      // Ask how many parameters the filter has (the parametric EQ has 195),
      // then for that many names.
      var e = native.getFilterParamNamesBounded(
        type,
        paramsCount,
        ffi.nullptr,
        0,
      );
      final capacity = paramsCount.value;
      if (e != native.PlayerErrors.noError || capacity <= 0) {
        return (error: PlayerErrors.values[e.value], names: <String>[]);
      }
      final names = calloc<ffi.Pointer<ffi.Char>>(capacity);
      try {
        e = native.getFilterParamNamesBounded(
          type,
          paramsCount,
          names,
          capacity,
        );
        final pNames = <String>[];
        for (var i = 0; i < capacity; i++) {
          if (names[i] == ffi.nullptr) continue;
          pNames.add(names[i].cast<Utf8>().toDartString());
        }
        return (error: PlayerErrors.values[e.value], names: pNames);
      } finally {
        // Allocated natively with malloc(), which calloc.free() does not
        // match on Windows. Free them all here, even if one could not be
        // decoded. A slot the export did not fill is still null.
        for (var i = 0; i < capacity; i++) {
          if (names[i] != ffi.nullptr) nativeFree(names[i].cast<ffi.Void>());
        }
        calloc.free(names);
      }
    } finally {
      calloc.free(paramsCount);
    }
  }

  @override
  PlayerErrors addFilter(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
    int index = -1,
    Duration fade = Duration.zero,
  }) {
    final e = fade > Duration.zero
        ? native.addFilterWithFade(
            soundHash?.hash ?? 0,
            busId ?? 0,
            native.FilterType.fromValue(filterType.index),
            -1,
            index,
            fade.toDouble(),
          )
        : native.addFilter(
            soundHash?.hash ?? 0,
            busId ?? 0,
            native.FilterType.fromValue(filterType.index),
            index,
          );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors fadeOutFilter(
    FilterType filterType,
    Duration fade, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  }) {
    final e = native.fadeOutFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      customFilterId,
      fade.toDouble(),
    );
    return PlayerErrors.values[e.value];
  }

  @override
  ({PlayerErrors error, int state}) getFilterFadeOutState(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  }) {
    final ffi.Pointer<ffi.Int> state = calloc();
    final e = native.getFilterFadeOutState(
      soundHash?.hash ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      customFilterId,
      state,
    );
    final ret = (error: PlayerErrors.values[e.value], state: state.value);
    calloc.free(state);
    return ret;
  }

  @override
  PlayerErrors moveFilter(
    FilterType filterType,
    int index, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  }) {
    final e = native.moveFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      customFilterId,
      index,
    );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors removeFilter(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final e = native.removeFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
    );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors setFilterParams(
    FilterType filterType,
    int attributeId,
    double value, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = native.setFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      attributeId,
      value,
    );
    return PlayerErrors.values[e.value];
  }

  @override
  ({PlayerErrors error, double value}) getFilterParams(
    FilterType filterType,
    int attributeId, {
    SoundHandle? handle,
    int? busId,
  }) {
    final ffi.Pointer<ffi.Float> paramValue = calloc();
    final error = native.getFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      native.FilterType.fromValue(filterType.index),
      attributeId,
      paramValue,
    );
    final ret = paramValue.value;
    calloc.free(paramValue);
    return (error: PlayerErrors.values[error.value], value: ret);
  }

  /////////////////////////////////////////
  /// 3D audio methods
  /////////////////////////////////////////

  @override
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
  }) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<ffi.UnsignedInt> preserves = calloc();
    final e = preservePitch != null
        ? native.play3dWithPreservePitch(
            soundHash.hash,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            paused,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            fadeIn.toDouble(),
            preservePitch.value,
            handle,
            preserves,
          )
        : fadeIn > Duration.zero
        ? native.play3dWithFadeIn(
            soundHash.hash,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            paused,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            fadeIn.toDouble(),
            handle,
          )
        : native.play3dWithLoopPoints(
            soundHash.hash,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            paused,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            handle,
          );
    final ret = (
      error: PlayerErrors.values[e.value],
      newHandle: SoundHandle(handle.value),
      preservesPitch: preserves.value != 0,
    );
    calloc
      ..free(handle)
      ..free(preserves);
    return ret;
  }

  @override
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
  }) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<ffi.UnsignedInt> preserves = calloc();
    final e = preservePitch != null
        ? native.play3dTimedWithPreservePitch(
            soundHash.hash,
            true,
            soundTime.toDouble(),
            0,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            repeatEvery?.toDouble() ?? 0,
            preservePitch.value,
            handle,
            preserves,
          )
        : repeatEvery == null
        ? native.play3dClocked(
            soundHash.hash,
            soundTime.toDouble(),
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            handle,
          )
        : native.play3dRepeating(
            soundHash.hash,
            true,
            soundTime.toDouble(),
            0,
            repeatEvery.toDouble(),
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            scale,
            handle,
          );
    final ret = (
      error: PlayerErrors.values[e.value],
      newHandle: SoundHandle(handle.value),
      preservesPitch: preserves.value != 0,
    );
    calloc
      ..free(handle)
      ..free(preserves);
    return ret;
  }

  @override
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
  }) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final ffi.Pointer<ffi.UnsignedInt> preserves = calloc();
    final e = preservePitch != null
        ? native.play3dTimedWithPreservePitch(
            soundHash.hash,
            false,
            atTime.toDouble(),
            duration.toDouble(),
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            repeatEvery?.toDouble() ?? 0,
            preservePitch.value,
            handle,
            preserves,
          )
        : repeatEvery == null
        ? native.play3dScheduled(
            soundHash.hash,
            atTime.toDouble(),
            duration.toDouble(),
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            scale,
            looping,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            handle,
          )
        : native.play3dRepeating(
            soundHash.hash,
            false,
            atTime.toDouble(),
            duration.toDouble(),
            repeatEvery.toDouble(),
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            scale,
            handle,
          );
    final ret = (
      error: PlayerErrors.values[e.value],
      newHandle: SoundHandle(handle.value),
      preservesPitch: preserves.value != 0,
    );
    calloc
      ..free(handle)
      ..free(preserves);
    return ret;
  }

  @override
  void set3dSoundSpeed(double speed) {
    return native.set3dSoundSpeed(speed);
  }

  @override
  double get3dSoundSpeed() {
    return native.get3dSoundSpeed();
  }

  @override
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
    return native.set3dListenerParameters(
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

  @override
  void set3dListenerPosition(double posX, double posY, double posZ) {
    return native.set3dListenerPosition(posX, posY, posZ);
  }

  @override
  void set3dListenerAt(double atX, double atY, double atZ) {
    return native.set3dListenerAt(atX, atY, atZ);
  }

  @override
  void set3dListenerUp(double upX, double upY, double upZ) {
    return native.set3dListenerUp(upX, upY, upZ);
  }

  @override
  void set3dListenerVelocity(
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    return native.set3dListenerVelocity(velocityX, velocityY, velocityZ);
  }

  @override
  void set3dSourceParameters(
    SoundHandle handle,
    double posX,
    double posY,
    double posZ,
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    return native.set3dSourceParameters(
      handle.id,
      posX,
      posY,
      posZ,
      velocityX,
      velocityY,
      velocityZ,
    );
  }

  @override
  void set3dSourcePosition(
    SoundHandle handle,
    double posX,
    double posY,
    double posZ,
  ) {
    return native.set3dSourcePosition(handle.id, posX, posY, posZ);
  }

  @override
  void set3dSourceVelocity(
    SoundHandle handle,
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    return native.set3dSourceVelocity(
      handle.id,
      velocityX,
      velocityY,
      velocityZ,
    );
  }

  @override
  void set3dSourceMinMaxDistance(
    SoundHandle handle,
    double minDistance,
    double maxDistance,
  ) {
    return native.set3dSourceMinMaxDistance(
      handle.id,
      minDistance,
      maxDistance,
    );
  }

  @override
  void set3dSourceAttenuation(
    SoundHandle handle,
    int attenuationModel,
    double attenuationRolloffFactor,
  ) {
    return native.set3dSourceAttenuation(
      handle.id,
      attenuationModel,
      attenuationRolloffFactor,
    );
  }

  @override
  void set3dSourceDopplerFactor(SoundHandle handle, double dopplerFactor) {
    return native.set3dSourceDopplerFactor(handle.id, dopplerFactor);
  }

  @override
  void set3dDefaultMinMaxDistance(
    SoundHash soundHash,
    double minDistance,
    double maxDistance,
  ) {
    return native.set3dDefaultMinMaxDistance(
      soundHash.hash,
      minDistance,
      maxDistance,
    );
  }

  @override
  void set3dDefaultAttenuation(
    SoundHash soundHash,
    int attenuationModel,
    double attenuationRolloffFactor,
  ) {
    return native.set3dDefaultAttenuation(
      soundHash.hash,
      attenuationModel,
      attenuationRolloffFactor,
    );
  }

  @override
  void set3dDefaultDopplerFactor(SoundHash soundHash, double dopplerFactor) {
    return native.set3dDefaultDopplerFactor(soundHash.hash, dopplerFactor);
  }

  @override
  void set3dAutoUpdate(bool enabled) {
    return native.set3dAutoUpdate(enabled);
  }

  @override
  bool get3dAutoUpdate() {
    return native.get3dAutoUpdate();
  }

  @override
  void update3dAudio() {
    return native.update3dAudio();
  }

  // ///////////////////////////////////////
  // waveform audio data
  // ///////////////////////////////////////
  @override
  Float32List readSamplesFromFile(
    String completeFileName,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  }) {
    final pSamples = calloc<ffi.Float>(numSamplesNeeded);
    final fileName = completeFileName.toNativeUtf8();
    try {
      final error = native.readSamplesFromFile(
        fileName.cast<ffi.Char>(),
        startTime,
        endTime,
        numSamplesNeeded,
        average,
        pSamples,
      );
      if (ReadSamplesErrors.fromValue(error.value) !=
          ReadSamplesErrors.readSamplesNoError) {
        throw SoLoudCppException.fromReadSampleError(
          ReadSamplesErrors.fromValue(error.value),
        );
      }
      // Native memory is not garbage collected: copy the samples out of it
      // and free it.
      return Float32List.fromList(
        pSamples.asTypedList(numSamplesNeeded),
      ).asUnmodifiableView();
    } finally {
      malloc.free(fileName);
      calloc.free(pSamples);
    }
  }

  @override
  Float32List readSamplesFromMem(
    Uint8List buffer,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  }) {
    final pSamples = calloc<ffi.Float>(numSamplesNeeded);
    final ffi.Pointer<ffi.Uint8> bufferPtr = calloc(buffer.length);
    try {
      bufferPtr.asTypedList(buffer.length).setAll(0, buffer);
      final error = native.readSamplesFromMem(
        bufferPtr.cast<ffi.UnsignedChar>(),
        buffer.length,
        startTime,
        endTime,
        numSamplesNeeded,
        average,
        pSamples,
      );
      if (ReadSamplesErrors.fromValue(error.value) !=
          ReadSamplesErrors.readSamplesNoError) {
        throw SoLoudCppException.fromReadSampleError(
          ReadSamplesErrors.fromValue(error.value),
        );
      }
      // Native memory is not garbage collected: copy the samples out of it
      // and free it, and the copy of [buffer] with it.
      return Float32List.fromList(
        pSamples.asTypedList(numSamplesNeeded),
      ).asUnmodifiableView();
    } finally {
      calloc
        ..free(bufferPtr)
        ..free(pSamples);
    }
  }

  /////////////////////////////////////////
  /// Mixing Bus
  /// https://solhsa.com/soloud/mixbus.html
  /// https://solhsa.com/soloud/soloud_20200207.html#mixing-bus
  ///
  /// A mixing bus is a special audio source that plays other audio sources
  /// through it. Useful for grouped volume control, per-bus filtering,
  /// and per-bus visualization (FFT/wave). Busses can also be nested.
  /// Only one instance of a bus can play at a time.
  /// Busses are protected by default and marked as "must tick".
  /////////////////////////////////////////

  /// Create a new mixing bus.
  /// Returns a unique bus ID (>0) to reference this bus in other calls.
  @override
  int createBus() {
    return native.createBus();
  }

  /// Destroy a mixing bus by its ID.
  /// Does not stop voices that were playing through the bus.
  @override
  void destroyBus(int busId) {
    return native.destroyBus(busId);
  }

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
  @override
  ({PlayerErrors error, SoundHandle handle}) busPlayOnEngine(
    int busId,
    double volume,
    bool paused,
  ) {
    final ffi.Pointer<ffi.UnsignedInt> handle = calloc();
    final e = native.busPlayOnEngine(busId, volume, paused, handle);
    final ret = (
      error: PlayerErrors.values[e.value],
      handle: SoundHandle(handle.value),
    );
    calloc.free(handle);
    return ret;
  }

  /// Set the number of output channels for the bus (default is 2 = stereo).
  ///
  /// [busId] the bus ID.
  /// [channels] number of channels (1 = mono, 2 = stereo, etc.).
  @override
  void busSetChannels(int busId, int channels) {
    native.busSetChannels(busId, channels);
  }

  @override
  PlayerErrors busSetVisualizationEnabled(
    int busId,
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  }) {
    if (enabled && _visualizationCallback != null) {
      _registerVisualizationCallback();
    }
    final ret = native.busSetVisualizationEnabled(
      busId,
      enabled,
      windowSize,
      kind.value,
      channel,
    );
    return PlayerErrors.values[ret.value];
  }

  @override
  bool busGetVisualizationEnabled(int busId) {
    return native.busGetVisualizationEnabled(busId) == 1;
  }

  @override
  void busSetFftSmoothing(int busId, double smooth, double attack) {
    native.busSetFftSmoothing(busId, smooth, attack);
  }

  @override
  void busResetFftSmoothing(int busId) {
    native.busResetFftSmoothing(busId);
  }

  /// Get the approximate output volume for a specific channel of this bus:
  /// the peak of the channel over the latest window analyzed by the bus
  /// visualization, which must be enabled.
  /// Useful for VU meters or level indicators.
  ///
  /// [busId] the bus ID.
  /// [channel] the output channel index (0 = left, 1 = right, etc.).
  /// Returns the approximate volume, or 0 if the bus is not found.
  @override
  double busGetApproximateVolume(int busId, int channel) {
    return native.busGetApproximateVolume(busId, channel);
  }

  /// Move a live voice (identified by its handle) into this bus.
  /// The voice will be reparented so it plays through the bus.
  /// Useful for dynamically routing sounds in/out of filtered busses.
  ///
  /// [busId] the bus ID.
  /// [voiceHandle] handle of the voice to annex.
  @override
  void busAnnexSound(int busId, int voiceHandle) {
    return native.busAnnexSound(busId, voiceHandle);
  }

  /// Get the number of voices currently playing through this bus.
  ///
  /// [busId] the bus ID.
  /// Returns the active voice count, or 0 if the bus is not found.
  @override
  int busGetActiveVoiceCount(int busId) {
    return native.busGetActiveVoiceCount(busId);
  }

  // ///////////////////////////////////////
  // Realtime Stream & Custom DSP
  // ///////////////////////////////////////

  ffi.Pointer<ffi.Uint8> _realtimeScratchPtr = ffi.nullptr;
  int _realtimeScratchCapacityBytes = 0;

  ffi.Pointer<ffi.Uint8> _ensureRealtimeScratch(int bytes) {
    if (bytes <= _realtimeScratchCapacityBytes &&
        _realtimeScratchPtr != ffi.nullptr) {
      return _realtimeScratchPtr;
    }
    if (_realtimeScratchPtr != ffi.nullptr) {
      calloc.free(_realtimeScratchPtr);
    }
    final newCap = bytes < 16384 ? 16384 : bytes;
    _realtimeScratchPtr = calloc<ffi.Uint8>(newCap);
    _realtimeScratchCapacityBytes = newCap;
    return _realtimeScratchPtr;
  }

  void _freeRealtimeScratch() {
    if (_realtimeScratchPtr != ffi.nullptr) {
      calloc.free(_realtimeScratchPtr);
      _realtimeScratchPtr = ffi.nullptr;
      _realtimeScratchCapacityBytes = 0;
    }
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) setRealtimeStream(
    int sampleRate,
    int channels,
    int format,
    int bufferFrames,
    int historyFrames,
  ) {
    final ffi.Pointer<ffi.UnsignedInt> hash = calloc();
    final e = native.setRealtimeStream(
      hash,
      sampleRate,
      channels,
      format,
      bufferFrames,
      historyFrames,
    );
    final soundHash = SoundHash.fromValue(hash.value);
    final ret = (error: PlayerErrors.values[e.value], soundHash: soundHash);
    calloc.free(hash);
    return ret;
  }

  @override
  PlayerErrors resetRealtimeStream(SoundHash soundHash) {
    final e = native.resetRealtimeStream(soundHash.hash);
    return PlayerErrors.values[e.value];
  }

  @override
  int pushRealtimeFloat32(
    int hash,
    int handle,
    Float32List samples,
    int frameCount,
  ) {
    if (frameCount <= 0 || samples.isEmpty) {
      return 0;
    }
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes).cast<ffi.Float>();
    ptr.asTypedList(samples.length).setAll(0, samples);
    return native.pushRealtimeFloat32(hash, ptr, frameCount, samples.length);
  }

  @override
  int pushRealtimeFloat32Address(
    int hash,
    int handle,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  ) {
    if (frameCount <= 0 || samplesAddress == 0) {
      return 0;
    }
    return native.pushRealtimeFloat32(
      hash,
      ffi.Pointer<ffi.Float>.fromAddress(samplesAddress),
      frameCount,
      sampleCapacity,
    );
  }

  @override
  int pushRealtimeInt16(
    int hash,
    int handle,
    Int16List samples,
    int frameCount,
  ) {
    if (frameCount <= 0 || samples.isEmpty) {
      return 0;
    }
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes).cast<ffi.Int16>();
    ptr.asTypedList(samples.length).setAll(0, samples);
    return native.pushRealtimeInt16(hash, ptr, frameCount, samples.length);
  }

  @override
  int pushRealtimeInt16Address(
    int hash,
    int handle,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  ) {
    if (frameCount <= 0 || samplesAddress == 0) {
      return 0;
    }
    return native.pushRealtimeInt16(
      hash,
      ffi.Pointer<ffi.Int16>.fromAddress(samplesAddress),
      frameCount,
      sampleCapacity,
    );
  }

  @override
  int pushRealtimeClockedFloat32(
    int hash,
    int handle,
    double soundTime,
    Float32List samples,
    int frameCount,
  ) {
    if (frameCount <= 0 || samples.isEmpty) {
      return 0;
    }
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes).cast<ffi.Float>();
    ptr.asTypedList(samples.length).setAll(0, samples);
    return native.pushRealtimeClockedFloat32(
      hash,
      soundTime,
      ptr,
      frameCount,
      samples.length,
    );
  }

  @override
  int pushRealtimeClockedFloat32Address(
    int hash,
    int handle,
    double soundTime,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  ) {
    if (frameCount <= 0 || samplesAddress == 0) {
      return 0;
    }
    return native.pushRealtimeClockedFloat32(
      hash,
      soundTime,
      ffi.Pointer<ffi.Float>.fromAddress(samplesAddress),
      frameCount,
      sampleCapacity,
    );
  }

  @override
  int pushRealtimeScheduledFloat32(
    int hash,
    int handle,
    double atTime,
    Float32List samples,
    int frameCount,
  ) {
    if (frameCount <= 0 || samples.isEmpty) {
      return 0;
    }
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes).cast<ffi.Float>();
    ptr.asTypedList(samples.length).setAll(0, samples);
    return native.pushRealtimeScheduledFloat32(
      hash,
      atTime,
      ptr,
      frameCount,
      samples.length,
    );
  }

  @override
  int pushRealtimeScheduledFloat32Address(
    int hash,
    int handle,
    double atTime,
    int samplesAddress,
    int frameCount,
    int sampleCapacity,
  ) {
    if (frameCount <= 0 || samplesAddress == 0) {
      return 0;
    }
    return native.pushRealtimeScheduledFloat32(
      hash,
      atTime,
      ffi.Pointer<ffi.Float>.fromAddress(samplesAddress),
      frameCount,
      sampleCapacity,
    );
  }

  @override
  int getRealtimeAvailableToRead(int hash) {
    return native.getRealtimeAvailableToRead(hash);
  }

  @override
  int getRealtimeAvailableToWrite(int hash) {
    return native.getRealtimeAvailableToWrite(hash);
  }

  @override
  int getRealtimeUnderrunCount(int hash) {
    return native.getRealtimeUnderrunCount(hash);
  }

  @override
  int allocateRealtimeNativeBuffer(int byteLength) {
    if (byteLength <= 0) return 0;
    return calloc<ffi.Uint8>(byteLength).address;
  }

  @override
  void freeRealtimeNativeBuffer(int address) {
    if (address == 0) return;
    calloc.free(ffi.Pointer<ffi.Uint8>.fromAddress(address));
  }

  @override
  Float32List viewRealtimeFloat32Buffer(int address, int floatLength) {
    if (address == 0 || floatLength <= 0) return Float32List(0);
    return ffi.Pointer<ffi.Float>.fromAddress(address).asTypedList(floatLength);
  }

  @override
  Int16List viewRealtimeInt16Buffer(int address, int int16Length) {
    if (address == 0 || int16Length <= 0) return Int16List(0);
    return ffi.Pointer<ffi.Int16>.fromAddress(address).asTypedList(int16Length);
  }

  @override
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
  }) {
    final ffi.Pointer<ffi.UnsignedInt> hash = calloc();
    final cWebName = webJsFunctionName != null && webJsFunctionName.isNotEmpty
        ? webJsFunctionName.toNativeUtf8()
        : ffi.nullptr;
    final lifecycleAddress = customSourceLifecycleAddress(
      onInstanceCreatedAddress,
      onInstanceDestroyedAddress,
    );
    final e = native.createCustomAudioSource(
      hash,
      sampleRate,
      channels,
      dspCallbackAddress == 0
          ? ffi.nullptr
          : ffi.Pointer<
              ffi.NativeFunction<native.SoLoudSourceDspCallback_tFunction>
            >.fromAddress(dspCallbackAddress),
      userdataAddress == 0
          ? ffi.nullptr
          : ffi.Pointer<ffi.Void>.fromAddress(userdataAddress),
      lifecycleAddress == 0
          ? ffi.nullptr
          : ffi.Pointer<
              ffi.NativeFunction<
                native.SoLoudSourceInstanceLifecycleCallback_tFunction
              >
            >.fromAddress(lifecycleAddress),
      singleInstance,
      cWebName == ffi.nullptr ? ffi.nullptr : cWebName.cast<ffi.Char>(),
      mustTickWhenInaudible,
      killWhenInaudible,
    );
    if (cWebName != ffi.nullptr) {
      calloc.free(cWebName);
    }
    final soundHash = SoundHash.fromValue(hash.value);
    final ret = (error: PlayerErrors.values[e.value], soundHash: soundHash);
    calloc.free(hash);
    return ret;
  }

  @override
  PlayerErrors addCustomFilter(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
    int index = -1,
    Duration fade = Duration.zero,
  }) {
    final e = fade > Duration.zero
        ? native.addFilterWithFade(
            soundHash?.hash ?? 0,
            busId ?? 0,
            native.FilterType.fromValue(FilterType.customFilter.index),
            customFilterId,
            index,
            fade.toDouble(),
          )
        : native.addCustomFilter(
            soundHash?.hash ?? 0,
            busId ?? 0,
            customFilterId,
            index,
          );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors removeCustomFilter(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final e = native.removeCustomFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      customFilterId,
    );
    return PlayerErrors.values[e.value];
  }

  @override
  ({PlayerErrors error, int index}) isCustomFilterActive(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final ffi.Pointer<ffi.Int> id = calloc();
    final e = native.isCustomFilterActive(
      soundHash?.hash ?? 0,
      busId ?? 0,
      customFilterId,
      id,
    );
    final ret = (error: PlayerErrors.values[e.value], index: id.value);
    calloc.free(id);
    return ret;
  }

  @override
  PlayerErrors setCustomFilterCallback(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
    int callbackAddress = 0,
    int userdataAddress = 0,
    String? webJsFunctionName,
  }) {
    final cWebName = webJsFunctionName != null && webJsFunctionName.isNotEmpty
        ? webJsFunctionName.toNativeUtf8()
        : ffi.nullptr;
    final e = native.setCustomFilterCallback(
      soundHash?.hash ?? 0,
      busId ?? 0,
      customFilterId,
      callbackAddress == 0
          ? ffi.nullptr
          : ffi.Pointer<
              ffi.NativeFunction<native.SoLoudFilterDspCallback_tFunction>
            >.fromAddress(callbackAddress),
      userdataAddress == 0
          ? ffi.nullptr
          : ffi.Pointer<ffi.Void>.fromAddress(userdataAddress),
      16,
      cWebName == ffi.nullptr ? ffi.nullptr : cWebName.cast<ffi.Char>(),
    );
    if (cWebName != ffi.nullptr) {
      calloc.free(cWebName);
    }
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors setCustomFilterParamDefinition(
    int customFilterId,
    int paramIndex,
    String name,
    double minVal,
    double maxVal,
    double defaultVal, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final cName = name.toNativeUtf8();
    final e = native.setCustomFilterParamDefinition(
      soundHash?.hash ?? 0,
      busId ?? 0,
      customFilterId,
      paramIndex,
      cName.cast<ffi.Char>(),
      minVal,
      maxVal,
      defaultVal,
    );
    calloc.free(cName);
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors setCustomFilterParams(
    int customFilterId,
    int attributeId,
    double value, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = native.setCustomFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      value,
    );
    return PlayerErrors.values[e.value];
  }

  @override
  ({PlayerErrors error, double value}) getCustomFilterParams(
    int customFilterId,
    int attributeId, {
    SoundHandle? handle,
    int? busId,
  }) {
    final ffi.Pointer<ffi.Float> paramValue = calloc();
    final e = native.getCustomFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      paramValue,
    );
    final ret = paramValue.value;
    calloc.free(paramValue);
    return (error: PlayerErrors.values[e.value], value: ret);
  }

  @override
  PlayerErrors fadeCustomFilterParameter(
    int customFilterId,
    int attributeId,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = native.fadeCustomFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      to,
      time,
    );
    return PlayerErrors.values[e.value];
  }

  @override
  PlayerErrors oscillateCustomFilterParameter(
    int customFilterId,
    int attributeId,
    double from,
    double to,
    double time, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = native.oscillateCustomFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      from,
      to,
      time,
    );
    return PlayerErrors.values[e.value];
  }
}
