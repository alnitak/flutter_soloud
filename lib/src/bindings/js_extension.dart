// ignore_for_file: public_member_api_docs

import 'dart:js_interop';
import 'dart:js_interop_unsafe';
import 'dart:typed_data';
import 'package:web/web.dart' as web;

@JS('globalThis')
external JSObject get globalThis;

@JS('eval')
external void jsEval(String code);

@JS('window.miniaudio.devices[0].webaudio.state')
external String? get miniaudioAudioContextState;

@JS('globalThis.crossOriginIsolated')
external bool? get isCrossOriginIsolated;

/// The WASM module instance. Null until `init_soloud.js` has finished
/// instantiating it (or if the glue failed to load).
@JS('self.Module_soloud')
external JSObject? get moduleSoloudInstance;

/// Promise exposed by `init_soloud.js` that resolves when the WASM
/// module is ready. Used to wait out the startup race instead of crashing
/// when the engine is initialized while the module is still loading.
@JS('self.flutter_soloud_ready')
external JSPromise? get flutterSoloudReady;

/// Whether the loaded WASM build was compiled with ASYNCIFY (only the
/// multi-threaded AudioWorklet build is). Set by `init_soloud.js`.
/// Used to decide whether `initEngine`/`changeDevice` must go through
/// `ccall({async: true})`.
@JS('self.flutter_soloud_has_asyncify')
external bool? get flutterSoloudHasAsyncify;

/// The WASM build flavor in use, set by `init_soloud.js`:
/// `mt` (multi-threaded, requires cross-origin isolation),
/// `st` (single-threaded) or `manual` (glue script loaded by the page).
@JS('self.flutter_soloud_build')
external String? get flutterSoloudBuild;

/// Construct a JavaScript `BigInt` from a string value.
///
/// Emscripten represents 64-bit integers (e.g. `uint64_t`) as JavaScript
/// `BigInt`s on the WebAssembly boundary. Dart `int` values are converted to
/// JS `Number`s, which cannot be passed directly to these exports, so callers
/// must wrap the value with this helper first.
@JS('BigInt')
external JSAny wasmBigInt(String value);

@JS('Module_soloud._malloc')
external int wasmMalloc(int bytesCount);

@JS('Module_soloud._free')
external void wasmFree(int ptrAddress);

@JS('Module_soloud.getValue')
external int wasmGetI32Value(int ptrAddress, String type);

@JS('Module_soloud.getValue')
external double wasmGetF64Value(int ptrAddress, String type);

@JS('Module_soloud.getValue')
external double wasmGetF32Value(int ptrAddress, String type);

/// The WASM heap as a [JSUint8Array].
///
/// NOTE: the underlying buffer (`Module_soloud.HEAPU8.buffer`) must not be
/// declared as a `JSArrayBuffer`: the module could in principle be compiled
/// with `-pthread`/`SHARED_MEMORY=1`, making the buffer a `SharedArrayBuffer`,
/// and the implicit downcast would throw on the JS build (dart2js) whenever
/// runtime type checks are enabled (e.g. with `--optimization-level=0`).
/// Using the typed-array views instead works for both buffer kinds.
@JS('Module_soloud.HEAPU8')
external JSUint8Array get wasmHeapU8;

@JS('Module_soloud.HEAPF32')
external JSFloat32Array get wasmHeapF32;

@JS('Module_soloud.UTF8ToString')
external String wasmUtf8ToString(int ptrAddress);

@JS('Module_soloud.setValue')
external void wasmSetValue(int ptrAddress, int value, String type);

@JS('Module_soloud.cwrap')
external JSFunction wasmCwrap(
  JSString fName,
  JSString returnType,
  JSArray<JSString> argTypes,
);

@JS('Module_soloud.ccall')
external JSFunction wasmCccall(
  JSString fName,
  JSString returnType,
  JSArray<JSString> argTypes,
  JSArray<JSAny> args,
);

/// Calls a WASM export asynchronously (Emscripten `ccall` with
/// `{async: true}`).
///
/// Needed in the multi-threaded (AudioWorklet) build, which is compiled
/// with ASYNCIFY: exports that can reach `emscripten_sleep` (currently
/// `initEngine` and `changeDevice`, via `ma_device_init`) unwind the WASM
/// stack while the worklet thread starts up. A synchronous call would
/// return early with a garbage value; the returned promise instead resolves
/// with the actual return value once the call completes.
@JS('Module_soloud.ccall')
external JSPromise<JSNumber> wasmCcallAsync(
  JSString fName,
  JSString returnType,
  JSArray<JSString> argTypes,
  JSArray<JSAny?> args,
  JSObject options,
);

@JS('Module_soloud._createWorkerInWasm')
external int wasmCreateWorkerInWasm();

