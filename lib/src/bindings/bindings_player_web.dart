// ignore_for_file: avoid_positional_boolean_parameters

import 'dart:async';
import 'dart:convert';
import 'dart:js_interop';
import 'dart:js_interop_unsafe';
import 'dart:typed_data';

import 'package:flutter_soloud/src/audio_visualization_data.dart';
import 'package:flutter_soloud/src/bindings/bindings_player.dart';
import 'package:flutter_soloud/src/bindings/js_extension.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_soloud/src/exceptions/exceptions.dart';
import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/helpers/playback_device.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:flutter_soloud/src/worker/worker.dart';
import 'package:logging/logging.dart';
import 'package:meta/meta.dart';

/// https://kapadia.github.io/emscripten/2013/09/13/emscripten-pointers-and-pointers.html
/// https://emscripten.org/docs/porting/connecting_cpp_and_javascript/Interacting-with-code.html#access-memory-from-javascript

/// https://github.com/isar/isar/blob/main/packages/isar/lib/src/web/web.dart
/// chromium --disable-web-security --disable-gpu --user-data-dir=~/chromeTemp
///
/// Call Dart method from JS in Flutter Web
/// https://stackoverflow.com/questions/65423861/call-dart-method-from-js-in-flutter-web

/// Callback set in `setBufferStream` for the `onMetadata` closure.
typedef OnMetadataCallbackTFunction = void Function(int metadataPtr);

/// JS/WASM bindings to SoLoud
@internal
class FlutterSoLoudWeb extends FlutterSoLoud {
  static final Logger _log = Logger('flutter_soloud.FlutterSoLoudFfi');

  /// How many names [getFilterParamNames] leaves room for. The module's
  /// getFilterParamNames() writes one 32-bit pointer per parameter without
  /// knowing the array's size, so this must be more than any filter has:
  /// the largest, the parametric EQ, has 195.
  static const _maxFilterParamNames = 256;

  WorkerController? workerController;
  bool _eventCallbacksSetUp = false;

  /// The engine session the currently initialized native engine belongs to.
  /// Read from the native side after every successful `initEngine` (the
  /// native counter is bumped at each engine teardown). `voiceEnded` events
  /// posted by a previous engine travel asynchronously and can arrive after
  /// re-initialization; since voice handle ids restart from scratch in the
  /// new engine, stale events would otherwise kill voices of the current
  /// session (see engineGeneration in bindings.cpp).
  int _engineGeneration = 0;

  /// Whether the current mixer output capture is using fixed-size PCM chunks.
  /// When true, the native side advances the circular buffer read position
  /// before invoking the callback, so Dart must not advance it again. Only
  /// the borrowed-address messages of an older wasm build need it.
  bool _mixerOutputChunkMode = false;

  /// The capture this page started, whose packets it emits. Null with an
  /// older wasm build, which has no capture id to read.
  int? _mixerCaptureId;

  /// Whether this binding started the capture, which an older wasm build
  /// cannot name by id.
  bool _ownsMixerCapture = false;

  /// Serializes native engine lifecycle calls (initEngine / changeDevice /
  /// deinit).
  ///
  /// In the multi-threaded (AudioWorklet) build, initEngine and changeDevice
  /// run through ASYNCIFY: while the AudioWorklet thread starts up, the WASM
  /// call is suspended. initEngine still holds the non-recursive
  /// `init_deinit_mutex`/`loadMutex`: a teardown from the main thread (e.g.
  /// `deinit()` racing `init()`, see the AsynchronousDeinit test) would lock
  /// a mutex the same thread already holds, and musl aborts with "pthread
  /// mutex deadlock detected". changeDevice holds a device pin, which a
  /// teardown waits for on the thread that would resume it. Engine ops
  /// therefore run through this queue, and deinit is deferred only while an
  /// op is actually in flight (otherwise it runs synchronously, like on
  /// every other platform). On the single-threaded build ops complete
  /// synchronously and the queue is a no-op pass-through.
  Future<void> _engineOpQueue = Future<void>.value();

  /// Set when [deinit] has been called but the native dispose is still
  /// queued behind an in-flight engine op. Makes [isInited] report false
  /// right away, as the app considers the engine gone.
  bool _deinitQueued = false;

  /// Number of engine ops currently executing (including while suspended in
  /// an ASYNCIFY sleep). When zero, the native lifecycle locks are free and
  /// deinit can run synchronously.
  int _engineOpsInFlight = 0;

  /// Runs [op] after every previously queued engine op has completed.
  Future<T> _enqueueEngineOp<T>(Future<T> Function() op) {
    final result = _engineOpQueue.then((_) async {
      _engineOpsInFlight++;
      try {
        return await op();
      } finally {
        _engineOpsInFlight--;
      }
    });
    // Keep the queue itself error-transparent: a failing op must not wedge
    // the ops queued behind it.
    _engineOpQueue = result.then((_) {}, onError: (Object _) {});
    return result;
  }

  @override
  void disposeNativeCallables() {
    /// Nothing to do on web.
  }

  @override
  void clearDartCallbackRegistrations() {
    /// Nothing to do on web.
  }

  /// Create the worker in the WASM Module and listen for events coming
  /// from `web/worker.dart.js`
  @override
  Future<void> setDartEventCallbacks() async {
    // Prevent multiple listener setups
    if (_eventCallbacksSetUp) {
      return;
    }

    // This calls the native WASM `createWorkerInWasm()` in `bindings.cpp`.
    // The latter creates a web Worker using `EM_ASM` inlining JS code to
    // create the worker in the WASM `Module`.
    final result = wasmCreateWorkerInWasm();
    if (result == 0) {
      // The worker could not be created (the EM_ASM catch path). Don't mark
      // the callbacks as set up, so the next call retries: a transient
      // failure here would otherwise leave `Module_soloud.wasmWorker` null
      // forever and every voiceEnded event would log "Worker not found.".
      _log.warning(
        'The web event worker (worker.dart.js) could not be created. '
        'voiceEnded and mixer output events will not be delivered until '
        'it is created successfully. If you serve the app with COOP/COEP '
        'headers, check for duplicated or conflicting values.',
      );
      return;
    }

    // Here the `Module_soloud.wasmModule` binded to a local [WorkerController]
    // is used in the main isolate to listen for events coming from native.
    // From native the events can be sent from the main thread and even from
    // other threads like the audio thread.
    workerController = WorkerController();
    await workerController!.setWasmWorker(wasmWorker);

    // Register the native mixer output callback. On the web the callback does
    // not call Dart directly; it posts a message to the worker from the audio
    // thread with the buffer offset and length.
    wasmSetMixerOutputCallback(0);

    _eventCallbacksSetUp = true;
    workerController!.onReceive().listen((event) {
      /// The [event] coming from `web/worker.dart.js` is of String type.
      /// Only `voiceEndedCallback` event in web for now.
      switch (event) {
        case String():
          final decodedMap = jsonDecode(event) as Map;
          _handleWorkerMessage(decodedMap);
        case Map():
          _handleWorkerMessage(event);
      }
    });
  }

  @override
  void registerMixerOutputCallback() {
    // On the web there is no separate isolate boundary, so we just ensure the
    // worker-based event plumbing (including the mixer output callback) is set
    // up. This is idempotent and safe to call from any place that needs to
    // listen to [mixerOutputChunkEvents].
    setDartEventCallbacks();
  }

  void _handleWorkerMessage(Map<dynamic, dynamic> message) {
    final msg = message['message'] as String?;
    if (msg == null) return;

    switch (msg) {
      case 'voiceEndedCallback':
        // Drop events emitted by a previous engine session: they can arrive
        // after re-initialization and would otherwise invalidate a voice of
        // the current session that happens to reuse the same handle id.
        final generation = (message['generation'] as num?)?.toInt();
        if (generation != null && generation != _engineGeneration) {
          _log.finest(
            () =>
                'VOICE ENDED EVENT from stale engine session '
                '(generation $generation, current $_engineGeneration); '
                'dropping handle ${(message['value'] as num).toInt()}',
          );
          return;
        }
        _log.finest(
          () =>
              'VOICE ENDED EVENT handle: '
              '${(message['value'] as num).toInt()}\n',
        );
        voiceEndedEventController.add((
          // Posted as a signed 32-bit number; handles are unsigned.
          handle: (message['value'] as num).toInt().toUnsigned(32),
          // An older wasm build does not post it.
          position: (message['position'] as num? ?? 0).toDouble().toDuration(),
        ));
      case 'mixerOutputPacket':
        _takeMixerOutputPacket(
          (message['token'] as num).toInt(),
          (message['length'] as num).toInt(),
        );
      case 'mixerOutputData':
        // Posted by an older wasm build: a heap address, read right away.
        final offset = (message['offset'] as num).toInt();
        final length = (message['length'] as num).toInt();
        _log.finest(
          () => 'MIXER OUTPUT DATA EVENT offset: $offset length: $length',
        );
        if (length <= 0) return;

        // Copy the data out of the WASM memory buffer and advance the native
        // read position so the circular buffer can reuse the memory. In fixed
        // PCM chunk mode the native side already advances the read position,
        // so Dart must not advance it again.
        final heapU8 = wasmHeapU8;
        final bytes = Uint8List.sublistView(
          heapU8.toDart,
          offset,
          offset + length,
        );
        mixerOutputChunkController.add(Uint8List.fromList(bytes));
        if (!_mixerOutputChunkMode) {
          advanceMixerOutputReadPosition(length);
        }
    }
  }

  /// Claims the packet [token] names and emits its bytes, unless it belongs
  /// to another capture: one stopped or restarted before this message
  /// arrived. A packet is claimed even when nobody listens, which
  /// acknowledges a threshold-mode packet's bytes in the ring.
  void _takeMixerOutputPacket(int token, int length) {
    _log.finest(
      () => 'MIXER OUTPUT PACKET EVENT token: $token length: $length',
    );
    final captureIdPtr = wasmMalloc(4);
    final lengthPtr = wasmMalloc(4);
    var data = 0;
    try {
      data = wasmTakeMixerOutputPacket(token, captureIdPtr, lengthPtr);
      if (data == 0 ||
          wasmGetI32Value(captureIdPtr, 'i32').toUnsigned(32) !=
              _mixerCaptureId) {
        return;
      }
      final claimed = wasmGetI32Value(lengthPtr, 'i32').toUnsigned(32);
      mixerOutputChunkController.add(
        Uint8List.fromList(
          Uint8List.sublistView(wasmHeapU8.toDart, data, data + claimed),
        ),
      );
    } finally {
      if (data != 0) {
        wasmFree(data);
      }
      wasmFree(lengthPtr);
      wasmFree(captureIdPtr);
    }
  }

  /// If we will need to send messages to the native. Not used now.
  void sendMessageToWasmWorker(String message, int value) {
    final messagePtr = _allocUtf8CString(message);
    try {
      wasmSendToWorker(messagePtr, value);
    } finally {
      wasmFree(messagePtr);
    }
  }

  @override
  bool areXiphLibsAvailable() => wasmAreXiphLibsAvailable() == 1;

  @override
  PlayerErrors startMixerOutputCapture(
    MixerOutputFormat format,
    int sampleRate,
    int channels,
    int bufferSizeBytes,
    int notificationThresholdBytes,
    int chunkPCMFrames,
  ) {
    _mixerOutputChunkMode = format.isPcm && chunkPCMFrames > 0;
    final ret = wasmStartMixerCapture(
      format.value,
      sampleRate,
      channels,
      bufferSizeBytes,
      notificationThresholdBytes,
      chunkPCMFrames,
    );
    if (ret == PlayerErrors.noError.value) {
      _ownsMixerCapture = true;
      if (wasmHasExport('_getMixerCaptureId')) {
        _mixerCaptureId = wasmGetMixerCaptureId().toUnsigned(32);
      }
    }
    return PlayerErrors.values[ret];
  }

  /// What the last stop of this page's own capture collected for its stream,
  /// until [takeStoppedMixerOutput] hands it over.
  List<Uint8List> _stoppedMixerOutput = const [];

  @override
  void stopMixerOutputCapture({bool onlyOwned = false}) {
    final id = _mixerCaptureId;
    final ownsCapture = _ownsMixerCapture;
    _mixerOutputChunkMode = false;
    _mixerCaptureId = null;
    _ownsMixerCapture = false;
    // Only a stop of this page's own capture replaces what an earlier one
    // collected: the stream manager's stop after SoLoud.deinit() stopped the
    // capture finds no capture of its own and must still deliver that output.
    if (ownsCapture &&
        id != null &&
        wasmHasExport('_stopMixerCaptureAndDrain')) {
      // Stops the capture only if it is still this one, and copies its queued
      // chunks and tail before anything else can run.
      _stoppedMixerOutput = _stopAndDrainMixerCapture(id);
      if (!onlyOwned) {
        wasmStopMixerCapture();
      }
      return;
    }
    // An older wasm build hands out no packets, only the ring: its tail is
    // copied right after the stop, which nothing on this thread can come
    // between.
    final current =
        ownsCapture &&
        (id == null || wasmGetMixerCaptureId().toUnsigned(32) == id);
    if (!onlyOwned || current) {
      wasmStopMixerCapture();
    }
    if (current) {
      _stoppedMixerOutput = _copyStoppedMixerTail();
    }
  }

  List<Uint8List> _stopAndDrainMixerCapture(int captureId) {
    final chunkBytesPtr = wasmMalloc(4);
    final lengthPtr = wasmMalloc(4);
    var data = 0;
    try {
      data = wasmStopMixerCaptureAndDrain(captureId, chunkBytesPtr, lengthPtr);
      if (data == 0) return const [];
      final length = wasmGetI32Value(lengthPtr, 'i32').toUnsigned(32);
      return splitStoppedMixerOutput(
        Uint8List.fromList(
          Uint8List.sublistView(wasmHeapU8.toDart, data, data + length),
        ),
        wasmGetI32Value(chunkBytesPtr, 'i32').toUnsigned(32),
      );
    } finally {
      if (data != 0) {
        wasmFree(data);
      }
      wasmFree(lengthPtr);
      wasmFree(chunkBytesPtr);
    }
  }

  List<Uint8List> _copyStoppedMixerTail() {
    final available = getMixerOutputAvailableBytes();
    if (available <= 0) return const [];
    final bufferSize = getMixerOutputBufferSize();
    final readOffset = getMixerOutputReadOffset();
    final first = available < bufferSize - readOffset
        ? available
        : bufferSize - readOffset;
    return [
      if (first > 0) copyMixerOutputBuffer(readOffset, first),
      if (available > first) copyMixerOutputBuffer(0, available - first),
    ];
  }

  @override
  List<Uint8List> takeStoppedMixerOutput() {
    final stopped = _stoppedMixerOutput;
    _stoppedMixerOutput = const [];
    return stopped;
  }

  @override
  bool isMixerOutputCaptureRunning() {
    // A deinit can arrive while the WASM module is still instantiating
    // (init and deinit raced at startup): there is no capture running yet,
    // and the exports are not callable anyway.
    if (!_isModuleInstantiated()) {
      return false;
    }
    return wasmIsMixerCaptureRunning() == 1;
  }

  @override
  bool isCurrentMixerOutputCapture() {
    if (!_ownsMixerCapture || !isMixerOutputCaptureRunning()) return false;
    final id = _mixerCaptureId;
    return id == null || wasmGetMixerCaptureId().toUnsigned(32) == id;
  }

  @override
  int getMixerOutputBufferSize() => wasmGetMixerCaptureBufferSize();

  @override
  int getMixerOutputAvailableBytes() => wasmGetMixerCaptureAvailableBytes();

  @override
  int getMixerOutputReadOffset() => wasmGetMixerCaptureReadOffset();

  @override
  void advanceMixerOutputReadPosition(int bytes) {
    if (bytes > 0) {
      wasmAdvanceMixerCaptureReadPosition(bytes);
    }
  }

  @override
  Uint8List getMixerOutputWavHeader() {
    final ptr = wasmGetMixerOutputWavHeader();
    if (ptr == 0) {
      return Uint8List(0);
    }
    final heapU8 = wasmHeapU8;
    final bytes = Uint8List.sublistView(heapU8.toDart, ptr, ptr + 44);
    final copy = Uint8List.fromList(bytes);
    wasmFree(ptr);
    return copy;
  }

  @override
  Uint8List copyMixerOutputBuffer(int offset, int length) {
    if (length <= 0) {
      return Uint8List(0);
    }
    final basePointer = wasmGetMixerCaptureBufferPointer();
    final heapU8 = wasmHeapU8;
    final bytes = Uint8List.sublistView(
      heapU8.toDart,
      basePointer + offset,
      basePointer + offset + length,
    );
    return Uint8List.fromList(bytes);
  }

  /// Calls `initEngine`/`changeDevice`. In the multi-threaded (AudioWorklet)
  /// build these can reach `emscripten_sleep` (miniaudio spin-waits while the
  /// worklet thread starts up), and the ASYNCIFY build requires them to be
  /// called with `{async: true}`. The single-threaded build has no ASYNCIFY,
  /// so there they are plain synchronous calls.
  Future<PlayerErrors> _callEngineAsync(String fn, List<int> args) async {
    await _ensureModuleReady();
    if (flutterSoloudHasAsyncify != true) {
      final ret = fn == 'initEngine'
          ? wasmInitEngine(args[0], args[1], args[2], args[3], args[4])
          : wasmChangeDevice(args[0]);
      return PlayerErrors.values[ret];
    }
    final promise = wasmCcallAsync(
      fn.toJS,
      'number'.toJS,
      List.filled(args.length, 'number'.toJS).toJS,
      args.map((a) => a.toJS).toList().toJS,
      <String, Object>{'async': true}.jsify()! as JSObject,
    );
    final ret = (await promise.toDart).toDartInt;
    return PlayerErrors.values[ret];
  }

  /// Waits for the WASM module to finish loading. `SoLoud.init()` can be
  /// called by the app while `init_soloud.js` is still instantiating
  /// the module (especially with the larger multi-threaded build); without
  /// this the first bindings call would hit a not-yet-defined `Module_soloud`.
  Future<void> _ensureModuleReady() async {
    if (_isModuleInstantiated()) return;
    final ready = flutterSoloudReady;
    if (ready != null) {
      await ready.toDart.timeout(
        const Duration(seconds: 15),
        onTimeout: () => throw TimeoutException(
          'flutter_soloud: the WASM module did not finish initializing in '
          '15 seconds. If you serve the app with COOP/COEP headers, make '
          'sure they are not duplicated or conflicting (e.g. '
          'Cross-Origin-Embedder-Policy: credentialless, require-corp), '
          'which blocks the worker threads the module needs.',
        ),
      );
      return;
    }
    // init_soloud.js has not started yet (or is not included in the
    // page); poll briefly for it to appear and finish.
    for (var i = 0; i < 100 && !_isModuleInstantiated(); i++) {
      await Future<void>.delayed(const Duration(milliseconds: 50));
      final r = flutterSoloudReady;
      if (r != null) {
        await r.toDart;
        return;
      }
    }
  }

  /// Whether `self.Module_soloud` is the fully instantiated WASM module.
  ///
  /// After the glue script loads but before the MODULARIZE factory promise
  /// resolves, `self.Module_soloud` is the factory function (not the module
  /// instance): it has no `ccall`/`_malloc`/exports yet, so it must be
  /// treated as "not ready". The instantiated module is a plain object.
  bool _isModuleInstantiated() {
    final instance = moduleSoloudInstance;
    return instance != null && !instance.isA<JSFunction>();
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
    // Web is single-threaded (no isolates), so call the wasm function directly.
    // [lowLatency] only affects the native miniaudio backends (it selects the
    // AAudio/CoreAudio performance profile); the Web Audio backend ignores it.
    // [devicePeriodFrames]/[renderAheadFrames] (the render-ahead ring) are
    // native-only for now; the web backend keeps direct-to-device mixing.
    return _enqueueEngineOp(() async {
      _deinitQueued = false;
      _nativeCallSession++;
      final error = await _callEngineAsync('initEngine', [
        deviceId,
        sampleRate,
        bufferSize,
        channels.count,
        if (lowLatency) 1 else 0,
      ]);
      if (error == PlayerErrors.noError) {
        // Adopt the current engine session counter so voiceEnded events
        // posted by the previous engine (still in flight in the worker
        // pipeline) are recognized as stale and dropped.
        _engineGeneration = wasmGetEngineGeneration();
      }
      return error;
    });
  }

  @override
  Future<void> deinitAsync() async {
    _nativeCallSession++;
    _streamIds.clear();
    _deinitQueued = true;
    await _enqueueEngineOp(() async {
      _doDeinit();
    });
  }

  @override
  void prepareEngineInit() {
    // The C++ `dispose()` latches `engine_shutdown_requested`; the next
    // `initEngine` short-circuits with `backendNotInited` unless this resets
    // the flag first (same protocol as the native bindings). It must run
    // through the engine-op queue: `dispose()` itself executes inside the
    // queue, so resetting the flag synchronously here would be overwritten
    // by the queued teardown before the queued `initEngine` runs.
    if (!_isModuleInstantiated()) {
      return;
    }
    unawaited(
      _enqueueEngineOp(() async {
        // kNoEngineId (-1): the web has no FlutterEngine lifecycle hooks.
        wasmPrepareEngineInit(wasmBigInt('-1'));
      }),
    );
  }

  @override
  bool get usesAsyncEnginePrepare => false;

  @override
  Future<void> prepareEngineInitAsync() async {}

  @override
  void requestEngineShutdown() {
    if (!_isModuleInstantiated()) {
      return;
    }
    wasmRequestEngineShutdown();
  }

  @override
  void setAndroidAAudioAttributes(int attributes) {
    // No-op on web: AAudio stream attributes are Android-only.
  }