@JS('Module_soloud._getEngineGeneration')
external int wasmGetEngineGeneration();

@JS('Module_soloud._sendToWorker')
external void wasmSendToWorker(int message, int value);

@JS('Module_soloud.wasmWorker')
external web.Worker wasmWorker;

@JS('Module_soloud._setBufferStream')
external int wasmSetBufferStream(
  int hashPtr,
  int bufferingType,
  int maxBufferSize,
  double bufferingTimeNeeds,
  int sampleRate,
  int channels,
  int format,
  int onBufferingPtr,
  int onMetadataPtr,
);

@JS('Module_soloud._setPullBufferStream')
external int wasmSetPullBufferStream(
  int hashPtr,
  int bufferSizeBytes,
  double bufferTriggerPosition,
  int sampleRate,
  int channels,
  int format,
  JSAny audioSizeBytes,
  int onBufferingPtr,
  int onMetadataPtr,
  int onMoreDataIsNeededPtr,
  int onAudioDurationPtr,
);

@JS('Module_soloud._resetBufferStream')
external int wasmResetBufferStream(int hash);

@JS('Module_soloud._resetPullBufferStream')
external int wasmResetPullBufferStream(int hash);

@JS('Module_soloud._getStreamTimeConsumed')
external int wasmGetStreamTimeConsumed(int hash, int timeConsumedPtr);

@JS('Module_soloud._setBufferIcyMetaInt')
external int wasmSetBufferIcyMetaInt(int hash, int icyMetaInt);

@JS('Module_soloud._addAudioDataStream')
external int wasmAddAudioDataStream(int hash, int audioChunkPtr, int dataLen);

@JS('Module_soloud._addPullBufferDataStream')
external int wasmAddPullBufferDataStream(
  int hash,
  int audioChunkPtr,
  int dataLen,
  JSAny offset,
);

@JS('Module_soloud._getPullBufferTimeRange')
external int wasmGetPullBufferTimeRange(
  int hash,
  int startTimePtr,
  int endTimePtr,
);

@JS('Module_soloud._setDataIsEnded')
external int wasmSetDataIsEnded(int hash);

@JS('Module_soloud._getBufferSize')
external int wasmGetBufferSize(int hash, int sizeInBytesPtr);

@JS('Module_soloud._areXiphLibsAvailable')
external int wasmAreXiphLibsAvailable();

@JS('Module_soloud._startMixerCapture')
external int wasmStartMixerCapture(
  int format,
  int sampleRate,
  int channels,
  int bufferSizeBytes,
  int notificationThresholdBytes,
  int chunkPCMFrames,
);

@JS('Module_soloud._stopMixerCapture')
external void wasmStopMixerCapture();

@JS('Module_soloud._stopMixerCaptureAndDrain')
external int wasmStopMixerCaptureAndDrain(
  int captureId,
  int chunkBytesPtr,
  int lengthPtr,
);

@JS('Module_soloud._isMixerCaptureRunning')
external int wasmIsMixerCaptureRunning();

@JS('Module_soloud._getMixerCaptureBufferPointer')
external int wasmGetMixerCaptureBufferPointer();

@JS('Module_soloud._getMixerCaptureBufferSize')
external int wasmGetMixerCaptureBufferSize();

@JS('Module_soloud._getMixerCaptureAvailableBytes')
external int wasmGetMixerCaptureAvailableBytes();

@JS('Module_soloud._getMixerCaptureReadOffset')
external int wasmGetMixerCaptureReadOffset();

@JS('Module_soloud._advanceMixerCaptureReadPosition')
external void wasmAdvanceMixerCaptureReadPosition(int bytes);

@JS('Module_soloud._getMixerOutputWavHeader')
external int wasmGetMixerOutputWavHeader();

@JS('Module_soloud._setMixerOutputCallback')
external void wasmSetMixerOutputCallback(int callbackPtr);

@JS('Module_soloud._takeMixerOutputPacket')
external int wasmTakeMixerOutputPacket(
  int token,
  int captureIdPtr,
  int lengthPtr,
);

@JS('Module_soloud._getMixerCaptureId')
external int wasmGetMixerCaptureId();

/// Whether the loaded wasm module exports [name] (for example
/// `_getMixerCaptureId`). An older prebuilt module lacks the newer exports,
/// and calling one that is missing throws.
bool wasmHasExport(String name) => moduleSoloudInstance?.has(name) ?? false;

@JS('Module_soloud._initEngine')
external int wasmInitEngine(
  int deviceId,
  int sampleRate,
  int bufferSize,
  int channels,
  int lowLatency,
);

@JS('Module_soloud._stopAudioDevice')
external int wasmStopAudioDevice(int force);

@JS('Module_soloud._startAudioDevice')
external int wasmStartAudioDevice();

@JS('Module_soloud._getAudioDeviceState')
external int wasmGetAudioDeviceState();

@JS('Module_soloud._changeDevice')
external int wasmChangeDevice(int deviceId);

@JS('Module_soloud._listPlaybackDevices')
external void wasmListPlaybackDevices(
  int namesPtr,
  int deviceIdPtr,
  int isDefaultPtr,
  int nDevicePtr,
);

@JS('Module_soloud._getPlaybackDeviceSampleRate')
external int wasmGetPlaybackDeviceSampleRate(int deviceId);

@JS('Module_soloud._freeListPlaybackDevices')
external void wasmFreeListPlaybackDevices(
  int namesPtr,
  int deviceIdPtr,
  int isDefaultPtr,
  int nDevicePtr,
);

@JS('Module_soloud._dispose')
external void wasmDeinit();

/// Claims the native engine before `initEngine` (resets the shutdown latch).
///
/// Since the engine-lifecycle merge the C++ `prepareEngineInit` takes an
/// `int64_t owner_engine_id`, which crosses the JS/WASM boundary as a
/// `BigInt`. The web has no FlutterEngine lifecycle hooks, so it always
/// passes the `kNoEngineId` sentinel (-1), same as `setMixerOutputCallback`.
@JS('Module_soloud._prepareEngineInit')
external void wasmPrepareEngineInit(JSAny engineId);

@JS('Module_soloud._requestEngineShutdown')
external void wasmRequestEngineShutdown();

@JS('Module_soloud._isInited')
external int wasmIsInited();

@JS('Module_soloud._loadFile')
external int wasmLoadFile(
  int completeFileNamePtr,
  int loadIntoMem,
  int hashPtr,
);

@JS('Module_soloud._loadMem')
external int wasmLoadMem(
  int uniqueNamePtr,
  int memPtr,
  int length,
  int loadIntoMem,
  int hashPtr,
);

@JS('Module_soloud._joinTwoSources')
external int wasmJoinTwoSources(
  int uniqueNamePtr,
  int mem1Ptr,
  int mem2Ptr,
  int length1,
  int length2,
  int hashPtr,
);

@JS('Module_soloud._loadWaveform')
external int wasmLoadWaveform(
  int waveform,
  // ignore: avoid_positional_boolean_parameters
  bool superWave,
  double scale,
  double detune,
  int hashPtr,
);

@JS('Module_soloud._setWaveformScale')
external void wasmSetWaveformScale(int soundHash, double newScale);

@JS('Module_soloud._setWaveformDetune')
external void wasmSetWaveformDetune(int soundHash, double newDetune);

@JS('Module_soloud._setWaveformFreq')
external void wasmSetWaveformFreq(int soundHash, double newFreq);

@JS('Module_soloud._setSuperWave')
external void wasmSetSuperWave(int soundHash, int superwave);

@JS('Module_soloud._setWaveform')
external void wasmSetWaveform(int soundHash, int newWaveform);

@JS('Module_soloud._speechText')
external int wasmSpeechText(int textToSpeechPtr, int handlePtr);

@JS('Module_soloud._pauseSwitch')
external int wasmPauseSwitch(int handle);

@JS('Module_soloud._setPause')
external int wasmSetPause(int handle, int pause);

@JS('Module_soloud._setPauseWithFade')
external int wasmSetPauseWithFade(int handle, int pause, double fadeTime);

@JS('Module_soloud._getPause')
external int wasmGetPause(int handle);

@JS('Module_soloud._setRelativePlaySpeed')
external int wasmSetRelativePlaySpeed(int handle, double speed);

@JS('Module_soloud._setReverse')
external int wasmSetReverse(int handle, int reverse);

@JS('Module_soloud._scratchBegin')
external int wasmScratchBegin(int handle, int positionPtr);

@JS('Module_soloud._scratchTo')
external int wasmScratchTo(int handle, double position, double timeStamp);

@JS('Module_soloud._scratchEnd')
external int wasmScratchEnd(int handle, double inertia);

@JS('Module_soloud._getRelativePlaySpeed')
external double wasmGetRelativePlaySpeed(int handle);

@JS('Module_soloud._getApproximateVolume')
external double wasmGetApproximateVolume(int channel);

@JS('Module_soloud._play')
external int wasmPlay(
  int soundHash,
  int busId,
  double volume,
  double pan,
  // ignore: avoid_positional_boolean_parameters
  bool paused,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double scale,
  int handlePtr,
);

@JS('Module_soloud._playWithFadeIn')
external int wasmPlayWithFadeIn(
  int soundHash,
  int busId,
  double volume,
  double pan,
  // ignore: avoid_positional_boolean_parameters
  bool paused,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double scale,
  double fadeIn,
  int handlePtr,
);