  @override
  FutureOr<PlayerErrors> setLinuxAudioBackend(LinuxAudioBackend backend) {
    // No-op on web: Linux audio backend selection is Linux-only.
    return PlayerErrors.noError;
  }

  @override
  void setAudioDeviceIdleTimeout(Duration? timeout) {
    // No-op on web: the device is always kept running there (the idle-pause
    // is disabled on web to avoid stale-buffer glitches), so the idle timeout
    // has no effect.
  }

  @override
  Future<PlayerErrors> stopAudioDevice({bool force = false}) async {
    // Web is single-threaded (no isolates) and the device change is instant,
    // so call the wasm function directly.
    final ret = wasmStopAudioDevice(force ? 1 : 0);
    return PlayerErrors.values[ret];
  }

  @override
  Future<PlayerErrors> startAudioDevice() async {
    // Web is single-threaded (no isolates) and the device change is instant,
    // so call the wasm function directly.
    final ret = wasmStartAudioDevice();
    return PlayerErrors.values[ret];
  }

  @override
  AudioDeviceState getAudioDeviceState() {
    return AudioDeviceState.fromValue(wasmGetAudioDeviceState());
  }

  /// Test-only no-op. Browser AudioContext interruptions are not driven by
  /// miniaudio notifications.
  void debugTriggerAudioInterruption({required bool began}) {}

  @override
  FutureOr<PlayerErrors> changeDevice(int deviceId) {
    return _enqueueEngineOp(() => _callEngineAsync('changeDevice', [deviceId]));
  }

  @override
  List<PlaybackDevice> listPlaybackDevices() {
    /// allocate 50 device strings
    final namesPtr = wasmMalloc(50 * 255);
    final deviceIdPtr = wasmMalloc(50 * 4);
    final isDefaultPtr = wasmMalloc(50 * 4);
    final nDevicesPtr = wasmMalloc(4); // 4 bytes for an int32

    wasmListPlaybackDevices(namesPtr, deviceIdPtr, isDefaultPtr, nDevicesPtr);

    final nDevices = wasmGetI32Value(nDevicesPtr, 'i32');
    final devices = <PlaybackDevice>[];
    for (var i = 0; i < nDevices; i++) {
      final namePtr = wasmGetI32Value(namesPtr + i * 4, 'i32');
      final name = wasmUtf8ToString(namePtr);
      final deviceId = wasmGetI32Value(
        wasmGetI32Value(deviceIdPtr + i * 4, 'i32'),
        'i32',
      );
      final isDefault = wasmGetI32Value(
        wasmGetI32Value(isDefaultPtr + i * 4, 'i32'),
        'i32',
      );

      devices.add(PlaybackDevice(deviceId, isDefault == 1, name));
    }

    wasmFreeListPlaybackDevices(namesPtr, deviceIdPtr, isDefaultPtr, nDevices);

    wasmFree(nDevicesPtr);
    wasmFree(deviceIdPtr);
    wasmFree(isDefaultPtr);
    wasmFree(namesPtr);

    return devices;
  }

  @override
  Future<int> getPlaybackDeviceSampleRate(int deviceId) {
    // After the engine ops asked for before it (see [_engineOpQueue]): in the
    // multi-threaded build an initEngine or a changeDevice suspended in the
    // module is in the middle of opening the device, on this same thread.
    return _enqueueEngineOp(
      () async => wasmGetPlaybackDeviceSampleRate(deviceId),
    );
  }

  @override
  void deinit() {
    // Synchronous when no engine op is in flight. Deferred only while an
    // ASYNCIFY-suspended initEngine holds init_deinit_mutex, or a suspended
    // changeDevice the pin a teardown waits for (see [_engineOpQueue]).
    _nativeCallSession++;
    _streamIds.clear();
    if (_engineOpsInFlight == 0) {
      _doDeinit();
      return;
    }
    _deinitQueued = true;
    unawaited(
      _enqueueEngineOp(() async {
        _doDeinit();
      }),
    );
  }

  void _doDeinit() {
    try {
      _freeRealtimeScratch();
      wasmDeinit();
    } on Object catch (e) {
      _log.warning('deinit() error: $e');
    }
  }

  @override
  bool isInited() {
    // A deinit was requested but is still queued behind an in-flight engine
    // op: the app already considers the engine gone.
    if (_deinitQueued) {
      return false;
    }
    // The module may still be loading (init_soloud.js instantiates it
    // asynchronously); treat that as "not initialized" instead of crashing.
    // Note that between the glue load and the end of the instantiation
    // `Module_soloud` is the factory function, so also guard against calling
    // into a module whose exports are not there yet (e.g. when instantiation
    // hangs or fails).
    if (!_isModuleInstantiated()) {
      return false;
    }
    // The multi-threaded WASM build uses SharedArrayBuffer for its memory and
    // therefore needs cross-origin isolation. That combination cannot happen
    // when the flavor is picked automatically (init_soloud.js loads the
    // MT build only when the page is isolated), but it can happen if the page
    // loads the MT glue script manually (`manual` flavor) without COOP/COEP
    // headers. Warn only in that case.
    if (flutterSoloudBuild != 'st' && isCrossOriginIsolated != true) {
      // ignore: avoid_print
      print(
        'flutter_soloud: WARNING! This web page is not cross-origin isolated. '
        'If you are loading the multi-threaded WASM build '
        '(libflutter_soloud_plugin_mt.js) manually, serve the app with '
        '`Cross-Origin-Opener-Policy: same-origin` and '
        '`Cross-Origin-Embedder-Policy: require-corp` headers, or let '
        'init_soloud.js pick the build automatically.',
      );
    }
    try {
      return wasmIsInited() == 1;
    } on Object {
      return false;
    }
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) loadFile(
    String completeFileName,
    LoadMode mode,
    int counter,
  ) {
    throw UnimplementedError(
      '[loadFile] in not supported on the web platfom! '
      'Please use [loadMem].',
    );
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) loadMem(
    String uniqueName,
    Uint8List buffer,
    LoadMode mode,
  ) {
    final hashPtr = wasmMalloc(4); // 4 bytes for an int32
    final bytesPtr = wasmMalloc(buffer.length);
    final pathPtr = _allocUtf8CString(uniqueName);
    try {
      /// Copy the buffer into WASM memory using the HEAPU8 view.
      final heapU8 = wasmHeapU8;
      heapU8.toDart.setAll(bytesPtr, buffer);

      final result = wasmLoadMem(
        pathPtr,
        bytesPtr,
        buffer.length,
        mode == LoadMode.memory ? 1 : 0,
        hashPtr,
      );

      /// "*" means unsigned int 32
      final hash = wasmGetI32Value(hashPtr, '*');
      final soundHash = SoundHash.fromValue(hash);
      return (error: PlayerErrors.values[result], soundHash: soundHash);
    } finally {
      wasmFree(hashPtr);
      wasmFree(bytesPtr);
      wasmFree(pathPtr);
    }
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) joinTwoSources(
    String uniqueName,
    Uint8List bufferLeft,
    Uint8List bufferRight,
  ) {
    final hashPtr = wasmMalloc(4); // 4 bytes for an int32
    final bytes1Ptr = wasmMalloc(bufferLeft.length);
    final bytes2Ptr = wasmMalloc(bufferRight.length);
    final pathPtr = _allocUtf8CString(uniqueName);
    try {
      /// Copy the buffers into WASM memory using the HEAPU8 view.
      final heapU8 = wasmHeapU8;
      heapU8.toDart.setAll(bytes1Ptr, bufferLeft);
      heapU8.toDart.setAll(bytes2Ptr, bufferRight);

      final result = wasmJoinTwoSources(
        pathPtr,
        bytes1Ptr,
        bytes2Ptr,
        bufferLeft.length,
        bufferRight.length,
        hashPtr,
      );

      /// "*" means unsigned int 32
      final hash = wasmGetI32Value(hashPtr, '*');
      final soundHash = SoundHash.fromValue(hash);
      return (error: PlayerErrors.values[result], soundHash: soundHash);
    } finally {
      wasmFree(hashPtr);
      wasmFree(bytes1Ptr);
      wasmFree(bytes2Ptr);
      wasmFree(pathPtr);
    }
  }

  /// Runs [callback], one of the app's stream or visualization callbacks,
  /// once the call into the module that raised it has returned.
  ///
  /// The module raises them on this thread from inside its own calls: from
  /// an export adding a stream's data or playing one, which holds the pins
  /// and locks a teardown waits for, and on the single-threaded build from
  /// the audio callback. MAIN_THREAD_ASYNC_EM_ASM made on the main thread
  /// runs at once, so both builds do. A [deinit] made from the callback
  /// there would wait for its own caller and hang the page. Microtasks run
  /// in the order they were queued, so a stream's events keep theirs.
  ///
  /// Dropped if the engine is torn down or initialized again before it
  /// runs (see [_nativeCallSession]): a callback queued with others, after
  /// one of them deinitialized the engine, is of an engine that is gone,
  /// and a feeder answering its request would only meet an exception.
  void _afterNativeCall(void Function() callback) {
    final session = _nativeCallSession;
    scheduleMicrotask(() {
      if (session == _nativeCallSession) callback();
    });
  }

  /// Bumped as the engine is torn down and as it is initialized: what
  /// [_afterNativeCall] queued under another value is dropped.
  int _nativeCallSession = 0;

  /// [_afterNativeCall] for a callback of the stream [hash], registered as
  /// [streamId] (see [_streamIds]): dropped also if the stream is disposed
  /// before it runs. Dropped at once if it was posted from the AudioWorklet
  /// thread by an engine session that has ended since ([generation]; see
  /// [_isCurrentEngine]).
  void _afterStreamCall(
    int hash,
    int streamId,
    JSNumber? generation,
    void Function() callback,
  ) {
    if (!_isCurrentEngine(generation)) return;
    _afterNativeCall(() {
      if (_streamIds[hash] == streamId) callback();
    });
  }

  /// Whether a stream callback posted with [generation] comes from the
  /// engine session now running. The AudioWorklet thread posts them to this
  /// one with the session it raised them in (see engineGeneration in
  /// bindings.cpp): one posted before a teardown and delivered after it is
  /// of an engine that is gone, and its stream with it. A callback raised on
  /// this thread comes without one, from the session running.
  static bool _isCurrentEngine(JSNumber? generation) =>
      generation == null ||
      generation.toDartInt.toUnsigned(32) ==
          wasmGetEngineGeneration().toUnsigned(32);

  /// The streams set up through this binding, by sound hash, each with an
  /// id of its own: what a stream's callbacks queued is dropped if the
  /// stream has been disposed by the time it runs, and with it the stream's
  /// id is gone, or another stream's in its place.
  final Map<int, int> _streamIds = {};
  int _nextStreamId = 0;