@JS('Module_soloud._playClocked')
external int wasmPlayClocked(
  int soundHash,
  double soundTime,
  int busId,
  double volume,
  double pan,
  double scale,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  int handlePtr,
);

@JS('Module_soloud._setDelaySamples')
external void wasmSetDelaySamples(int handle, int samples);

@JS('Module_soloud._getStreamTime')
external double wasmGetStreamTime(int handle);

@JS('Module_soloud._resetStreamTime')
external void wasmResetStreamTime();

@JS('Module_soloud._getEngineTime')
external double wasmGetEngineTime();

@JS('Module_soloud._getHardwareOutputLatency')
external double wasmGetHardwareOutputLatency();

@JS('Module_soloud._playScheduled')
external int wasmPlayScheduled(
  int soundHash,
  double atTime,
  double duration,
  int busId,
  double volume,
  double pan,
  double scale,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  int handlePtr,
);

@JS('Module_soloud._playRepeating')
external int wasmPlayRepeating(
  int soundHash,
  // ignore: avoid_positional_boolean_parameters
  bool clocked,
  double startTime,
  double duration,
  double repeatEvery,
  int busId,
  double volume,
  double pan,
  double scale,
  int handlePtr,
);

@JS('Module_soloud._playWithPreservePitch')
external int wasmPlayWithPreservePitch(
  int soundHash,
  int busId,
  double volume,
  double pan,
  // ignore: avoid_positional_boolean_parameters
  bool paused,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double scale,
  double fadeIn,
  int preservePitch,
  int handlePtr,
  int preservesPitchPtr,
);

@JS('Module_soloud._playTimedWithPreservePitch')
external int wasmPlayTimedWithPreservePitch(
  int soundHash,
  // ignore: avoid_positional_boolean_parameters
  bool clocked,
  double startTime,
  double duration,
  int busId,
  double volume,
  double pan,
  double scale,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double repeatEvery,
  int preservePitch,
  int handlePtr,
  int preservesPitchPtr,
);

@JS('Module_soloud._stopRepeating')
external void wasmStopRepeating(int handle);

@JS('Module_soloud._stopScheduled')
external void wasmStopScheduled(int handle, double atTime);

@JS('Module_soloud._stopScheduledWithFade')
external int wasmStopScheduledWithFade(
  int handle,
  double atTime,
  double fadeTime,
);

@JS('Module_soloud._fadeScheduled')
external void wasmFadeScheduled(
  int handle,
  double atTime,
  double to,
  double fadeTime,
  int thenStop,
);

@JS('Module_soloud._stop')
external int wasmStop(int handle);

@JS('Module_soloud._stopWithFade')
external int wasmStopWithFade(int handle, double fadeTime);

@JS('Module_soloud._stopAll')
external void wasmStopAll();

@JS('Module_soloud._stopAudioSource')
external void wasmStopAudioSource(int soundHash);

@JS('Module_soloud._stopAllWithFade')
external int wasmStopAllWithFade(double fadeTime);

@JS('Module_soloud._stopAudioSourceWithFade')
external int wasmStopAudioSourceWithFade(int soundHash, double fadeTime);

@JS('Module_soloud._disposeSound')
external void wasmDisposeSound(int soundHash);

@JS('Module_soloud._disposeAllSound')
external void wasmDisposeAllSound();

@JS('Module_soloud._getLooping')
external int wasmGetLooping(int handle);

@JS('Module_soloud._setLooping')
external void wasmSetLooping(int handle, int enable);

@JS('Module_soloud._getLoopPoint')
external double wasmGetLoopPoint(int handle);

@JS('Module_soloud._setLoopPoint')
external void wasmSetLoopPoint(int handle, double time);

@JS('Module_soloud._getLoopEndPoint')
external double wasmGetLoopEndPoint(int handle);

@JS('Module_soloud._setLoopEndPoint')
external void wasmSetLoopEndPoint(int handle, double time);

@JS('Module_soloud._getLoopFadeTime')
external double wasmGetLoopFadeTime(int handle);

@JS('Module_soloud._setLoopFadeTime')
external void wasmSetLoopFadeTime(int handle, double time);

@JS('Module_soloud._setVisualizationEnabled')
external int wasmSetVisualizationEnabled(
  int enabled,
  int windowSize,
  int kind,
  int channel,
);

@JS('Module_soloud._getVisualizationEnabled')
external int wasmGetVisualizationEnabled();

@JS('Module_soloud._setFftSmoothing')
external void wasmSetFftSmoothing(double smooth, double attack);

@JS('Module_soloud._setFftDecibelRange')
external void wasmSetFftDecibelRange(double minDecibels, double maxDecibels);