  /// Registers the stream [hash] in [_streamIds] and returns its id.
  int _addStream(int hash) => _streamIds[hash] = ++_nextStreamId;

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
    final hashPtr = wasmMalloc(4); // 4 bytes for an int32
    final result = wasmSetBufferStream(
      hashPtr,
      maxBufferSize,
      bufferingType.index,
      bufferingTimeNeeds,
      sampleRate,
      channels,
      format,
      // not used on C side. The callback is set below on the JS side. Setting
      // this to 1 to tell C that we have a callback.
      onBuffering == null ? 0 : 1,
      onMetadata == null ? 0 : 1,
    );
    final hash = wasmGetI32Value(hashPtr, 'i32');
    final soundHash = SoundHash.fromValue(hash);
    final ret = (error: PlayerErrors.values[result], soundHash: soundHash);
    wasmFree(hashPtr);

    final streamId = _addStream(hash);

    if (onBuffering != null) {
      // Create a new JS function named `dartOnBufferingCallback_$hash`.
      // To the function name is added the hash of the sound to make it unique.
      // This is done to prevent collisions with other sounds.
      // On the C++ side, this new function is called in `audiobuffer.cpp`
      // within the `addData()` method (which then calls `onBuffering()`
      // callback) when a playing handle reach the end of the buffer or
      // there is enough audio data to start playing it again.
      // If you change `dartOnBufferingCallback_$hash` name, you need to
      // change it on the C++ side as well.
      globalThis.setProperty(
        'dartOnBufferingCallback_$hash'.toJS,
        // The handle arrives as a signed 32-bit number; handles are unsigned.
        ((bool isBuffering, int handle, double time, [JSNumber? generation]) {
          _afterStreamCall(
            hash,
            streamId,
            generation,
            () => onBuffering(isBuffering, handle.toUnsigned(32), time),
          );
        }).toJS,
      );
    }

    if (onMetadata != null) {
      // For web, create a JS-interop compatible callback wrapper
      @JSExport()
      void webMetadataCallback(JSNumber metadataPtr, [JSNumber? generation]) {
        // The struct lives only for this call: [onMetadata] reads it now
        // and runs the app's callback after the call (see
        // [_afterNativeCall]).
        if (!_isCurrentEngine(generation) || _streamIds[hash] != streamId) {
          return;
        }
        onMetadata(metadataPtr.toDartInt);
      }

      // Register the callback with the JS runtime
      globalThis.setProperty(
        'dartOnMetadataCallback_$hash'.toJS,
        webMetadataCallback.toJS,
      );
    }

    return ret;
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
    final hashPtr = wasmMalloc(4); // 4 bytes for an int32
    final result = wasmSetPullBufferStream(
      hashPtr,
      bufferSizeBytes,
      bufferTriggerPosition,
      sampleRate,
      channels,
      format,
      wasmBigInt(audioSizeBytes.toString()),
      onBuffering == null ? 0 : 1,
      onMetadata == null ? 0 : 1,
      onMoreDataIsNeeded == null ? 0 : 1,
      onAudioDuration == null ? 0 : 1,
    );
    final hash = wasmGetI32Value(hashPtr, 'i32');
    final soundHash = SoundHash.fromValue(hash);
    final ret = (error: PlayerErrors.values[result], soundHash: soundHash);
    wasmFree(hashPtr);

    final streamId = _addStream(hash);

    if (onBuffering != null) {
      globalThis.setProperty(
        'dartOnBufferingCallback_$hash'.toJS,
        // The handle arrives as a signed 32-bit number; handles are unsigned.
        ((bool isBuffering, int handle, double time, [JSNumber? generation]) {
          _afterStreamCall(
            hash,
            streamId,
            generation,
            () => onBuffering(isBuffering, handle.toUnsigned(32), time),
          );
        }).toJS,
      );
    }

    if (onMetadata != null) {
      @JSExport()
      void webMetadataCallback(JSNumber metadataPtr, [JSNumber? generation]) {
        // The struct lives only for this call: [onMetadata] reads it now
        // and runs the app's callback after the call (see
        // [_afterNativeCall]).
        if (!_isCurrentEngine(generation) || _streamIds[hash] != streamId) {
          return;
        }
        onMetadata(metadataPtr.toDartInt);
      }

      globalThis.setProperty(
        'dartOnMetadataCallback_$hash'.toJS,
        webMetadataCallback.toJS,
      );
    }

    if (onMoreDataIsNeeded != null) {
      @JSExport()
      void webMoreDataIsNeededCallback(int offset, [JSNumber? generation]) {
        // The C++ side passes the offset as a 64-bit integer, which the
        // web target represents as a JS BigInt. Accepting [int] here lets
        // the runtime convert the BigInt to a Dart integer automatically.
        // Data the callback adds goes in once the call that asked for it
        // has returned.
        _afterStreamCall(
          hash,
          streamId,
          generation,
          () => onMoreDataIsNeeded(offset),
        );
      }

      globalThis.setProperty(
        'dartOnMoreDataIsNeededCallback_$hash'.toJS,
        webMoreDataIsNeededCallback.toJS,
      );
      // The C++ side does not request the first chunk on the web because the
      // callback is registered only after the WASM call returns. Fire the
      // initial request after the current call stack so callers can finish
      // assigning the returned [SoundHash] before the callback runs.
      _afterStreamCall(hash, streamId, null, () => onMoreDataIsNeeded(0));
    }

    if (onAudioDuration != null) {
      @JSExport()
      void webAudioDurationCallback(JSNumber duration, [JSNumber? generation]) {
        final seconds = duration.toDartDouble;
        _afterStreamCall(
          hash,
          streamId,
          generation,
          () => onAudioDuration(seconds),
        );
      }

      globalThis.setProperty(
        'dartOnAudioDurationCallback_$hash'.toJS,
        webAudioDurationCallback.toJS,
      );

      // For PCM formats the C++ side reports the duration, computed from the
      // declared size and format, from inside the WASM call above: before
      // the callback was registered, so it is lost. Report it here, the same
      // way (src/audiobuffer/pull_buffer_stream.cpp, setup()).
      final bytesPerSample = switch (format) {
        _ when format == BufferType.s8.value => 1,
        _ when format == BufferType.s16le.value => 2,
        _ when format == BufferType.auto.value => 0,
        _ => 4,
      };
      final bytesPerSecond = sampleRate * channels * bytesPerSample;
      if (ret.error == PlayerErrors.noError && bytesPerSecond > 0) {
        final duration = audioSizeBytes / bytesPerSecond;
        _afterStreamCall(hash, streamId, null, () => onAudioDuration(duration));
      }
    }

    return ret;
  }

  @override
  PlayerErrors resetPullBufferStream(SoundHash soundHash) {
    final result = wasmResetPullBufferStream(soundHash.hash);
    return PlayerErrors.values[result];
  }

  @override
  PlayerErrors addPullBufferDataStream(
    int hash,
    Uint8List audioChunk, {
    int? offset,
  }) {
    final audioChunkPtr = wasmMalloc(audioChunk.length);
    try {
      wasmHeapU8.toDart.setAll(audioChunkPtr, audioChunk);
      final result = wasmAddPullBufferDataStream(
        hash,
        audioChunkPtr,
        audioChunk.length,
        // The bits of -1 are UINT64_MAX, the offset that appends.
        wasmBigInt((offset ?? -1).toString()),
      );
      return PlayerErrors.values[result];
    } finally {
      wasmFree(audioChunkPtr);
    }
  }

  @override
  ({PlayerErrors error, double startTime, double endTime})
  getPullBufferTimeRange(int hash) {
    final startTimePtr = wasmMalloc(8); // 8 bytes for a double
    final endTimePtr = wasmMalloc(8);

    final result = wasmGetPullBufferTimeRange(hash, startTimePtr, endTimePtr);

    final startTime = wasmGetF64Value(startTimePtr, 'double');
    final endTime = wasmGetF64Value(endTimePtr, 'double');

    wasmFree(startTimePtr);
    wasmFree(endTimePtr);

    return (
      error: PlayerErrors.values[result],
      startTime: startTime,
      endTime: endTime,
    );
  }

  @override
  PlayerErrors resetBufferStream(SoundHash soundHash) {
    final result = wasmResetBufferStream(soundHash.hash);
    return PlayerErrors.values[result];
  }

  @override
  Future<({int sampleRate, int channels, Float32List samples})?>
  decodeAudioDataWeb(Uint8List bytes) => jsDecodeAudioDataWeb(bytes);

  @override
  ({PlayerErrors error, double value}) getStreamTimeConsumed(
    SoundHash soundHash,
  ) {
    final valuePtr = wasmMalloc(4); // 4 bytes for a float
    final result = wasmGetStreamTimeConsumed(soundHash.hash, valuePtr);
    final value = wasmGetF32Value(valuePtr, 'float');
    wasmFree(valuePtr);

    return (error: PlayerErrors.values[result], value: value);
  }

  @override
  PlayerErrors setBufferIcyMetaInt(SoundHash soundHash, int icyMetaInt) {
    final result = wasmSetBufferIcyMetaInt(soundHash.hash, icyMetaInt);
    return PlayerErrors.values[result];
  }

  @override
  PlayerErrors addAudioDataStream(int hash, Uint8List audioChunk) {
    final audioChunkPtr = wasmMalloc(audioChunk.length);

    /// Copy the audio chunk into WASM memory using the HEAPU8 view.
    final heapU8 = wasmHeapU8;
    heapU8.toDart.setAll(audioChunkPtr, audioChunk);

    final result = wasmAddAudioDataStream(
      hash,
      audioChunkPtr,
      audioChunk.length,
    );
    wasmFree(audioChunkPtr);

    return PlayerErrors.values[result];
  }

  @override
  PlayerErrors setDataIsEnded(SoundHash soundHash) {
    final result = wasmSetDataIsEnded(soundHash.hash);
    return PlayerErrors.values[result];
  }

  @override
  ({PlayerErrors error, int sizeInBytes}) getBufferSize(SoundHash soundHash) {
    final sizeInBytesPtr = wasmMalloc(4);
    final result = wasmGetBufferSize(soundHash.hash, sizeInBytesPtr);
    final sizeInBytes = wasmGetI32Value(sizeInBytesPtr, 'i32');
    wasmFree(sizeInBytesPtr);

    final ret = (error: PlayerErrors.values[result], sizeInBytes: sizeInBytes);
    return ret;
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) loadWaveform(
    WaveForm waveform,
    bool superWave,
    double scale,
    double detune,
  ) {
    final hashPtr = wasmMalloc(4); // 4 bytes for an int32
    final result = wasmLoadWaveform(
      waveform.index,
      superWave,
      scale,
      detune,
      hashPtr,
    );

    /// "*" means unsigned int 32
    final hash = wasmGetI32Value(hashPtr, 'i32');
    final soundHash = SoundHash.fromValue(hash);
    final ret = (error: PlayerErrors.values[result], soundHash: soundHash);
    wasmFree(hashPtr);

    return ret;
  }

  @override
  void setWaveformScale(SoundHash hash, double newScale) {
    return wasmSetWaveformScale(hash.hash, newScale);
  }

  @override
  void setWaveformDetune(SoundHash hash, double newDetune) {
    return wasmSetWaveformDetune(hash.hash, newDetune);
  }

  @override
  void setWaveformFreq(SoundHash hash, double newFreq) {
    return wasmSetWaveformFreq(hash.hash, newFreq);
  }

  @override
  void setWaveformSuperWave(SoundHash hash, int superwave) {
    return wasmSetSuperWave(hash.hash, superwave);
  }

  @override
  void setWaveform(SoundHash hash, WaveForm newWaveform) {
    return wasmSetWaveform(hash.hash, newWaveform.index);
  }

  @override
  ({PlayerErrors error, SoundHandle handle}) speechText(String textToSpeech) {
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final textToSpeechPtr = _allocUtf8CString(textToSpeech);
    try {
      final result = wasmSpeechText(textToSpeechPtr, handlePtr);
      final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
      return (
        error: PlayerErrors.values[result],
        handle: SoundHandle(newHandle),
      );
    } finally {
      wasmFree(textToSpeechPtr);
      wasmFree(handlePtr);
    }
  }

  @override
  PlayerErrors pauseSwitch(SoundHandle handle) {
    return PlayerErrors.values[wasmPauseSwitch(handle.id)];
  }

  @override
  PlayerErrors setPause(
    SoundHandle handle,
    int pause, {
    Duration fade = Duration.zero,
  }) {
    if (fade == Duration.zero) {
      return PlayerErrors.values[wasmSetPause(handle.id, pause)];
    }
    return PlayerErrors.values[wasmSetPauseWithFade(
      handle.id,
      pause,
      fade.toDouble(),
    )];
  }

  @override
  bool getPause(SoundHandle handle) {
    return wasmGetPause(handle.id) == 1;
  }

  @override
  PlayerErrors setRelativePlaySpeed(SoundHandle handle, double speed) {
    return PlayerErrors.values[wasmSetRelativePlaySpeed(handle.id, speed)];
  }

  @override
  PlayerErrors setReverse(SoundHandle handle, bool reverse) {
    return PlayerErrors.values[wasmSetReverse(handle.id, reverse ? 1 : 0)];
  }

  @override
  ({PlayerErrors error, double position}) scratchBegin(SoundHandle handle) {
    final positionPtr = wasmMalloc(8); // 8 bytes for a double
    final result = wasmScratchBegin(handle.id, positionPtr);
    final position = wasmGetF64Value(positionPtr, 'double');
    wasmFree(positionPtr);
    return (error: PlayerErrors.values[result], position: position);
  }

  @override
  PlayerErrors scratchTo(
    SoundHandle handle,
    double position,
    double timeStamp,
  ) {
    return PlayerErrors.values[wasmScratchTo(handle.id, position, timeStamp)];
  }

  @override
  PlayerErrors scratchEnd(SoundHandle handle, double inertia) {
    return PlayerErrors.values[wasmScratchEnd(handle.id, inertia)];
  }

  @override
  double getRelativePlaySpeed(SoundHandle handle) {
    return wasmGetRelativePlaySpeed(handle.id);
  }

  @override
  double getApproximateVolume(int channel) {
    return wasmGetApproximateVolume(channel);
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
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final preservesPtr = wasmMalloc(4);
    final result = preservePitch != null
        ? wasmPlayWithPreservePitch(
            soundHash.hash,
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
            handlePtr,
            preservesPtr,
          )
        : fadeIn > Duration.zero
        ? wasmPlayWithFadeIn(
            soundHash.hash,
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
            handlePtr,
          )
        : wasmPlay(
            soundHash.hash,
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
            handlePtr,
          );

    /// "*" means unsigned int 32
    final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
    final ret = (
      error: PlayerErrors.values[result],
      newHandle: SoundHandle(newHandle),
      // Written by the exports with the pitch kept only: the other
      // plays leave the memory of wasmMalloc as it is.
      preservesPitch:
          preservePitch != null && wasmGetI32Value(preservesPtr, 'i32') != 0,
    );
    wasmFree(handlePtr);
    wasmFree(preservesPtr);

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
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final preservesPtr = wasmMalloc(4);
    final result = preservePitch != null
        ? wasmPlayTimedWithPreservePitch(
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
            handlePtr,
            preservesPtr,
          )
        : repeatEvery == null
        ? wasmPlayClocked(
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
            handlePtr,
          )
        : wasmPlayRepeating(
            soundHash.hash,
            true,
            soundTime.toDouble(),
            0,
            repeatEvery.toDouble(),
            busId,
            volume,
            pan,
            scale,
            handlePtr,
          );

    /// "*" means unsigned int 32
    final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
    final ret = (
      error: PlayerErrors.values[result],
      newHandle: SoundHandle(newHandle),
      // Written by the exports with the pitch kept only: the other
      // plays leave the memory of wasmMalloc as it is.
      preservesPitch:
          preservePitch != null && wasmGetI32Value(preservesPtr, 'i32') != 0,
    );
    wasmFree(handlePtr);
    wasmFree(preservesPtr);

    return ret;
  }

  @override
  void setDelaySamples(SoundHandle handle, int samples) {
    wasmSetDelaySamples(handle.id, samples);
  }

  @override
  Duration getStreamTime(SoundHandle handle) {
    return wasmGetStreamTime(handle.id).toDuration();
  }

  @override
  void resetStreamTime() {
    wasmResetStreamTime();
  }

  @override
  Duration getEngineTime() {
    return wasmGetEngineTime().toDuration();
  }

  @override
  Duration getPlayheadTime() {
    // The render-ahead ring is native-only for now; on web the playhead is
    // the mix clock.
    return getEngineTime();
  }

  @override
  Duration getOutputLatency() {
    return Duration.zero;
  }

  @override
  Duration getHardwareOutputLatency() {
    try {
      return wasmGetHardwareOutputLatency().toDuration();
    } catch (_) {
      return Duration.zero;
    }
  }

  @override
  bool isRenderAheadEnabled() {
    return false;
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
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final preservesPtr = wasmMalloc(4);
    final result = preservePitch != null
        ? wasmPlayTimedWithPreservePitch(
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
            handlePtr,
            preservesPtr,
          )
        : repeatEvery == null
        ? wasmPlayScheduled(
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
            handlePtr,
          )
        : wasmPlayRepeating(
            soundHash.hash,
            false,
            atTime.toDouble(),
            duration.toDouble(),
            repeatEvery.toDouble(),
            busId,
            volume,
            pan,
            scale,
            handlePtr,
          );

    /// "*" means unsigned int 32
    final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
    final ret = (
      error: PlayerErrors.values[result],
      newHandle: SoundHandle(newHandle),
      // Written by the exports with the pitch kept only: the other
      // plays leave the memory of wasmMalloc as it is.
      preservesPitch:
          preservePitch != null && wasmGetI32Value(preservesPtr, 'i32') != 0,
    );
    wasmFree(handlePtr);
    wasmFree(preservesPtr);

    return ret;
  }

  @override
  void stopRepeating(SoundHandle handle) {
    wasmStopRepeating(handle.id);
  }

  @override
  void stopScheduled(
    SoundHandle handle,
    Duration atTime, {
    Duration fadeOut = Duration.zero,
  }) {
    if (fadeOut == Duration.zero) {
      wasmStopScheduled(handle.id, atTime.toDouble());
    } else {
      wasmStopScheduledWithFade(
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
    wasmFadeScheduled(
      handle.id,
      atTime.toDouble(),
      to,
      time.toDouble(),
      thenStop ? 1 : 0,
    );
  }

  @override
  PlayerErrors stop(SoundHandle handle, {Duration fadeOut = Duration.zero}) {
    if (fadeOut == Duration.zero) {
      return PlayerErrors.values[wasmStop(handle.id)];
    }
    return PlayerErrors.values[wasmStopWithFade(handle.id, fadeOut.toDouble())];
  }

  @override
  void stopAll({Duration fadeOut = Duration.zero}) {
    if (fadeOut == Duration.zero) {
      wasmStopAll();
    } else {
      wasmStopAllWithFade(fadeOut.toDouble());
    }
  }

  @override
  void stopAudioSource(
    SoundHash soundHash, {
    Duration fadeOut = Duration.zero,
  }) {
    if (fadeOut == Duration.zero) {
      wasmStopAudioSource(soundHash.hash);
    } else {
      wasmStopAudioSourceWithFade(soundHash.hash, fadeOut.toDouble());
    }
  }

  @override
  void disposeSound(SoundHash soundHash) {
    _streamIds.remove(soundHash.hash);
    try {
      wasmDisposeSound(soundHash.hash);
    } catch (e) {
      _log.warning('disposeSound() error: $e');
    }
  }

  @override
  void disposeAllSound() {
    // Synchronous, as disposeSound() is, also while an engine op is
    // suspended (see [_engineOpQueue]): the native call takes neither
    // init_deinit_mutex nor loadMutex, and waits for no pin. Of the locks a
    // suspended changeDevice holds it takes only gDeviceOperationMutex, in
    // the idle check's pause (which leaves the device alone on the web): a
    // recursive mutex, which this thread holds already. During a suspended
    // initEngine the engine isn't initialized yet, and it disposes nothing.
    _streamIds.clear();
    try {
      wasmDisposeAllSound();
    } on Object catch (e) {
      _log.warning('disposeAllSound() error: $e');
    }
  }

  @override
  bool getLooping(SoundHandle handle) {
    return wasmGetLooping(handle.id) == 1;
  }

  @override
  void setLooping(SoundHandle handle, bool enable) {
    return wasmSetLooping(handle.id, enable ? 1 : 0);
  }

  @override
  Duration getLoopPoint(SoundHandle handle) {
    return wasmGetLoopPoint(handle.id).toDuration();
  }

  @override
  void setLoopPoint(SoundHandle handle, Duration timestamp) {
    wasmSetLoopPoint(handle.id, timestamp.toDouble());
  }

  @override
  Duration? getLoopEndPoint(SoundHandle handle) {
    final seconds = wasmGetLoopEndPoint(handle.id);
    return seconds > 0 ? seconds.toDuration() : null;
  }

  @override
  void setLoopEndPoint(SoundHandle handle, Duration? timestamp) {
    wasmSetLoopEndPoint(handle.id, timestamp?.toDouble() ?? 0);
  }

  @override
  Duration getLoopFadeTime(SoundHandle handle) {
    return wasmGetLoopFadeTime(handle.id).toDuration();
  }

  @override
  void setLoopFadeTime(SoundHandle handle, Duration time) {
    wasmSetLoopFadeTime(handle.id, time.toDouble());
  }

  void Function(int sourceId, AudioVisualizationData data)?
  _visualizationCallback;

  void _setupWasmVisualizationCallback() {
    /// [dataPtr] points to the packet in the wasm heap: [channelCount] wave
    /// windows of [waveSamples] floats followed by [channelCount] FFT windows
    /// of [fftSamples] floats. It is only valid during this call.
    @JSExport()
    void webVisualizationCallback(
      JSNumber sourceId,
      JSNumber channelCount,
      JSNumber dataPtr,
      JSNumber waveSamples,
      JSNumber fftSamples,
    ) {
      final callback = _visualizationCallback;
      if (callback == null) return;

      final cCount = channelCount.toDartInt;
      final data = dataPtr.toDartInt;
      final wSamples = waveSamples.toDartInt;
      final fSamples = fftSamples.toDartInt;
      if (data == 0) return;

      final heap = wasmHeapF32.toDart;
      final waveStart = data >> 2;
      final fftStart = waveStart + cCount * wSamples;
      final id = sourceId.toDartInt;
      // Copied now, delivered after the call (see [_afterNativeCall]).
      final packet = AudioVisualizationData(
        channelCount: cCount,
        wave: [
          for (var c = 0; c < cCount && wSamples > 0; c++)
            heap.sublist(
              waveStart + c * wSamples,
              waveStart + (c + 1) * wSamples,
            ),
        ],
        fft: [
          for (var c = 0; c < cCount && fSamples > 0; c++)
            heap.sublist(
              fftStart + c * fSamples,
              fftStart + (c + 1) * fSamples,
            ),
        ],
      );
      _afterNativeCall(() => callback(id, packet));
    }

    globalThis.setProperty(
      '_wasmVisualizationCallback'.toJS,
      webVisualizationCallback.toJS,
    );
  }

  @override
  void setVisualizationCallback(
    void Function(int sourceId, AudioVisualizationData data)? callback,
  ) {
    _visualizationCallback = callback;
    if (callback != null) {
      _setupWasmVisualizationCallback();
    }
  }

  @override
  PlayerErrors setVisualizationEnabled(
    bool enabled, {
    int windowSize = 256,
    VisualizationKind kind = VisualizationKind.waveAndFft,
    int channel = VisualizationChannel.merged,
  }) {
    if (enabled && _visualizationCallback != null) {
      _setupWasmVisualizationCallback();
    }
    final ret = wasmSetVisualizationEnabled(
      enabled ? 1 : 0,
      windowSize,
      kind.value,
      channel,
    );
    return PlayerErrors.values[ret];
  }

  @override
  bool getVisualizationEnabled() {
    return wasmGetVisualizationEnabled() == 1;
  }

  @override
  void setFftSmoothing(double smooth, double attack) {
    wasmSetFftSmoothing(smooth, attack);
  }

  @override
  void setFftDecibelRange(double minDecibels, double maxDecibels) {
    wasmSetFftDecibelRange(minDecibels, maxDecibels);
  }

  @override
  Duration getLength(SoundHash soundHash) {
    return wasmGetLength(soundHash.hash).toDuration();
  }

  @override
  int seek(SoundHandle handle, Duration time) {
    return wasmSeek(handle.id, time.toDouble());
  }

  @override
  PlayerErrors seekFadeOut(SoundHandle handle, Duration fade) {
    return PlayerErrors.values[wasmSeekFadeOut(handle.id, fade.toDouble())];
  }

  @override
  Duration getFadeOutTimeLeft(SoundHandle handle) {
    return wasmGetFadeOutTimeLeft(handle.id).toDuration();
  }

  @override
  PlayerErrors seekFadeIn(SoundHandle handle, Duration fade) {
    return PlayerErrors.values[wasmSeekFadeIn(handle.id, fade.toDouble())];
  }

  @override
  Duration getPosition(SoundHandle handle) {
    return wasmGetPosition(handle.id).toDuration();
  }

  @override
  double getGlobalVolume() {
    return wasmGetGlobalVolume();
  }

  @override
  int setGlobalVolume(double volume) {
    return wasmSetGlobalVolume(volume);
  }

  @override
  double getVolume(SoundHandle handle) {
    return wasmGetVolume(handle.id);
  }

  @override
  int setVolume(SoundHandle handle, double volume) {
    return wasmSetVolume(handle.id, volume);
  }

  @override
  double getPan(SoundHandle handle) {
    return wasmGetPan(handle.id);
  }

  @override
  void setPan(SoundHandle handle, double pan) {
    return wasmSetPan(handle.id, pan);
  }

  @override
  void setPanAbsolute(SoundHandle handle, double panLeft, double panRight) {
    return wasmSetPanAbsolute(handle.id, panLeft, panRight);
  }

  @override
  bool getIsValidVoiceHandle(SoundHandle handle) {
    return wasmGetIsValidVoiceHandle(handle.id) == 1;
  }

  @override
  int getActiveVoiceCount() {
    return wasmGetActiveVoiceCount();
  }

  @override
  int countAudioSource(SoundHash soundHash) {
    return wasmCountAudioSource(soundHash.hash);
  }

  @override
  int getVoiceCount() {
    return wasmGetVoiceCount();
  }

  @override
  bool getProtectVoice(SoundHandle handle) {
    return wasmGetProtectVoice(handle.id) == 1;
  }

  @override
  PlayerErrors setPreservePitch(
    SoundHandle handle,
    bool preserve,
    PreservePitchMode mode,
  ) {
    return PlayerErrors.values[wasmSetPreservePitch(
      handle.id,
      preserve ? 1 : 0,
      mode.value,
    )];
  }

  @override
  bool getPreservePitch(SoundHandle handle) {
    return wasmGetPreservePitch(handle.id) == 1;
  }

  @override
  void setProtectVoice(SoundHandle handle, bool protect) {
    return wasmSetProtectVoice(handle.id, protect ? 1 : 0);
  }

  @override
  void setInaudibleBehavior(SoundHandle handle, bool mustTick, bool kill) {
    return wasmSetInaudibleBehavior(handle.id, mustTick, kill);
  }

  @override
  int getMaxActiveVoiceCount() {
    return wasmGetMaxActiveVoiceCount();
  }

  @override
  void setMaxActiveVoiceCount(int maxVoiceCount) {
    return wasmSetMaxActiveVoiceCount(maxVoiceCount);
  }

  /////////////////////////////////////////
  /// voice groups
  /////////////////////////////////////////

  @override
  SoundHandle createVoiceGroup() {
    /// The group handle returned has the sign bit flagged because int returns
    /// a unsigned 32 bit value (0xfffff000 | index) but Dart int is signed.
    /// Since on the web the int is a signed 32 bit, a negative number
    /// will be returned.
    /// The handle returned from "handle Soloud::createVoiceGroup()" function
    /// in "soloud_core_voicegroup.cpp" is 0xfffff000 | index, which is
    /// a negative number when interpreted as a signed 32-bit integer. So we
    /// need to convert it to unsigned 32-bit.
    /// A return value of 0 means error.
    final raw = wasmCreateVoiceGroup().toUnsigned(32);
    if (raw == 0) return const SoundHandle.error();
    return SoundHandle(raw);
  }

  @override
  void destroyVoiceGroup(SoundHandle handle) {
    return wasmDestroyVoiceGroup(handle.id);
  }

  @override
  void addVoicesToGroup(
    SoundHandle voiceGroupHandle,
    List<SoundHandle> voiceHandles,
  ) {
    for (final handle in voiceHandles) {
      wasmAddVoiceToGroup(voiceGroupHandle.id, handle.id);
    }
  }

  @override
  bool isVoiceGroup(SoundHandle handle) {
    return wasmIsVoiceGroup(handle.id) == 1;
  }

  @override
  bool isVoiceGroupEmpty(SoundHandle handle) {
    return wasmIsVoiceGroupEmpty(handle.id) == 1;
  }

  // ///////////////////////////////////////
  //  faders
  // ///////////////////////////////////////

  @override
  PlayerErrors fadeGlobalVolume(double to, Duration duration) {
    final e = wasmFadeGlobalVolume(to, duration.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors fadeVolume(SoundHandle handle, double to, Duration duration) {
    final e = wasmFadeVolume(handle.id, to, duration.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors fadePan(SoundHandle handle, double to, Duration duration) {
    final e = wasmFadePan(handle.id, to, duration.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors fadeRelativePlaySpeed(
    SoundHandle handle,
    double to,
    Duration time,
  ) {
    final e = wasmFadeRelativePlaySpeed(handle.id, to, time.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors schedulePause(SoundHandle handle, Duration duration) {
    final e = wasmSchedulePause(handle.id, duration.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors scheduleStop(
    SoundHandle handle,
    Duration duration, {
    Duration fadeOut = Duration.zero,
  }) {
    final e = fadeOut == Duration.zero
        ? wasmScheduleStop(handle.id, duration.toDouble())
        : wasmScheduleStopWithFade(
            handle.id,
            duration.toDouble(),
            fadeOut.toDouble(),
          );
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors oscillateVolume(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    final e = wasmOscillateVolume(handle.id, from, to, time.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors oscillatePan(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    final e = wasmOscillatePan(handle.id, from, to, time.toDouble());
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors oscillateRelativePlaySpeed(
    SoundHandle handle,
    double from,
    double to,
    Duration time,
  ) {
    final e = wasmOscillateRelativePlaySpeed(
      handle.id,
      from,
      to,
      time.toDouble(),
    );
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors oscillateGlobalVolume(double from, double to, Duration time) {
    final e = wasmOscillateGlobalVolume(from, to, time.toDouble());
    return PlayerErrors.values[e];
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
    final e = wasmFadeFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      filterType.index,
      attributeId,
      to,
      time,
    );
    return PlayerErrors.values[e];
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
    final e = wasmOscillateFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      filterType.index,
      attributeId,
      from,
      to,
      time,
    );
    return PlayerErrors.values[e];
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
    // ignore: omit_local_variable_types
    final idPtr = wasmMalloc(4); // 4 bytes for an int32
    final e = wasmIsFilterActive(
      soundHash?.hash ?? 0,
      busId ?? 0,
      filterType.index,
      idPtr,
    );
    final index = wasmGetI32Value(idPtr, 'i32');
    final ret = (error: PlayerErrors.values[e], index: index);
    wasmFree(idPtr);
    return ret;
  }

  @override
  ({PlayerErrors error, List<String> names}) getFilterParamNames(
    FilterType filterType,
  ) {
    final paramsCountPtr = wasmMalloc(4); // 4 bytes for an int32
    final namesPtr = wasmMalloc(_maxFilterParamNames * 4);
    var paramsCount = 0;
    try {
      final e = wasmGetFilterParamNames(
        filterType.index,
        paramsCountPtr,
        namesPtr,
      );

      paramsCount = wasmGetI32Value(paramsCountPtr, 'i32');
      if (paramsCount > _maxFilterParamNames) {
        paramsCount = _maxFilterParamNames;
      }
      final pNames = <String>[];
      for (var i = 0; i < paramsCount; i++) {
        pNames.add(wasmUtf8ToString(wasmGetI32Value(namesPtr + i * 4, 'i32')));
      }
      return (error: PlayerErrors.values[e], names: pNames);
    } finally {
      // Each name is allocated by the module with malloc(). Free them all
      // here, even if one could not be read.
      for (var i = 0; i < paramsCount; i++) {
        wasmFree(wasmGetI32Value(namesPtr + i * 4, 'i32'));
      }
      wasmFree(namesPtr);
      wasmFree(paramsCountPtr);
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
        ? wasmAddFilterWithFade(
            soundHash?.hash ?? 0,
            busId ?? 0,
            filterType.index,
            -1,
            index,
            fade.toDouble(),
          )
        : wasmAddFilter(
            soundHash?.hash ?? 0,
            busId ?? 0,
            filterType.index,
            index,
          );
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors fadeOutFilter(
    FilterType filterType,
    Duration fade, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  }) {
    final e = wasmFadeOutFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      filterType.index,
      customFilterId,
      fade.toDouble(),
    );
    return PlayerErrors.values[e];
  }

  @override
  ({PlayerErrors error, int state}) getFilterFadeOutState(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
    int customFilterId = 0,
  }) {
    final statePtr = wasmMalloc(4); // 4 bytes for an int32
    final e = wasmGetFilterFadeOutState(
      soundHash?.hash ?? 0,
      busId ?? 0,
      filterType.index,
      customFilterId,
      statePtr,
    );
    final ret = (
      error: PlayerErrors.values[e],
      state: wasmGetI32Value(statePtr, 'i32'),
    );
    wasmFree(statePtr);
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
    final e = wasmMoveFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      filterType.index,
      customFilterId,
      index,
    );
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors removeFilter(
    FilterType filterType, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final e = wasmRemoveFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      filterType.index,
    );
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors setFilterParams(
    FilterType filterType,
    int attributeId,
    double value, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = wasmSetFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      filterType.index,
      attributeId,
      value,
    );
    return PlayerErrors.values[e];
  }

  @override
  ({PlayerErrors error, double value}) getFilterParams(
    FilterType filterType,
    int attributeId, {
    SoundHandle? handle,
    int? busId,
  }) {
    final paramValuePtr = wasmMalloc(4);
    final error = wasmGetFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      filterType.index,
      attributeId,
      paramValuePtr,
    );
    final ret = wasmGetF32Value(paramValuePtr, 'float');
    wasmFree(paramValuePtr);
    return (error: PlayerErrors.values[error], value: ret);
  }

  // //////////////////////////////////////
  // 3D audio methods
  // //////////////////////////////////////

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
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final preservesPtr = wasmMalloc(4);
    final result = preservePitch != null
        ? wasmPlay3dWithPreservePitch(
            soundHash.hash,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            paused ? 1 : 0,
            looping ? 1 : 0,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            fadeIn.toDouble(),
            preservePitch.value,
            handlePtr,
            preservesPtr,
          )
        : fadeIn > Duration.zero
        ? wasmPlay3dWithFadeIn(
            soundHash.hash,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            paused ? 1 : 0,
            looping ? 1 : 0,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            fadeIn.toDouble(),
            handlePtr,
          )
        : wasmPlay3d(
            soundHash.hash,
            busId,
            posX,
            posY,
            posZ,
            velX,
            velY,
            velZ,
            volume,
            paused ? 1 : 0,
            looping ? 1 : 0,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            scale,
            handlePtr,
          );

    /// "*" means unsigned int 32
    final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
    final ret = (
      error: PlayerErrors.values[result],
      newHandle: SoundHandle(newHandle),
      // Written by the exports with the pitch kept only: the other
      // plays leave the memory of wasmMalloc as it is.
      preservesPitch:
          preservePitch != null && wasmGetI32Value(preservesPtr, 'i32') != 0,
    );
    wasmFree(handlePtr);
    wasmFree(preservesPtr);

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
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final preservesPtr = wasmMalloc(4);
    final result = preservePitch != null
        ? wasmPlay3dTimedWithPreservePitch(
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
            looping ? 1 : 0,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            repeatEvery?.toDouble() ?? 0,
            preservePitch.value,
            handlePtr,
            preservesPtr,
          )
        : repeatEvery == null
        ? wasmPlay3dClocked(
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
            looping ? 1 : 0,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            handlePtr,
          )
        : wasmPlay3dRepeating(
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
            handlePtr,
          );

    /// "*" means unsigned int 32
    final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
    final ret = (
      error: PlayerErrors.values[result],
      newHandle: SoundHandle(newHandle),
      // Written by the exports with the pitch kept only: the other
      // plays leave the memory of wasmMalloc as it is.
      preservesPitch:
          preservePitch != null && wasmGetI32Value(preservesPtr, 'i32') != 0,
    );
    wasmFree(handlePtr);
    wasmFree(preservesPtr);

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
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final preservesPtr = wasmMalloc(4);
    final result = preservePitch != null
        ? wasmPlay3dTimedWithPreservePitch(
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
            looping ? 1 : 0,
            loopingStartAt.toDouble(),
            loopingEndAt?.toDouble() ?? 0,
            loopingStartOffsetAt ?? -1,
            loopingEndOffsetAt ?? -1,
            repeatEvery?.toDouble() ?? 0,
            preservePitch.value,
            handlePtr,
            preservesPtr,
          )
        : repeatEvery == null
        ? wasmPlay3dScheduled(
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
            handlePtr,
          )
        : wasmPlay3dRepeating(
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
            handlePtr,
          );

    /// "*" means unsigned int 32
    final newHandle = wasmGetI32Value(handlePtr, 'i32').toUnsigned(32);
    final ret = (
      error: PlayerErrors.values[result],
      newHandle: SoundHandle(newHandle),
      // Written by the exports with the pitch kept only: the other
      // plays leave the memory of wasmMalloc as it is.
      preservesPitch:
          preservePitch != null && wasmGetI32Value(preservesPtr, 'i32') != 0,
    );
    wasmFree(handlePtr);
    wasmFree(preservesPtr);

    return ret;
  }

  @override
  void set3dSoundSpeed(double speed) {
    return wasmSet3dSoundSpeed(speed);
  }

  @override
  double get3dSoundSpeed() {
    return wasmGet3dSoundSpeed();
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
    return wasmSet3dListenerParameters(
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
    return wasmSet3dListenerPosition(posX, posY, posZ);
  }

  @override
  void set3dListenerAt(double atX, double atY, double atZ) {
    return wasmSet3dListenerAt(atX, atY, atZ);
  }

  @override
  void set3dListenerUp(double upX, double upY, double upZ) {
    return wasmSet3dListenerUp(upX, upY, upZ);
  }

  @override
  void set3dListenerVelocity(
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    return wasmSet3dListenerVelocity(velocityX, velocityY, velocityZ);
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
    return wasmSet3dSourceParameters(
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
    return wasmSet3dSourcePosition(handle.id, posX, posY, posZ);
  }

  @override
  void set3dSourceVelocity(
    SoundHandle handle,
    double velocityX,
    double velocityY,
    double velocityZ,
  ) {
    return wasmSet3dSourceVelocity(handle.id, velocityX, velocityY, velocityZ);
  }

  @override
  void set3dSourceMinMaxDistance(
    SoundHandle handle,
    double minDistance,
    double maxDistance,
  ) {
    return wasmSet3dSourceMinMaxDistance(handle.id, minDistance, maxDistance);
  }

  @override
  void set3dSourceAttenuation(
    SoundHandle handle,
    int attenuationModel,
    double attenuationRolloffFactor,
  ) {
    return wasmSet3dSourceAttenuation(
      handle.id,
      attenuationModel,
      attenuationRolloffFactor,
    );
  }

  @override
  void set3dSourceDopplerFactor(SoundHandle handle, double dopplerFactor) {
    return wasmSet3dSourceDopplerFactor(handle.id, dopplerFactor);
  }

  @override
  void set3dDefaultMinMaxDistance(
    SoundHash soundHash,
    double minDistance,
    double maxDistance,
  ) {
    return wasmSet3dDefaultMinMaxDistance(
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
    return wasmSet3dDefaultAttenuation(
      soundHash.hash,
      attenuationModel,
      attenuationRolloffFactor,
    );
  }

  @override
  void set3dDefaultDopplerFactor(SoundHash soundHash, double dopplerFactor) {
    return wasmSet3dDefaultDopplerFactor(soundHash.hash, dopplerFactor);
  }

  @override
  void set3dAutoUpdate(bool enabled) {
    return wasmSet3dAutoUpdate(enabled ? 1 : 0);
  }

  @override
  bool get3dAutoUpdate() {
    return wasmGet3dAutoUpdate() == 1;
  }

  @override
  void update3dAudio() {
    return wasmUpdate3dAudio();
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
    throw UnimplementedError(
      '[readSamplesFromFile] in not supported on the '
      'web platfom! Please use [readSamplesFromMem].',
    );
  }

  @override
  Float32List readSamplesFromMem(
    Uint8List buffer,
    int numSamplesNeeded, {
    double startTime = 0,
    double endTime = -1,
    bool average = false,
  }) {
    final bufferPtr = wasmMalloc(buffer.length);
    final samplesPtr = wasmMalloc(numSamplesNeeded * 4);
    try {
      /// Copy the buffer into WASM memory using the HEAPU8 view.
      final heapU8 = wasmHeapU8;
      heapU8.toDart.setAll(bufferPtr, buffer);

      final error = wasmReadSamplesFromMem(
        bufferPtr,
        buffer.length,
        startTime,
        endTime,
        numSamplesNeeded,
        average,
        samplesPtr,
      );
      if (ReadSamplesErrors.fromValue(error) !=
          ReadSamplesErrors.readSamplesNoError) {
        throw SoLoudCppException.fromReadSampleError(
          ReadSamplesErrors.fromValue(error),
        );
      }

      // Copy the samples out of the WASM heap before they are freed: a view
      // of it would show whatever the module writes there next, and goes
      // empty when the heap grows.
      final jsHeapF32 = wasmHeapF32;
      return jsHeapF32.toDart.sublist(
        samplesPtr ~/ 4, // divide by 4 because Float32 is 4 bytes
        (samplesPtr ~/ 4) + numSamplesNeeded,
      );
    } finally {
      wasmFree(samplesPtr);
      wasmFree(bufferPtr);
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

  @override
  int createBus() {
    return wasmCreateBus();
  }

  @override
  void destroyBus(int busId) {
    return wasmDestroyBus(busId);
  }

  @override
  ({PlayerErrors error, SoundHandle handle}) busPlayOnEngine(
    int busId,
    double volume,
    bool paused,
  ) {
    final handlePtr = wasmMalloc(4); // 4 bytes for an int32
    final result = wasmBusPlayOnEngine(
      busId,
      volume,
      paused ? 1 : 0,
      handlePtr,
    );
    final ret = (
      error: PlayerErrors.values[result],
      handle: SoundHandle(wasmGetI32Value(handlePtr, 'i32').toUnsigned(32)),
    );
    wasmFree(handlePtr);

    return ret;
  }

  @override
  void busSetChannels(int busId, int channels) {
    return wasmBusSetChannels(busId, channels);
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
      _setupWasmVisualizationCallback();
    }
    final ret = wasmBusSetVisualizationEnabled(
      busId,
      enabled ? 1 : 0,
      windowSize,
      kind.value,
      channel,
    );
    return PlayerErrors.values[ret];
  }

  @override
  bool busGetVisualizationEnabled(int busId) {
    return wasmBusGetVisualizationEnabled(busId) == 1;
  }

  @override
  void busSetFftSmoothing(int busId, double smooth, double attack) {
    wasmBusSetFftSmoothing(busId, smooth, attack);
  }

  @override
  void busResetFftSmoothing(int busId) {
    wasmBusResetFftSmoothing(busId);
  }

  @override
  double busGetApproximateVolume(int busId, int channel) {
    return wasmBusGetApproximateVolume(busId, channel);
  }

  @override
  void busAnnexSound(int busId, int voiceHandle) {
    return wasmBusAnnexSound(busId, voiceHandle);
  }

  @override
  int busGetActiveVoiceCount(int busId) {
    return wasmBusGetActiveVoiceCount(busId);
  }

  // ///////////////////////////////////////
  // Realtime Stream & Custom DSP
  // ///////////////////////////////////////

  int _realtimeScratchPtr = 0;
  int _realtimeScratchCapacityBytes = 0;

  int _ensureRealtimeScratch(int bytes) {
    if (bytes <= _realtimeScratchCapacityBytes && _realtimeScratchPtr != 0) {
      return _realtimeScratchPtr;
    }
    if (_realtimeScratchPtr != 0) {
      wasmFree(_realtimeScratchPtr);
    }
    final newCap = bytes < 16384 ? 16384 : bytes;
    _realtimeScratchPtr = wasmMalloc(newCap);
    _realtimeScratchCapacityBytes = newCap;
    return _realtimeScratchPtr;
  }

  void _freeRealtimeScratch() {
    if (_realtimeScratchPtr != 0) {
      wasmFree(_realtimeScratchPtr);
      _realtimeScratchPtr = 0;
      _realtimeScratchCapacityBytes = 0;
    }
  }

  int _allocUtf8CString(String str) {
    final encoded = utf8.encode(str);
    final ptr = wasmMalloc(encoded.length + 1);
    wasmHeapU8.toDart
      ..setAll(ptr, encoded)
      ..[ptr + encoded.length] = 0;
    return ptr;
  }

  @override
  ({PlayerErrors error, SoundHash soundHash}) setRealtimeStream(
    int sampleRate,
    int channels,
    int format,
    int bufferFrames,
    int historyFrames,
  ) {
    final hashPtr = wasmMalloc(4);
    final result = wasmSetRealtimeStream(
      hashPtr,
      sampleRate,
      channels,
      format,
      bufferFrames,
      historyFrames,
    );
    final hash = wasmGetI32Value(hashPtr, 'i32');
    wasmFree(hashPtr);
    return (
      error: PlayerErrors.values[result],
      soundHash: SoundHash.fromValue(hash),
    );
  }

  @override
  PlayerErrors resetRealtimeStream(SoundHash soundHash) {
    final result = wasmResetRealtimeStream(soundHash.hash);
    return PlayerErrors.values[result];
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
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes);
    wasmHeapF32.toDart.setAll(ptr >> 2, samples);
    return wasmPushRealtimeFloat32(hash, ptr, frameCount, samples.length);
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
    return wasmPushRealtimeFloat32(
      hash,
      samplesAddress,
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
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes);
    final bytesView = Uint8List.view(
      samples.buffer,
      samples.offsetInBytes,
      samples.lengthInBytes,
    );
    wasmHeapU8.toDart.setAll(ptr, bytesView);
    return wasmPushRealtimeInt16(hash, ptr, frameCount, samples.length);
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
    return wasmPushRealtimeInt16(
      hash,
      samplesAddress,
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
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes);
    wasmHeapF32.toDart.setAll(ptr >> 2, samples);
    return wasmPushRealtimeClockedFloat32(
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
    return wasmPushRealtimeClockedFloat32(
      hash,
      soundTime,
      samplesAddress,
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
    final ptr = _ensureRealtimeScratch(samples.lengthInBytes);
    wasmHeapF32.toDart.setAll(ptr >> 2, samples);
    return wasmPushRealtimeScheduledFloat32(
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
    return wasmPushRealtimeScheduledFloat32(
      hash,
      atTime,
      samplesAddress,
      frameCount,
      sampleCapacity,
    );
  }

  @override
  int getRealtimeAvailableToRead(int hash) {
    return wasmGetRealtimeAvailableToRead(hash);
  }

  @override
  int getRealtimeAvailableToWrite(int hash) {
    return wasmGetRealtimeAvailableToWrite(hash);
  }

  @override
  int getRealtimeUnderrunCount(int hash) {
    return wasmGetRealtimeUnderrunCount(hash);
  }

  @override
  int allocateRealtimeNativeBuffer(int byteLength) {
    if (byteLength <= 0) return 0;
    return wasmMalloc(byteLength);
  }

  @override
  void freeRealtimeNativeBuffer(int address) {
    if (address == 0) return;
    wasmFree(address);
  }

  @override
  Float32List viewRealtimeFloat32Buffer(int address, int floatLength) {
    if (address == 0 || floatLength <= 0) return Float32List(0);
    final startFloatIndex = address >> 2;
    return Float32List.sublistView(
      wasmHeapF32.toDart,
      startFloatIndex,
      startFloatIndex + floatLength,
    );
  }

  @override
  Int16List viewRealtimeInt16Buffer(int address, int int16Length) {
    if (address == 0 || int16Length <= 0) return Int16List(0);
    final heapU8 = wasmHeapU8.toDart;
    return Int16List.view(heapU8.buffer, address, int16Length);
  }

  static bool _warnedJsDspOnMultiThreadedBuild = false;

  /// A JavaScript DSP function (`webJsFunctionName`) is looked up and called
  /// on the thread that renders the audio. In the multi-threaded WASM build
  /// that is the AudioWorklet, a separate JavaScript realm where the
  /// function installed on the page's `globalThis` (and the Dart program
  /// behind it) does not exist, so the source or filter stays silent. Warn
  /// once; see the dartdoc of `SoLoud.createCustomAudioSource`.
  static void _warnJsDspOnMultiThreadedBuild(String caller) {
    if (_warnedJsDspOnMultiThreadedBuild) return;
    final build = flutterSoloudBuild;
    final multiThreaded =
        build == 'mt' ||
        (build == 'manual' && (isCrossOriginIsolated ?? false));
    if (!multiThreaded) return;
    _warnedJsDspOnMultiThreadedBuild = true;
    _log.warning(
      '$caller: JavaScript DSP callbacks (webJsFunctionName) do not run on '
      'the multi-threaded WASM build, because the audio renders in an '
      "AudioWorklet where the page's globalThis is not visible. Set "
      '`self.flutter_soloud_force_single_threaded = true` before loading '
      'init_soloud.js to use the single-threaded build.',
    );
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
    final hashPtr = wasmMalloc(4);
    var webNamePtr = 0;
    if (webJsFunctionName != null && webJsFunctionName.isNotEmpty) {
      _warnJsDspOnMultiThreadedBuild('createCustomAudioSource');
      webNamePtr = _allocUtf8CString(webJsFunctionName);
    }
    try {
      final lifecyclePtr = customSourceLifecycleAddress(
        onInstanceCreatedAddress,
        onInstanceDestroyedAddress,
      );
      final result = wasmCreateCustomAudioSource(
        hashPtr,
        sampleRate,
        channels,
        dspCallbackAddress,
        userdataAddress,
        lifecyclePtr,
        singleInstance ? 1 : 0,
        webNamePtr,
        mustTickWhenInaudible ? 1 : 0,
        killWhenInaudible ? 1 : 0,
      );
      final hash = wasmGetI32Value(hashPtr, 'i32');
      return (
        error: PlayerErrors.values[result],
        soundHash: SoundHash.fromValue(hash),
      );
    } finally {
      wasmFree(hashPtr);
      if (webNamePtr != 0) {
        wasmFree(webNamePtr);
      }
    }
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
        ? wasmAddFilterWithFade(
            soundHash?.hash ?? 0,
            busId ?? 0,
            FilterType.customFilter.index,
            customFilterId,
            index,
            fade.toDouble(),
          )
        : wasmAddCustomFilter(
            soundHash?.hash ?? 0,
            busId ?? 0,
            customFilterId,
            index,
          );
    return PlayerErrors.values[e];
  }

  @override
  PlayerErrors removeCustomFilter(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final e = wasmRemoveCustomFilter(
      soundHash?.hash ?? 0,
      busId ?? 0,
      customFilterId,
    );
    return PlayerErrors.values[e];
  }

  @override
  ({PlayerErrors error, int index}) isCustomFilterActive(
    int customFilterId, {
    SoundHash? soundHash,
    int? busId,
  }) {
    final idPtr = wasmMalloc(4);
    final e = wasmIsCustomFilterActive(
      soundHash?.hash ?? 0,
      busId ?? 0,
      customFilterId,
      idPtr,
    );
    final index = wasmGetI32Value(idPtr, 'i32');
    wasmFree(idPtr);
    return (error: PlayerErrors.values[e], index: index);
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
    var webNamePtr = 0;
    if (webJsFunctionName != null && webJsFunctionName.isNotEmpty) {
      _warnJsDspOnMultiThreadedBuild('setCustomFilterCallback');
      webNamePtr = _allocUtf8CString(webJsFunctionName);
    }
    try {
      final e = wasmSetCustomFilterCallback(
        soundHash?.hash ?? 0,
        busId ?? 0,
        customFilterId,
        callbackAddress,
        userdataAddress,
        16,
        webNamePtr,
      );
      return PlayerErrors.values[e];
    } finally {
      if (webNamePtr != 0) {
        wasmFree(webNamePtr);
      }
    }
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
    final namePtr = _allocUtf8CString(name);
    try {
      final e = wasmSetCustomFilterParamDefinition(
        soundHash?.hash ?? 0,
        busId ?? 0,
        customFilterId,
        paramIndex,
        namePtr,
        minVal,
        maxVal,
        defaultVal,
      );
      return PlayerErrors.values[e];
    } finally {
      wasmFree(namePtr);
    }
  }

  @override
  PlayerErrors setCustomFilterParams(
    int customFilterId,
    int attributeId,
    double value, {
    SoundHandle? handle,
    int? busId,
  }) {
    final e = wasmSetCustomFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      value,
    );
    return PlayerErrors.values[e];
  }

  @override
  ({PlayerErrors error, double value}) getCustomFilterParams(
    int customFilterId,
    int attributeId, {
    SoundHandle? handle,
    int? busId,
  }) {
    final paramValuePtr = wasmMalloc(4);
    final e = wasmGetCustomFilterParams(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      paramValuePtr,
    );
    final ret = wasmGetF32Value(paramValuePtr, 'float');
    wasmFree(paramValuePtr);
    return (error: PlayerErrors.values[e], value: ret);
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
    final e = wasmFadeCustomFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      to,
      time,
    );
    return PlayerErrors.values[e];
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
    final e = wasmOscillateCustomFilterParameter(
      handle?.id ?? 0,
      busId ?? 0,
      customFilterId,
      attributeId,
      from,
      to,
      time,
    );
    return PlayerErrors.values[e];
  }
}