@JS('Module_soloud._getLength')
external double wasmGetLength(int soundHash);

@JS('Module_soloud._seek')
external int wasmSeek(int handle, double time);

@JS('Module_soloud._seekFadeOut')
external int wasmSeekFadeOut(int handle, double fadeTime);

@JS('Module_soloud._getFadeOutTimeLeft')
external double wasmGetFadeOutTimeLeft(int handle);

@JS('Module_soloud._seekFadeIn')
external int wasmSeekFadeIn(int handle, double fadeTime);

@JS('Module_soloud._getPosition')
external double wasmGetPosition(int handle);

@JS('Module_soloud._getGlobalVolume')
external double wasmGetGlobalVolume();

@JS('Module_soloud._setGlobalVolume')
external int wasmSetGlobalVolume(double volume);

@JS('Module_soloud._getVolume')
external double wasmGetVolume(int handle);

@JS('Module_soloud._setVolume')
external int wasmSetVolume(int handle, double volume);

@JS('Module_soloud._getPan')
external double wasmGetPan(int handle);

@JS('Module_soloud._setPan')
external void wasmSetPan(int handle, double pan);

@JS('Module_soloud._setPanAbsolute')
external void wasmSetPanAbsolute(int handle, double panLeft, double panRight);

@JS('Module_soloud._getIsValidVoiceHandle')
external int wasmGetIsValidVoiceHandle(int handle);

@JS('Module_soloud._getActiveVoiceCount')
external int wasmGetActiveVoiceCount();

@JS('Module_soloud._countAudioSource')
external int wasmCountAudioSource(int soundHash);

@JS('Module_soloud._getVoiceCount')
external int wasmGetVoiceCount();

@JS('Module_soloud._getProtectVoice')
external int wasmGetProtectVoice(int handle);

@JS('Module_soloud._setPreservePitch')
external int wasmSetPreservePitch(int handle, int preserve, int mode);

@JS('Module_soloud._getPreservePitch')
external int wasmGetPreservePitch(int handle);

@JS('Module_soloud._setInaudibleBehavior')
// ignore: avoid_positional_boolean_parameters
external void wasmSetInaudibleBehavior(int handle, bool mustTick, bool kill);

@JS('Module_soloud._setProtectVoice')
external void wasmSetProtectVoice(int handle, int protect);

@JS('Module_soloud._getMaxActiveVoiceCount')
external int wasmGetMaxActiveVoiceCount();

@JS('Module_soloud._setMaxActiveVoiceCount')
external void wasmSetMaxActiveVoiceCount(int maxVoiceCount);

/////////////////////////////////////////
/// voice groups
/////////////////////////////////////////

@JS('Module_soloud._createVoiceGroup')
external int wasmCreateVoiceGroup();

@JS('Module_soloud._destroyVoiceGroup')
external void wasmDestroyVoiceGroup(int handle);

@JS('Module_soloud._addVoiceToGroup')
external void wasmAddVoiceToGroup(int voiceGroupHandle, int voiceHandle);

@JS('Module_soloud._isVoiceGroup')
external int wasmIsVoiceGroup(int handle);

@JS('Module_soloud._isVoiceGroupEmpty')
external int wasmIsVoiceGroupEmpty(int handle);

// ///////////////////////////////////////
//  faders
// ///////////////////////////////////////

@JS('Module_soloud._fadeGlobalVolume')
external int wasmFadeGlobalVolume(double to, double duration);

@JS('Module_soloud._fadeVolume')
external int wasmFadeVolume(int handle, double to, double duration);

@JS('Module_soloud._fadePan')
external int wasmFadePan(int handle, double to, double duration);

@JS('Module_soloud._fadeRelativePlaySpeed')
external int wasmFadeRelativePlaySpeed(int handle, double to, double duration);

@JS('Module_soloud._schedulePause')
external int wasmSchedulePause(int handle, double duration);

@JS('Module_soloud._scheduleStop')
external int wasmScheduleStop(int handle, double duration);

@JS('Module_soloud._scheduleStopWithFade')
external int wasmScheduleStopWithFade(
  int handle,
  double duration,
  double fadeTime,
);

@JS('Module_soloud._oscillateVolume')
external int wasmOscillateVolume(
  int handle,
  double from,
  double to,
  double time,
);

@JS('Module_soloud._oscillatePan')
external int wasmOscillatePan(int handle, double from, double to, double time);

@JS('Module_soloud._oscillateRelativePlaySpeed')
external int wasmOscillateRelativePlaySpeed(
  int handle,
  double from,
  double to,
  double time,
);

@JS('Module_soloud._oscillateGlobalVolume')
external int wasmOscillateGlobalVolume(double from, double to, double time);

@JS('Module_soloud._fadeFilterParameter')
external int wasmFadeFilterParameter(
  int handle,
  int busId,
  int filterType,
  int attributeId,
  double to,
  double time,
);

@JS('Module_soloud._oscillateFilterParameter')
external int wasmOscillateFilterParameter(
  int handle,
  int busId,
  int filterType,
  int attributeId,
  double from,
  double to,
  double time,
);

// ///////////////////////////////////////
//  Filters
// ///////////////////////////////////////

@JS('Module_soloud._isFilterActive')
external int wasmIsFilterActive(
  int soundHash,
  int busId,
  int filterType,
  int idPtr,
);

@JS('Module_soloud._getFilterParamNames')
external int wasmGetFilterParamNames(
  int filterType,
  int paramsCountPtr,
  int namesPtr,
);

@JS('Module_soloud._addFilter')
external int wasmAddFilter(
  int soundHash,
  int busId,
  int filterType,
  int position,
);

@JS('Module_soloud._moveFilter')
external int wasmMoveFilter(
  int soundHash,
  int busId,
  int filterType,
  int customFilterId,
  int position,
);

@JS('Module_soloud._removeFilter')
external int wasmRemoveFilter(int soundHash, int busId, int filterType);

@JS('Module_soloud._addFilterWithFade')
external int wasmAddFilterWithFade(
  int soundHash,
  int busId,
  int filterType,
  int customFilterId,
  int position,
  double fadeTime,
);

@JS('Module_soloud._fadeOutFilter')
external int wasmFadeOutFilter(
  int soundHash,
  int busId,
  int filterType,
  int customFilterId,
  double fadeTime,
);

@JS('Module_soloud._getFilterFadeOutState')
external int wasmGetFilterFadeOutState(
  int soundHash,
  int busId,
  int filterType,
  int customFilterId,
  int statePtr,
);

@JS('Module_soloud._setFilterParams')
external int wasmSetFilterParams(
  int handle,
  int busId,
  int filterType,
  int attributeId,
  double value,
);

@JS('Module_soloud._getFilterParams')
external int wasmGetFilterParams(
  int handle,
  int busId,
  int filterType,
  int attributeId,
  int paramValuePtr,
);

@JS('Module_soloud._play3dWithLoopPoints')
external int wasmPlay3d(
  int soundHash,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  int paused,
  int looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double scale,
  int handlePtr,
);

@JS('Module_soloud._play3dWithFadeIn')
external int wasmPlay3dWithFadeIn(
  int soundHash,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  int paused,
  int looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double scale,
  double fadeIn,
  int handlePtr,
);

@JS('Module_soloud._play3dClocked')
external int wasmPlay3dClocked(
  int soundHash,
  double soundTime,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  double scale,
  int looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  int handlePtr,
);

@JS('Module_soloud._play3dScheduled')
external int wasmPlay3dScheduled(
  int soundHash,
  double atTime,
  double duration,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  double scale,
  // ignore: avoid_positional_boolean_parameters
  bool looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  int handlePtr,
);

@JS('Module_soloud._play3dRepeating')
external int wasmPlay3dRepeating(
  int soundHash,
  // ignore: avoid_positional_boolean_parameters
  bool clocked,
  double startTime,
  double duration,
  double repeatEvery,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  double scale,
  int handlePtr,
);

@JS('Module_soloud._play3dWithPreservePitch')
external int wasmPlay3dWithPreservePitch(
  int soundHash,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  int paused,
  int looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double scale,
  double fadeIn,
  int preservePitch,
  int handlePtr,
  int preservesPitchPtr,
);

@JS('Module_soloud._play3dTimedWithPreservePitch')
external int wasmPlay3dTimedWithPreservePitch(
  int soundHash,
  // ignore: avoid_positional_boolean_parameters
  bool clocked,
  double startTime,
  double duration,
  int busId,
  double posX,
  double posY,
  double posZ,
  double velX,
  double velY,
  double velZ,
  double volume,
  double scale,
  int looping,
  double loopingStartAt,
  double loopingEndAt,
  int loopingStartOffsetAt,
  int loopingEndOffsetAt,
  double repeatEvery,
  int preservePitch,
  int handlePtr,
  int preservesPitchPtr,
);

@JS('Module_soloud._set3dSoundSpeed')
external void wasmSet3dSoundSpeed(double speed);

@JS('Module_soloud._get3dSoundSpeed')
external double wasmGet3dSoundSpeed();

@JS('Module_soloud._set3dListenerParameters')
external void wasmSet3dListenerParameters(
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

@JS('Module_soloud._set3dListenerPosition')
external void wasmSet3dListenerPosition(double posX, double posY, double posZ);

@JS('Module_soloud._set3dListenerAt')
external void wasmSet3dListenerAt(double atX, double atY, double atZ);

@JS('Module_soloud._set3dListenerUp')
external void wasmSet3dListenerUp(double upX, double upY, double upZ);

@JS('Module_soloud._set3dListenerVelocity')
external void wasmSet3dListenerVelocity(
  double velocityX,
  double velocityY,
  double velocityZ,
);

@JS('Module_soloud._set3dSourceParameters')
external void wasmSet3dSourceParameters(
  int handle,
  double posX,
  double posY,
  double posZ,
  double velocityX,
  double velocityY,
  double velocityZ,
);

@JS('Module_soloud._set3dSourcePosition')
external void wasmSet3dSourcePosition(
  int handle,
  double posX,
  double posY,
  double posZ,
);

@JS('Module_soloud._set3dSourceVelocity')
external void wasmSet3dSourceVelocity(
  int handle,
  double velocityX,
  double velocityY,
  double velocityZ,
);

@JS('Module_soloud._set3dSourceMinMaxDistance')
external void wasmSet3dSourceMinMaxDistance(
  int handle,
  double minDistance,
  double maxDistance,
);

@JS('Module_soloud._set3dSourceAttenuation')
external void wasmSet3dSourceAttenuation(
  int handle,
  int attenuationModel,
  double attenuationRolloffFactor,
);

@JS('Module_soloud._set3dSourceDopplerFactor')
external void wasmSet3dSourceDopplerFactor(int handle, double dopplerFactor);

@JS('Module_soloud._set3dDefaultMinMaxDistance')
external void wasmSet3dDefaultMinMaxDistance(
  int soundHash,
  double minDistance,
  double maxDistance,
);

@JS('Module_soloud._set3dDefaultAttenuation')
external void wasmSet3dDefaultAttenuation(
  int soundHash,
  int attenuationModel,
  double attenuationRolloffFactor,
);

@JS('Module_soloud._set3dDefaultDopplerFactor')
external void wasmSet3dDefaultDopplerFactor(
  int soundHash,
  double dopplerFactor,
);

@JS('Module_soloud._set3dAutoUpdate')
external void wasmSet3dAutoUpdate(int enabled);

@JS('Module_soloud._get3dAutoUpdate')
external int wasmGet3dAutoUpdate();

@JS('Module_soloud._update3dAudio')
external void wasmUpdate3dAudio();

@JS('Module_soloud._readSamplesFromMem')
external int wasmReadSamplesFromMem(
  int bufferPtr,
  int bufferLength,
  double startTime,
  double endTime,
  int numSamplesNeeded,
  // ignore: avoid_positional_boolean_parameters
  bool average,
  int pSamplesPtr,
);

@JS('Module_soloud._createBus')
external int wasmCreateBus();

@JS('Module_soloud._destroyBus')
external void wasmDestroyBus(int busId);

@JS('Module_soloud._busPlayOnEngine')
external int wasmBusPlayOnEngine(
  int busId,
  double volume,
  int paused,
  int handlePtr,
);

@JS('Module_soloud._busSetChannels')
external void wasmBusSetChannels(int busId, int channels);

@JS('Module_soloud._busSetVisualizationEnabled')
external int wasmBusSetVisualizationEnabled(
  int busId,
  int enabled,
  int windowSize,
  int kind,
  int channel,
);

@JS('Module_soloud._busGetVisualizationEnabled')
external int wasmBusGetVisualizationEnabled(int busId);

@JS('Module_soloud._busSetFftSmoothing')
external void wasmBusSetFftSmoothing(int busId, double smooth, double attack);

@JS('Module_soloud._busResetFftSmoothing')
external void wasmBusResetFftSmoothing(int busId);

@JS('Module_soloud._busGetApproximateVolume')
external double wasmBusGetApproximateVolume(int busId, int channel);

@JS('Module_soloud._busAnnexSound')
external void wasmBusAnnexSound(int busId, int voiceHandle);

@JS('Module_soloud._busGetActiveVoiceCount')
external int wasmBusGetActiveVoiceCount(int busId);

/////////////////////////////////////////
/// Realtime Stream & Custom DSP
/////////////////////////////////////////

@JS('Module_soloud._setRealtimeStream')
external int wasmSetRealtimeStream(
  int hashPtr,
  int sampleRate,
  int channels,
  int format,
  int bufferFrames,
  int historyFrames,
);

@JS('Module_soloud._resetRealtimeStream')
external int wasmResetRealtimeStream(int hash);

// [sampleCount] is the number of samples readable at [samplesPtr]; native
// code rejects a push whose frameCount * channels exceeds it.
@JS('Module_soloud._pushRealtimeFloat32')
external int wasmPushRealtimeFloat32(
  int hash,
  int samplesPtr,
  int frameCount,
  int sampleCount,
);

@JS('Module_soloud._pushRealtimeInt16')
external int wasmPushRealtimeInt16(
  int hash,
  int samplesPtr,
  int frameCount,
  int sampleCount,
);

@JS('Module_soloud._pushRealtimeClockedFloat32')
external int wasmPushRealtimeClockedFloat32(
  int hash,
  double soundTime,
  int samplesPtr,
  int frameCount,
  int sampleCount,
);

@JS('Module_soloud._pushRealtimeScheduledFloat32')
external int wasmPushRealtimeScheduledFloat32(
  int hash,
  double atTime,
  int samplesPtr,
  int frameCount,
  int sampleCount,
);

@JS('Module_soloud._getRealtimeAvailableToRead')
external int wasmGetRealtimeAvailableToRead(int hash);

@JS('Module_soloud._getRealtimeAvailableToWrite')
external int wasmGetRealtimeAvailableToWrite(int hash);

@JS('Module_soloud._getRealtimeUnderrunCount')
external int wasmGetRealtimeUnderrunCount(int hash);

@JS('Module_soloud._createCustomAudioSource')
external int wasmCreateCustomAudioSource(
  int hashPtr,
  int sampleRate,
  int channels,
  int dspCallbackPtr,
  int userdataPtr,
  int lifecycleCallbackPtr,
  int singleInstance,
  int webJsCallbackNamePtr,
  int mustTickWhenInaudible,
  int killWhenInaudible,
);

@JS('Module_soloud._addCustomFilter')
external int wasmAddCustomFilter(
  int soundHash,
  int busId,
  int customFilterId,
  int position,
);

@JS('Module_soloud._removeCustomFilter')
external int wasmRemoveCustomFilter(
  int soundHash,
  int busId,
  int customFilterId,
);

@JS('Module_soloud._isCustomFilterActive')
external int wasmIsCustomFilterActive(
  int soundHash,
  int busId,
  int customFilterId,
  int idPtr,
);

@JS('Module_soloud._setCustomFilterCallback')
external int wasmSetCustomFilterCallback(
  int soundHash,
  int busId,
  int customFilterId,
  int callbackPtr,
  int userdataPtr,
  int numParams,
  int webJsCallbackNamePtr,
);

@JS('Module_soloud._setCustomFilterParamDefinition')
external int wasmSetCustomFilterParamDefinition(
  int soundHash,
  int busId,
  int customFilterId,
  int paramIndex,
  int namePtr,
  double minVal,
  double maxVal,
  double defaultVal,
);

@JS('Module_soloud._setCustomFilterParams')
external int wasmSetCustomFilterParams(
  int handle,
  int busId,
  int customFilterId,
  int attributeId,
  double value,
);

@JS('Module_soloud._getCustomFilterParams')
external int wasmGetCustomFilterParams(
  int handle,
  int busId,
  int customFilterId,
  int attributeId,
  int paramValuePtr,
);

@JS('Module_soloud._fadeCustomFilterParameter')
external int wasmFadeCustomFilterParameter(
  int handle,
  int busId,
  int customFilterId,
  int attributeId,
  double to,
  double time,
);

@JS('Module_soloud._oscillateCustomFilterParameter')
external int wasmOscillateCustomFilterParameter(
  int handle,
  int busId,
  int customFilterId,
  int attributeId,
  double from,
  double to,
  double time,
);

/// Decodes audio data on the web using the browser's OfflineAudioContext.
/// Returns interleaved Float32List with metadata, or null on failure.
Future<({int sampleRate, int channels, Float32List samples})?>
jsDecodeAudioDataWeb(Uint8List bytes) async {
  try {
    final ctx = web.OfflineAudioContext(
      web.OfflineAudioContextOptions(
        numberOfChannels: 1,
        length: 1,
        sampleRate: 44100,
      ),
    );
    final copy = bytes.sublist(0);
    final audioBufferPromise = ctx.decodeAudioData(copy.buffer.toJS);
    final audioBuffer = await audioBufferPromise.toDart;
    final numChannels = audioBuffer.numberOfChannels;
    final numFrames = audioBuffer.length;
    final sampleRate = audioBuffer.sampleRate.toInt();
    final interleaved = Float32List(numFrames * numChannels);
    for (var c = 0; c < numChannels; c++) {
      final channelData = audioBuffer.getChannelData(c).toDart;
      for (var i = 0; i < numFrames; i++) {
        interleaved[i * numChannels + c] = channelData[i];
      }
    }
    return (
      sampleRate: sampleRate,
      channels: numChannels,
      samples: interleaved,
    );
  } catch (e) {
    return null;
  }
}
