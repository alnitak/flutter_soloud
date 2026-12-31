#include "analyzer.h"
#include "audiobuffer/pull_buffer_stream.h"
// Declarations of every FFI_PLUGIN_EXPORT entry point defined below, so they
// are checked against one source of truth (also the ffigen entry point).
#include "bindings.h"
#include "dart_callback_gate.h"
#include "device_lifecycle_test_hooks.h"
// The FlutterEngine lifecycle entry points defined below. Included so the
// declarations the embedder plugins compile against are checked against these
// definitions rather than being repeated by hand in Java, Objective-C++ and
// Dart.
#include "engine_lifecycle.h"
#include "filters/custom_filter.h"
#include "mixeroutput/dart_port.h"
#include "mixeroutput/mixer_output.h"
#include "mixeroutput/wav_output_encoder.h"
#include "player.h"
#include "soloud/include/soloud_bus.h"
#include "soloud/include/soloud_fft.h"
#include "soloud/include/soloud_internal.h"
#include "soloud_thread.h"
#include "waveform/waveform.h"
#ifdef SOLOUD_ENABLE_VST3
#include "vst3/vst3_host.h"
#endif

#ifndef SOLOUD_COMMON_H
#include "soloud_common.h"
#endif

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#include <pthread.h>
#ifdef MA_ENABLE_AUDIO_WORKLETS
#include <emscripten/threading.h>
#include <emscripten/webaudio.h>
#endif
#endif

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <map>
#include <memory.h>
#include <memory>
#include <mutex>
#include <stdio.h>
#include <string.h>
#include <thread>

// Strings handed to Dart, which frees them with free(). MSVC deprecates the
// POSIX name (C4996); _strdup allocates with malloc() as well.
#if defined(_MSC_VER)
#define soloud_strdup _strdup
#else
#define soloud_strdup strdup
#endif

#if defined(__ANDROID__)
#include <jni.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <unistd.h>
#endif

// Defined below with the other C-linkage globals. Declared here so the engine
// lifecycle helpers can raise it while holding engine_lifecycle_mutex.
extern "C" std::atomic<bool> engine_shutdown_requested;

namespace
{
  /// Used when no FlutterEngine lifecycle is available: the web build, the
  /// desktop embedders, and any host that does not run the Android plugin.
  /// Every lifecycle check treats it as "not an owner".
  constexpr int64_t kNoEngineId = dart_callbacks::kNoEngineId;

  /// The generation the process-global callables below were published at.
  /// Guarded by the Dart callback gate, like every other registration.
  ///
  /// Callback ownership lives in the gate and decides only whose *callables*
  /// may be retired — never whether the engine may be torn down. It is unset
  /// for the whole of an initialization, because Dart registers callbacks only
  /// after initEngine() has returned.
  uint64_t globalCallbackGeneration = dart_callbacks::kNoGeneration;

  /// The generation the mixer-output callable was published at. It gets its own
  /// because it is published separately from the other three — by
  /// startMixerOutputStream(), possibly from a worker isolate — so the
  /// registration live when it was installed is not necessarily the one live
  /// now. Judging it by globalCallbackGeneration would let a callable installed
  /// under a dead registration come back to life under a later engine's.
  uint64_t mixerCallbackGeneration = dart_callbacks::kNoGeneration;
  uint64_t visualizationCallbackGeneration = dart_callbacks::kNoGeneration;

#ifndef __EMSCRIPTEN__
  /// Where the running capture's packets go: the native port of the isolate
  /// whose start was admitted, and the VM's Dart_PostInteger to reach it.
  /// Published by that start inside the Dart callback gate, and read under the
  /// gate by dispatchMixerOutputToDart(). A port of 0 sends them to the
  /// mixer-output callable instead, for a capture whose callable was published
  /// with setMixerOutputCallbackForEngine().
  std::atomic<mixer_output_port::PostInteger> mixerPostInteger{nullptr};
  std::atomic<int64_t> mixerOutputPort{0};

  /// The capture whose port refused a post: the isolate that started it has
  /// ended, so nothing on the Dart side will stop it. The notification thread
  /// cannot stop the capture it runs for, so the next start does, under
  /// mixer_lifecycle_mutex. kNoOrphanedCapture otherwise.
  constexpr uint64_t kNoOrphanedCapture = UINT64_MAX;
  std::atomic<uint64_t> orphanedMixerCapture{kNoOrphanedCapture};
#endif

  /// Which FlutterEngine currently claims the native engine, and a counter
  /// advanced by every prepareEngineInit(). Claimed at the *start* of an
  /// initialization rather than when callbacks register, so the engine has a
  /// lifecycle owner during the whole init — including the long window where
  /// initEngine() has opened the device but Dart has not registered callbacks
  /// yet.
  ///
  /// Both fields are read and written together, so they are guarded by a mutex
  /// rather than made individually atomic: a teardown must observe a consistent
  /// (owner, generation) pair, and no interleaving of two atomic loads gives
  /// that.
  ///
  /// Lock ordering: this is a leaf, like the Dart callback gate, and the two
  /// are never held together. It is never held across a device operation, a
  /// thread join, or any other blocking work. The rest of the file nests as
  /// `init_deinit_mutex -> loadMutex -> dart callback gate`.
  /// Serializes mixer-capture lifecycle transitions: MixerOutput::start() and
  /// stop() share buffers, encoder/queue unique_ptrs and two std::thread
  /// objects, and guard themselves with nothing but an atomic `m_running` flag
  /// — a check-then-act that two callers can both pass. Two concurrent stops
  /// then join the same thread twice; a start racing a stop rebuilds the state
  /// the stop is tearing down.
  ///
  /// That is reachable from ordinary use, not just from two engines: a capture
  /// can be started and stopped from a worker isolate
  /// (`SoLoudIsolate.startMixerOutputStream()`) while engine teardown stops the
  /// same capture from its own worker thread.
  ///
  /// It also carries the "no capture may start once teardown has been decided"
  /// check, which has to be atomic with the start itself — otherwise a start
  /// that has already passed the check can still create a capture after
  /// teardown's stop() has run, leaving a live notification thread attached to
  /// a disposed engine.
  ///
  /// Lock ordering: `init_deinit_mutex -> mixer_lifecycle_mutex`. Never the
  /// reverse — startMixerCapture() holds a PlayerLease across this and never
  /// takes init_deinit_mutex, and teardown waits out the pins before, not
  /// while, holding this. The Dart callback gate stays a leaf below it: a start
  /// publishes its listener under the gate while holding this lock, and
  /// nothing takes this lock while holding the gate.
  std::mutex mixer_lifecycle_mutex;

  std::mutex engine_lifecycle_mutex;
  int64_t nativeInitOwnerEngineId = kNoEngineId;
  uint64_t engineInitGeneration = 0;

  /// Advanced every time a shutdown is requested, by any route.
  ///
  /// It exists for callers that cannot claim the engine synchronously. iOS has
  /// to hand the claim to its plugin over a method channel, so Dart is
  /// suspended between deciding to initialize and the claim actually being
  /// taken — and `deinit()` can run in that gap. Without this, the late claim
  /// would land *after* the teardown that superseded it, lowering the shutdown
  /// flag and leaving an ownership claim for an engine that no longer exists.
  ///
  /// Such a caller reads the epoch before it starts, and the claim is refused
  /// if the epoch has moved by the time it arrives. A synchronous caller has no
  /// gap to protect and does not need it.
  uint64_t engineShutdownEpoch = 0;

  /// Raise the shutdown flag and invalidate every prepare request that was
  /// already in flight. Callers must hold engine_lifecycle_mutex.
  void requestShutdownLocked()
  {
    engine_shutdown_requested.store(true, std::memory_order_release);
    ++engineShutdownEpoch;
  }

  /// A snapshot of the lifecycle claim, taken so a worker that will run later
  /// can tell whether the engine it was asked to act on is still the current
  /// one.
  struct EngineLifecycleClaim
  {
    int64_t ownerEngineId;
    uint64_t generation;
  };

  bool engineLifecycleClaimIsCurrent(const EngineLifecycleClaim &claim)
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
    return claim.ownerEngineId != kNoEngineId &&
           nativeInitOwnerEngineId == claim.ownerEngineId &&
           engineInitGeneration == claim.generation;
  }

  /// Accept a teardown for [engine_id] and capture the claim it is tearing
  /// down.
  ///
  /// Verifying the claim and raising engine_shutdown_requested in one critical
  /// section is what stops a detaching engine cancelling a *replacement*
  /// engine's initialization. prepareEngineInit() lowers that flag and
  /// re-claims under the same mutex, so the two can no longer interleave as:
  /// teardown reads the old claim, replacement re-claims and lowers the flag,
  /// teardown raises it again, and the replacement's initEngine() then refuses
  /// to initialize.
  bool tryBeginEngineTeardown(int64_t engine_id, EngineLifecycleClaim *out)
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);

    if (engine_id == kNoEngineId || nativeInitOwnerEngineId != engine_id)
      return false;

    *out = EngineLifecycleClaim{nativeInitOwnerEngineId, engineInitGeneration};
    // Rejects an initialization worker of this same engine that has not entered
    // native code yet, and any prepare request still in flight.
    requestShutdownLocked();
    return true;
  }

  void releaseEngineLifecycleClaim()
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
    nativeInitOwnerEngineId = kNoEngineId;
  }

  /// Release the claim only when it is still the one being torn down.
  ///
  /// An unconditional release lets a stale operation strip a live engine's
  /// ownership: a queued teardown worker whose engine has since been replaced
  /// would leave the replacement initialized but unowned, and an unowned engine
  /// can never be torn down when *its* FlutterEngine is destroyed.
  void releaseEngineLifecycleClaimIf(const EngineLifecycleClaim &claim)
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
    if (nativeInitOwnerEngineId == claim.ownerEngineId &&
        engineInitGeneration == claim.generation)
      nativeInitOwnerEngineId = kNoEngineId;
  }

  /// Whether every one of [values] is a finite number. Dart doubles can be
  /// NaN or infinite; SoLoud converts some of them to integers, which is
  /// undefined for those values, and mixes the others straight into the
  /// output.
  template <typename... T>
  bool allFinite(T... values)
  {
    return (std::isfinite(static_cast<double>(values)) && ...);
  }

  /// Run [body], the work of an export that returns PlayerErrors, so that no
  /// C++ exception leaves it: Dart calls the exports through FFI, where an
  /// exception aborts the process.
  template <typename F>
  PlayerErrors noThrow(F &&body) noexcept
  {
    try
    {
      return body();
    }
    catch (const std::bad_alloc &)
    {
      return outOfMemory;
    }
    catch (const std::length_error &)
    {
      // A size beyond what a container can hold.
      return outOfMemory;
    }
    catch (...)
    {
      return unknownError;
    }
  }
} // namespace

#ifdef __cplusplus
extern "C"
{
#endif

  /// mutex to lock the init and dispose methods.
  std::mutex init_deinit_mutex;

  /// Set by Dart as soon as a shutdown is requested, so worker scheduling
  /// cannot make a later init resurrect the engine.
  std::atomic<bool> engine_shutdown_requested{false};

  /// Lock-free readiness publication for UI-side isInitialized queries.
  std::atomic<bool> engine_initialized{false};

  /// mutex to lock the loading audio methods and make safe operations on
  /// player.sounds list.
  std::mutex loadMutex;

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
  /// Defined with the other test hooks, far below. Inert unless a test arms it.
  static void soloudTestInitBarrier();
#endif

  // Deliberately allocate on the heap and hold via reference so no static destructor
  // is registered by any compiler (MSVC, Clang, GCC). At process exit, the OS
  // reclaims all resources; running Player::~Player() at exit causes deadlocks on Windows
  // (due to ExitProcess terminating audio threads under loader lock) and crashes on macOS.
  std::unique_ptr<Player> &player = *new std::unique_ptr<Player>(std::make_unique<Player>());

  /// Pins the global `player` for the length of an export that uses it, so a
  /// teardown on another thread cannot dispose, destroy or replace that Player
  /// while the export is still using it. Exports run on any isolate's thread:
  /// the realtime stream API is fed from background isolates, the device
  /// operations run on worker isolates, and dispose() runs in `Isolate.run`.
  ///
  /// Every export that reaches the Player holds either init_deinit_mutex,
  /// which teardown holds throughout, or a pin. Only initialization,
  /// teardown, loads and a few other lifecycle calls take the mutex. Code
  /// that already runs inside a pinned export (a callback SoLoud makes while
  /// stopping a voice, for one) may read `player` directly. So may the
  /// threads the Player owns, the audio thread among them:
  /// Player::dispose() stops them all before `player` is reset.
  ///
  /// A pin is a count, not a lock: taking one never waits, and holding one
  /// excludes nothing but the teardown, which waits for every pin to be
  /// released before it disposes, destroys or replaces the Player (see
  /// PlayerPinExclusion). So the device operations, whose backend call can
  /// block for tens of seconds (a device rebuild has been seen to take 46 s),
  /// pin the Player instead of holding init_deinit_mutex, and nothing that
  /// waits for that mutex -- disposeSound(), which Dart calls synchronously
  /// on the UI thread, used to take it -- waits for them.
  ///
  /// There are two kinds because teardown drains them in two steps:
  ///   * device pins (startAudioDevice(), stopAudioDevice(), changeDevice())
  ///     last as long as a backend call. Teardown refuses new ones and waits
  ///     for the ones in flight first. It is not touching the Player yet, so
  ///     other pinned calls keep running normally meanwhile.
  ///   * operation pins, taken by every other export that uses the Player,
  ///     last as long as the export's own work. Teardown refuses new ones only once the device
  ///     pins have drained, then waits out the ones in flight.
  /// A refused pin means teardown already owns the Player: the caller returns
  /// without touching it, with the result it would get once the engine is
  /// torn down. One std::shared_mutex cannot drain in two steps, and a
  /// writer waiting on it blocks new readers on some platforms (libc++), so
  /// the short calls would queue behind the long ones.
  ///
  /// initEngine() needs no exclusion: it never destroys or replaces a Player
  /// (it installs one only where `player` is null, which no pin can hold), and
  /// every pinned call checks Player::isInited() itself.
  ///
  /// Lock ordering: player_pin_mutex is a leaf, held only to read `player` and
  /// update the counters below. A pin holder must never take
  /// init_deinit_mutex or loadMutex -- teardown waits for pins while holding
  /// both -- nor wait for a teardown to finish. Taking a pin never waits, so a
  /// pin may be taken with any other lock held.
  enum class PlayerPinKind
  {
    device,
    operation,
  };

  static std::mutex player_pin_mutex;
  static std::condition_variable player_pin_released;
  // Guarded by player_pin_mutex.
  static int player_device_pins = 0;
  static int player_operation_pins = 0;
  static bool player_device_pins_refused = false;
  static bool player_operation_pins_refused = false;

  class PlayerPin
  {
  public:
    explicit PlayerPin(PlayerPinKind kind) : mKind(kind)
    {
      {
        std::lock_guard<std::mutex> guard(player_pin_mutex);
        if (refused(kind) || player.get() == nullptr)
          return;
        mPlayer = player.get();
        ++count(kind);
      }
      if (kind == PlayerPinKind::operation)
        SOLOUD_TEST_BARRIER(playerOperationPinned);
    }

    ~PlayerPin()
    {
      if (mPlayer == nullptr)
        return;
      bool teardownWaiting;
      {
        std::lock_guard<std::mutex> guard(player_pin_mutex);
        // Only a teardown waits for pins, and only for the kind it is
        // refusing, so there is no one to wake on most releases.
        teardownWaiting = --count(mKind) == 0 && refused(mKind);
      }
      if (teardownWaiting)
        player_pin_released.notify_all();
    }

    /// Waits for a teardown in progress to finish instead of being refused,
    /// for a caller that must not give up (vst3AudioThreadBarrier()). It must
    /// hold no pin itself: the teardown waits for that one.
    enum class WaitForTeardown
    {
      tag,
    };
    PlayerPin(PlayerPinKind kind, WaitForTeardown) : mKind(kind)
    {
      std::unique_lock<std::mutex> lock(player_pin_mutex);
      player_pin_released.wait(lock, [kind]
                               { return !refused(kind); });
      if (player.get() == nullptr)
        return;
      mPlayer = player.get();
      ++count(kind);
    }

    PlayerPin(const PlayerPin &) = delete;
    PlayerPin &operator=(const PlayerPin &) = delete;

    /// The pinned Player, or nullptr when there is none or teardown refused
    /// the pin.
    Player *get() const { return mPlayer; }

  private:
    static int &count(PlayerPinKind kind)
    {
      return kind == PlayerPinKind::device ? player_device_pins
                                           : player_operation_pins;
    }

    static bool refused(PlayerPinKind kind)
    {
      return kind == PlayerPinKind::device ? player_device_pins_refused
                                           : player_operation_pins_refused;
    }

    const PlayerPinKind mKind;
    Player *mPlayer = nullptr;
  };

  /// Held by disposeLocked() for as long as it may dispose, destroy or replace
  /// the Player. Constructing it refuses new device pins and waits out the
  /// in-flight ones, then does the same for operation pins; destroying it
  /// accepts pins again, against whichever Player is installed by then.
  ///
  /// Only ever constructed with init_deinit_mutex held, so there is never more
  /// than one.
  class PlayerPinExclusion
  {
  public:
    PlayerPinExclusion()
    {
      std::unique_lock<std::mutex> lock(player_pin_mutex);
      player_device_pins_refused = true;
      player_pin_released.wait(lock, []
                               { return player_device_pins == 0; });
      player_operation_pins_refused = true;
      player_pin_released.wait(lock, []
                               { return player_operation_pins == 0; });
    }

    ~PlayerPinExclusion()
    {
      {
        std::lock_guard<std::mutex> guard(player_pin_mutex);
        player_device_pins_refused = false;
        player_operation_pins_refused = false;
      }
      // For the callers that wait for a teardown to finish rather than give
      // up (vst3AudioThreadBarrier()).
      player_pin_released.notify_all();
    }

    PlayerPinExclusion(const PlayerPinExclusion &) = delete;
    PlayerPinExclusion &operator=(const PlayerPinExclusion &) = delete;
  };

  /// An operation pin that yields the Player only while it is initialized.
  class PlayerLease
  {
  public:
    PlayerLease() : mPin(PlayerPinKind::operation)
    {
      Player *p = mPin.get();
      mPlayer = (p != nullptr && p->isInited()) ? p : nullptr;
    }
    PlayerLease(const PlayerLease &) = delete;
    PlayerLease &operator=(const PlayerLease &) = delete;

    explicit operator bool() const { return mPlayer != nullptr; }
    Player *operator->() const { return mPlayer; }

  private:
    const PlayerPin mPin;
    Player *mPlayer = nullptr;
  };

  typedef void (*dartVoiceEndedCallback_t)(unsigned int handle, double position);
  typedef void (*dartFileLoadedCallback_t)(enum PlayerErrors *, char *completeFileName, unsigned int *, uint64_t *counter);
  typedef void (*dartStateChangedCallback_t)(enum PlayerStateEvents *);
  // dartMixerOutputDataCallback_t and dartVisualizationCallback_t come from enums.h

  // to be used by `NativeCallable`, these functions must return void.
  // Atomic so the audio thread can safely snapshot the pointer before calling.
  std::atomic<dartVoiceEndedCallback_t> dartVoiceEndedCallback{nullptr};
  std::atomic<dartFileLoadedCallback_t> dartFileLoadedCallback{nullptr};
  std::atomic<dartStateChangedCallback_t> dartStateChangedCallback{nullptr};
  std::atomic<dartMixerOutputDataCallback_t> dartMixerOutputDataCallback{nullptr};
  std::atomic<dartVisualizationCallback_t> dartVisualizationCallback{nullptr};

  /// Monotonic engine session counter, bumped every time the native player
  /// is torn down and recreated by `dispose()`. Voice handles restart from
  /// scratch in the new Player, and on the web the voiceEnded events posted
  /// by the old engine travel asynchronously (web worker round-trip, plus a
  /// main-thread proxy hop on the AudioWorklet build), so they can arrive
  /// after the new engine has started and kill a new voice that reused the
  /// same handle id. Events are tagged with the generation of the engine
  /// that emitted them, letting the Dart side drop stale ones.
  std::atomic<unsigned int> engineGeneration{0};

  //////////////////////////////////////////////////////////////
  /// WEB WORKER

#ifdef __EMSCRIPTEN__
  /// Create the web worker and store a global "Module_soloud.workerUri" in JS.
  FFI_PLUGIN_EXPORT bool createWorkerInWasm()
  {
    printf("CPP bool createWorkerInWasm()\n");

    return EM_ASM_INT({
      // Create a new Worker from the URI
      var workerUri = "assets/packages/flutter_soloud/web/worker.dart.js";
      console.log("EM_ASM creating Web Worker!");
      try
      {
        var newWorker = new Worker(workerUri);
        // Replace the existing worker only after the new one was created,
        // so a failed (re)creation doesn't lose a working worker.
        if (Module_soloud.wasmWorker)
        {
          try
          {
            Module_soloud.wasmWorker.terminate();
            console.log("EM_ASM terminated existing Web Worker.");
          }
          catch (e)
          {
            console.error('Failed to terminate existing worker:', e);
          }
        }
        Module_soloud.wasmWorker = newWorker;
        return 1;
      }
      catch (e)
      {
        console.error('Failed to create worker:', e);
        return 0;
      }
    });
  }

  /// Posts an event message to the web event worker. MUST run on the main
  /// browser thread, which is where Module_soloud.wasmWorker lives.
  static void postMessageToEventWorker(int message, int value, int generation)
  {
    EM_ASM(
        {
          if (Module_soloud.wasmWorker)
          {
            // Send the message
            Module_soloud.wasmWorker.postMessage({
              message : UTF8ToString($0),
              value : $1,
              generation : $2,
            });
            // console.log("EM_ASM posting message " + UTF8ToString($0) +
            //     " with value " + $1);
          }
          else
          {
            console.error('flutter_soloud: the event worker is not created; dropping message "' + UTF8ToString($0) + '"');
          }
        },
        message, value, generation);
  }

  /// Posts the end of a voice to the web event worker: its [handle] and the
  /// [position] it ended at. MUST run on the main browser thread, as
  /// postMessageToEventWorker().
  static void postVoiceEndedToEventWorker(int handle, double position,
                                          int generation)
  {
    EM_ASM(
        {
          if (Module_soloud.wasmWorker)
          {
            Module_soloud.wasmWorker.postMessage({
              message : 'voiceEndedCallback',
              value : $0,
              position : $1,
              generation : $2,
            });
          }
          else
          {
            console.error('flutter_soloud: the event worker is not created; dropping message "voiceEndedCallback"');
          }
        },
        handle, position, generation);
  }

  /// Posts an event message to the web event worker with an explicit engine
  /// session [generation] (see engineGeneration). Safe to call from any
  /// thread: off the main browser thread the post is routed through the
  /// AudioWorklet message port.
  static void sendToWorkerGen(const char *message, int value,
                              unsigned int generation)
  {
#ifdef MA_ENABLE_AUDIO_WORKLETS
    if (!emscripten_is_main_browser_thread())
    {
      // On the multi-threaded (AudioWorklet) build `voiceEndedCallback` fires
      // from the AudioWorklet rendering thread. MAIN_THREAD_ASYNC_EM_ASM does
      // NOT proxy to the main browser thread from there: it executes in the
      // worklet's own JS realm, where Module_soloud.wasmWorker does not exist
      // and every event would be dropped. Route the post through the
      // AudioWorklet message port instead; it runs postMessageToEventWorker
      // on the main thread.
      emscripten_audio_worklet_post_function_viii(
          EMSCRIPTEN_AUDIO_MAIN_THREAD, postMessageToEventWorker,
          (int)(uintptr_t)message, value, (int)generation);
      return;
    }
#endif
    // Main browser thread (or the single-threaded build): post directly.
    postMessageToEventWorker((int)(uintptr_t)message, value, (int)generation);
  }

  /// Post a message with the web worker.
  FFI_PLUGIN_EXPORT void sendToWorker(const char *message, int value)
  {
    // The generation is captured now, on the calling thread: delivery to the
    // main thread is asynchronous and can complete after the engine has been
    // torn down and re-initialized, and the event must stay tagged with the
    // session that produced it.
    sendToWorkerGen(message, value,
                    engineGeneration.load(std::memory_order_acquire));
  }

  /// Returns the current engine session counter (see [engineGeneration]).
  FFI_PLUGIN_EXPORT unsigned int getEngineGeneration()
  {
    return engineGeneration.load(std::memory_order_acquire);
  }

  /// Posts a mixer output packet notification to the web event worker. MUST
  /// run on the main browser thread, which is where Module_soloud.wasmWorker
  /// lives. Without a worker nobody can claim the packet, so it is discarded.
  ///
  /// A message of its own, 'mixerOutputPacket', rather than the
  /// 'mixerOutputData' that carried a heap address: the Dart side can tell
  /// a token from an address whichever wasm build it runs against.
  static void postMixerOutputToEventWorker(int token, int length,
                                           int captureId)
  {
    const int posted = EM_ASM_INT(
        {
          if (Module_soloud.wasmWorker)
          {
            Module_soloud.wasmWorker.postMessage({
              message : 'mixerOutputPacket',
              token : $0,
              length : $1,
              captureId : $2,
            });
            return 1;
          }
          return 0;
        },
        token, length, captureId);
    if (!posted)
      MixerOutput::discardPacket(reinterpret_cast<uint8_t *>(
          static_cast<uintptr_t>(static_cast<uint32_t>(token))));
  }

  /// Notify the web worker that a mixer output packet is ready.
  /// [token] opaque packet token, passed on without dereferencing it.
  /// [length] number of bytes in the packet.
  /// [captureId] identifies the active capture session so the Dart side
  /// can discard stale notifications.
  static void sendMixerOutputToWorker(size_t token, size_t length,
                                      uint32_t captureId)
  {
#ifdef MA_ENABLE_AUDIO_WORKLETS
    if (!emscripten_is_main_browser_thread())
    {
      // Same AudioWorklet routing as sendToWorker(): on the multi-threaded
      // build the notification runs inline in the audio callback, i.e. on the
      // AudioWorklet rendering thread (see MixerOutput::onAudioData), where
      // MAIN_THREAD_ASYNC_EM_ASM would execute in the worklet's own JS realm
      // and never reach the event worker on the main thread.
      emscripten_audio_worklet_post_function_viii(
          EMSCRIPTEN_AUDIO_MAIN_THREAD, postMixerOutputToEventWorker,
          static_cast<int>(token), static_cast<int>(length),
          static_cast<int>(captureId));
      return;
    }
#endif
    // Main browser thread (or the single-threaded build): post directly.
    postMixerOutputToEventWorker(static_cast<int>(token),
                                 static_cast<int>(length),
                                 static_cast<int>(captureId));
  }
#endif

  FFI_PLUGIN_EXPORT void nativeFree(void *pointer) { free(pointer); }

  /// Body of [voiceEndedCallback], factored out so the whole body can run on
  /// the main browser thread with the engine session [generation] captured
  /// on the thread that produced the event. It reads `player` unpinned: it
  /// runs on the audio thread or inside a pinned export (see PlayerPin).
  static void voiceEndedBody(unsigned int *handle, double position,
                             unsigned int generation)
  {
    SOLOUD_TEST_BARRIER(voiceEndedBeforeRemoval);
    if (player != nullptr)
    {
      player->removeHandle(*handle);
    }

#ifdef __EMSCRIPTEN__
    postVoiceEndedToEventWorker((int)*handle, position, (int)generation);
#endif

    // The `dartVoiceEndedCallback` is not set on Web.
    // Held across the call, not just the load: a retirement running
    // concurrently must not return while a trampoline is still executing,
    // because the isolate that owns it is about to go away.
    const dart_callbacks::InvocationPass pass;
    if (!pass.isLive(globalCallbackGeneration))
      return;
    auto voiceEndedCb = dartVoiceEndedCallback.load(std::memory_order_acquire);
    if (voiceEndedCb == nullptr)
      return;
    voiceEndedCb(*handle, position);
  }

#if (defined(__EMSCRIPTEN__) && defined(MA_ENABLE_AUDIO_WORKLETS)) || defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
  /// Entry point posted from the AudioWorklet rendering thread to the main
  /// browser thread (see voiceEndedCallback).
  static void voiceEndedForwardToMain(int handle, double position,
                                      int generation)
  {
    // The handle may already belong to a new Player. Dart's generation
    // check comes too late to protect removeHandle() in voiceEndedBody.
    if ((unsigned int)generation != engineGeneration.load(std::memory_order_acquire))
      return;
    unsigned int h = (unsigned int)handle;
    voiceEndedBody(&h, position, (unsigned int)generation);
  }
#endif

#ifdef SOLOUD_LIFECYCLE_TEST_HOOKS
  unsigned int soloudTestEngineGeneration()
  {
    return engineGeneration.load(std::memory_order_acquire);
  }

  void soloudTestForwardVoiceEnd(unsigned int handle, unsigned int generation)
  {
    voiceEndedForwardToMain((int)handle, 0, (int)generation);
  }
#endif

  /// The callback to monitor when a voice ends.
  ///
  /// It is called by void `Soloud::stopVoice_internal(unsigned int aVoice)` when
  /// a voice ends and comes from the audio thread (so on the web, from a
  /// different web worker).
  ///
  /// [position] is the one the voice ended at, in seconds: getPosition() gives
  /// 0 for [handle] by now.
  FFI_PLUGIN_EXPORT void voiceEndedCallback(unsigned int *handle, double position)
  {
    if (handle == nullptr)
      return;
#if defined(__EMSCRIPTEN__) && defined(MA_ENABLE_AUDIO_WORKLETS)
    if (!emscripten_is_main_browser_thread())
    {
      // On the AudioWorklet rendering thread the body would take the player's
      // sounds_mutex (findByHandle/removeHandle); a contended lock on this
      // thread lowers to a futex wait, which Emscripten aborts on (futex
      // waits are illegal on AudioWorklet threads). Do everything on the
      // main browser thread instead. The generation must be captured now:
      // the engine may be re-initialized before the main thread runs the
      // body, and the event must stay tagged with the session that produced
      // it.
      const unsigned int h = *handle;
      const unsigned int generation =
          engineGeneration.load(std::memory_order_acquire);
      emscripten_audio_worklet_post_function_sig(
          EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)voiceEndedForwardToMain,
          "idi", (int)h, position, (int)generation);
      return;
    }
#endif
    voiceEndedBody(handle, position,
                   engineGeneration.load(std::memory_order_acquire));
  }
  
  /// Requests a device-idle evaluation after SoLoud stops or pauses a voice.
  /// SoLoud invokes this only after releasing its audio mutex.
  FFI_PLUGIN_EXPORT void voiceInactiveCallback()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() != nullptr)
      pin.get()->evaluateAudioDeviceIdle();
  }

#if defined(__EMSCRIPTEN__) && defined(MA_ENABLE_AUDIO_WORKLETS)
  /// Entry point posted from the AudioWorklet rendering thread to the main
  /// browser thread (see voiceInactiveFromMixer).
  static void voiceInactiveForwardToMain()
  {
    voiceInactiveCallback();
  }
#endif

  /// SoLoud's voice-inactive callback: the mixer, after a mix in which a
  /// voice stopped or paused, asks for a device-idle evaluation. It must not
  /// wait for a lock (see Player::requestAudioDeviceIdleFromMixer()); false
  /// makes the mixer ask again after its next mix.
  static bool voiceInactiveFromMixer()
  {
#if defined(__EMSCRIPTEN__) && defined(MA_ENABLE_AUDIO_WORKLETS)
    if (!emscripten_is_main_browser_thread())
    {
      // On the AudioWorklet rendering thread the evaluation counts voices,
      // which takes SoLoud's audio mutex; a contended lock there aborts (see
      // voiceEndedCallback). Evaluate on the main browser thread instead.
      emscripten_audio_worklet_post_function_v(EMSCRIPTEN_AUDIO_MAIN_THREAD,
                                               voiceInactiveForwardToMain);
      return true;
    }
#endif
    return player == nullptr || player->requestAudioDeviceIdleFromMixer();
  }

  /// The callback to monitor when a file is loaded.
  ///
  /// [registrationGeneration] is the global registration that was live when
  /// the load began. A load decodes without the lifecycle locks, so a teardown
  /// and a fresh registration can both happen while it runs; the result
  /// belongs to the isolate that asked for it, never to its replacement, whose
  /// load counter may well have restarted and collide.
  void fileLoadedCallback(enum PlayerErrors error, char *completeFileName, unsigned int *hash, uint64_t counter,
                          uint64_t registrationGeneration)
  {
    const dart_callbacks::InvocationPass pass;
    if (!pass.isLive(registrationGeneration))
      return;
    auto fileLoadedCb = dartFileLoadedCallback.load(std::memory_order_acquire);
    if (fileLoadedCb == nullptr)
      return;
    // [e,name,n] pointers must be deleted on Dart.
    PlayerErrors *e = (PlayerErrors *)malloc(sizeof(PlayerErrors));
    *e = error;
    char *name = soloud_strdup(completeFileName);
    unsigned int *n = (unsigned int *)malloc(sizeof(unsigned int));
    *n = *hash;
    uint64_t *ts = (uint64_t *)malloc(sizeof(uint64_t));
    *ts = counter;
    fileLoadedCb(e, name, n, ts);
  }

  void stateChangedCallback(unsigned int state)
  {
    const dart_callbacks::InvocationPass pass;
    if (!pass.isLive(globalCallbackGeneration))
      return;
    auto stateChangedCb = dartStateChangedCallback.load(std::memory_order_acquire);
    if (stateChangedCb == nullptr)
      return;
    PlayerStateEvents *type = (PlayerStateEvents *)malloc(sizeof(PlayerStateEvents));
    *type = (PlayerStateEvents)state;
    stateChangedCb(type);
  }

#if defined(__ANDROID__)
  // Defined with the loaded marker, next to the JNI entry points.
  static void publishLoadedMarkerIfMissing();
#endif

  /// Set a Dart functions to call when an event occurs.
  ///
  /// [owner_engine_id] is the FlutterEngine whose isolate created these
  /// trampolines, or -1 where no engine lifecycle is available. It is recorded
  /// so that a detaching or hot-restarting engine can retire *its own*
  /// callables and never somebody else's.
  FFI_PLUGIN_EXPORT void
  setDartEventCallback(dartVoiceEndedCallback_t voice_ended_callback,
                       dartFileLoadedCallback_t file_loaded_callback,
                       dartStateChangedCallback_t state_changed_callback,
                       int64_t owner_engine_id)
  {
#if defined(__ANDROID__)
    // Before the claim below, so the plugin can find the library loaded by
    // the time there is a registration to retire.
    publishLoadedMarkerIfMissing();
#endif
    dart_callbacks::Registration registration;
    dartVoiceEndedCallback.store(voice_ended_callback,
                                 std::memory_order_release);
    dartFileLoadedCallback.store(file_loaded_callback,
                                 std::memory_order_release);
    dartStateChangedCallback.store(state_changed_callback,
                                   std::memory_order_release);
    // Claiming here retires every earlier registration, this engine's included,
    // and every source that recorded an earlier generation. The capture
    // packets in flight went to a callable that claim retires.
    MixerOutput::discardPackets();
    globalCallbackGeneration = registration.claim(owner_engine_id);
  }

  /// Null the process-global callable pointers. Ownership and liveness live in
  /// the gate; this is hygiene, so a stale pointer cannot be read back after
  /// the callables it names have been closed on the Dart side.
  ///
  /// The caller must hold the gate exclusively.
  static void clearDartCallbackPointersLocked()
  {
    dartVoiceEndedCallback.store(nullptr, std::memory_order_release);
    dartFileLoadedCallback.store(nullptr, std::memory_order_release);
    dartStateChangedCallback.store(nullptr, std::memory_order_release);
    dartMixerOutputDataCallback.store(nullptr, std::memory_order_release);
#ifndef __EMSCRIPTEN__
    mixerOutputPort.store(0, std::memory_order_release);
    mixerPostInteger.store(nullptr, std::memory_order_release);
#endif
    dartVisualizationCallback.store(nullptr, std::memory_order_release);
    // The packets in flight went to the callable just retired.
    Analyzer::abandonDartDispatches();
    MixerOutput::discardPackets();
    globalCallbackGeneration = dart_callbacks::kNoGeneration;
    mixerCallbackGeneration = dart_callbacks::kNoGeneration;
    visualizationCallbackGeneration = dart_callbacks::kNoGeneration;
  }

  /// Additionally null the Dart callbacks stored inside Player-owned state: the
  /// voice-ended/state-changed hooks and the per-BufferStream and
  /// per-PullBufferStream callbacks.
  ///
  /// This is hygiene too, and it is *not* what makes those callbacks inert —
  /// retiring the gate generation already did that, everywhere, without
  /// touching a single source. That matters because reaching them takes
  /// `sounds_mutex`, which may be contended during disposal. This must
  /// never run on a thread that cannot wait, in particular Android's
  /// platform thread.
  ///
  /// The caller must hold init_deinit_mutex, which owns the `player`
  /// unique_ptr that dispose() resets, and must *not* hold the gate.
  static void clearPlayerDartCallbackRegistrationsLocked()
  {
    if (player.get() != nullptr)
    {
      player.get()->clearDartCallbackRegistrations();
    }
  }

  /// Stop the mixer-output capture and every visualization (the engine
  /// output's and the buses'), whose threads invoke Dart callables. The caller
  /// must not hold the gate: these threads take it, and stopping joins them.
  ///
  /// [stillRetired], when given, is checked under the lock that starting each
  /// of them takes, and they are only stopped while it holds.
  ///
  /// Their data callbacks are left installed. Retirement has already made the
  /// dispatchers inert (they check the live generation), and nulling the
  /// callbacks here, with the gate released, could null the ones a newer
  /// registration had just installed.
  static void stopCaptureThreads(
      const std::function<bool()> &stillRetired = nullptr)
  {
    {
      std::lock_guard<std::mutex> mixerGuard(mixer_lifecycle_mutex);
      if (!stillRetired || stillRetired())
        MixerOutput::instance().stop();
    }
    Analyzer::disableAll(stillRetired);
  }

  /// stopCaptureThreads() for a retirement, which has to release the gate
  /// first. [retiredAt] is the lastClaimedGeneration() it read while retiring.
  ///
  /// A newer registration can be claimed as soon as the gate is free, and
  /// start capturing or visualizing for itself, which the stop must not undo:
  /// so nothing is stopped once one has been. A registration is claimed before
  /// anything is started for it, and the check runs under the lock each start
  /// takes, so either the claim is seen or the start waits for the stop. What
  /// is left running then is the newer registration's to keep or stop.
  static void stopCaptureThreadsRetiredAt(uint64_t retiredAt)
  {
    SOLOUD_TEST_BARRIER(retiredCaptureStopEntered);
    stopCaptureThreads([retiredAt]
                       { return dart_callbacks::lastClaimedGeneration() ==
                                retiredAt; });
  }

  FFI_PLUGIN_EXPORT void clearDartCallbackRegistrations()
  {
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);

    uint64_t retiredAt;
    {
      dart_callbacks::Registration registration;
      registration.retireAll();
      clearDartCallbackPointersLocked();
      retiredAt = dart_callbacks::lastClaimedGeneration();
    }

    // Outside the gate: stop() joins the encoder and notification threads, and
    // disableAll() the analyzer worker, and those threads take the gate to
    // invoke their callables.
    stopCaptureThreadsRetiredAt(retiredAt);
    clearPlayerDartCallbackRegistrationsLocked();
  }

  /// Retire every Dart callable owned by [engine_id] because its isolate is
  /// going away (a hot restart, or its FlutterEngine being destroyed). Returns
  /// false when a different engine owns the live registration, so a detaching
  /// engine never retires another one's callables.
  ///
  /// This runs on the Android platform (UI) thread, so it holds the gate only
  /// across a handful of stores, then stops the mixer capture and the
  /// visualizations, whose threads never wait on device or decode work. It
  /// waits for no device operation, no decode, no `sounds_mutex`, no
  /// `init_deinit_mutex` (held for the whole of dispose(), which joins the
  /// lifecycle scheduler and can inherit a stalled ma_device_stop()), and it
  /// spawns nothing. When it returns, every callable in the process — the
  /// global ones and every per-source one — is inert and no invocation is in
  /// flight.
  FFI_PLUGIN_EXPORT bool clearDartCallbackRegistrationsForEngine(
      int64_t engine_id)
  {
    if (engine_id == kNoEngineId)
      return false;

    uint64_t retiredAt;
    {
      dart_callbacks::Registration registration;
      if (!registration.retire(engine_id))
        return false;

      clearDartCallbackPointersLocked();
      retiredAt = dart_callbacks::lastClaimedGeneration();
    }
    // Outside the gate, as in clearDartCallbackRegistrations(): the threads
    // these join take the gate, so joining them while holding it would hang
    // whenever one was about to invoke its callable. Nothing can run once the
    // gate is released: the registration is retired.
    stopCaptureThreadsRetiredAt(retiredAt);
    return true;
  }

  FFI_PLUGIN_EXPORT void retireDartCallbacksFinalizer(void *token)
  {
    const int64_t engine_id = reinterpret_cast<intptr_t>(token);
    uint64_t retiredAt;
    {
      dart_callbacks::Registration registration;
      if (engine_id != kNoEngineId)
      {
        if (!registration.retire(engine_id))
          return;
      }
      else
      {
        registration.retireAll();
      }

      clearDartCallbackPointersLocked();
      retiredAt = dart_callbacks::lastClaimedGeneration();
    }
    // Outside the gate, as in clearDartCallbackRegistrationsForEngine().
    stopCaptureThreadsRetiredAt(retiredAt);
  }

  // Mixer output capture exports.

  static void dispatchMixerOutputToDart(uint8_t *data, size_t length);

  /// The isolate port a start delivers its packets to (native only).
  struct MixerCapturePort
  {
    mixer_output_port::PostInteger post;
    int64_t port;
    int64_t ownerEngineId;
  };

  /// Start the capture, and when [port] is given publish it as where the
  /// capture's packets go -- only once the start is admitted, so a refused
  /// start leaves the running capture's listener alone. [captureId], when
  /// given, receives the id of the capture this call started.
  static PlayerErrors startMixerCaptureFor(
      int format, int sampleRate, int channels, int bufferSizeBytes,
      int notificationThresholdBytes, int chunkPCMFrames,
      const MixerCapturePort *port, unsigned int *captureId)
  {
    if (captureId != nullptr)
      *captureId = 0;
    // Dart passes the format as a plain integer and the sizes as signed ones:
    // a negative size would become a huge size_t below.
    if (format < MIXER_OUTPUT_PCM_F32LE || format > MIXER_OUTPUT_WAV ||
        bufferSizeBytes <= 0 || notificationThresholdBytes <= 0)
      return invalidParameter;
    MixerOutputFormat outputFormat = static_cast<MixerOutputFormat>(format);

    // The capture copies the engine's own mix as the device callback hands it
    // over: interleaved frames of getBackendChannels() samples at the engine
    // rate. Nothing resamples or remixes it, so another rate would be
    // mislabelled audio and another channel count would read the device buffer
    // with the wrong frame size -- past its end, for more channels, on the
    // audio thread. Refuse both; <= 0 follows the engine.
    //
    // The lease is held through the start, so the engine cannot be torn down
    // and re-initialized in another format between this check and the
    // capture. Unlike init_deinit_mutex, it does not wait behind an engine
    // initialization or teardown that is busy with the device.
    const PlayerLease lease;
    if (!lease)
      return backendNotInited;
    const int engineRate =
        static_cast<int>(lease->soloud.getBackendSamplerate());
    const int engineChannels =
        static_cast<int>(lease->soloud.getBackendChannels());
    if ((sampleRate > 0 && sampleRate != engineRate) ||
        (channels > 0 && channels != engineChannels))
      return invalidParameter;
    int sr = engineRate;
    int ch = engineChannels;

    if (sr <= 0)
      sr = 44100;
    if (ch <= 0)
      ch = 2;

    std::lock_guard<std::mutex> mixerGuard(mixer_lifecycle_mutex);

    // Checked here rather than by the caller, and under the same lock as the
    // start, because Dart's readiness check always races the native transition:
    // requestEngineTeardownForEngine() raises this flag synchronously on the
    // platform thread, long before its worker gets to stop the mixer, so a
    // capture that begins after that point would otherwise outlive the engine
    // it belongs to. Ordering is now decided by this mutex: a start that gets
    // here first runs and is stopped by the teardown; one that arrives after is
    // refused.
    if (engine_shutdown_requested.load(std::memory_order_acquire))
      return backendNotInited;

    MixerOutput &capture = MixerOutput::instance();
#ifndef __EMSCRIPTEN__
    if (capture.isRunning())
    {
      // A packet only finds out that the running capture's port has closed
      // when one is due. Ask now: Dart ignores a 0, and a closed port refuses
      // it.
      const dart_callbacks::InvocationPass pass;
      const int64_t runningPort =
          mixerOutputPort.load(std::memory_order_acquire);
      const auto post = mixerPostInteger.load(std::memory_order_acquire);
      if (runningPort != 0 && post != nullptr &&
          pass.isLive(mixerCallbackGeneration) && !post(runningPort, 0))
        orphanedMixerCapture.store(capture.captureId(),
                                   std::memory_order_release);
    }
    // The isolate that started this capture has ended without stopping it,
    // and the notification thread cannot stop the capture it runs for.
    if (capture.isRunning() &&
        orphanedMixerCapture.load(std::memory_order_acquire) ==
            capture.captureId())
      capture.stop();
#else
    (void)port;
#endif
    // Before anything is published: a refused start must not take the
    // running capture's packets over.
    if (capture.isRunning())
      return playerAlreadyInited;

#ifndef __EMSCRIPTEN__
    if (port != nullptr)
    {
      {
        // Joins the live registration the way the mixer callable does, and
        // dies with it.
        dart_callbacks::Registration registration;
        if (port->ownerEngineId != kNoEngineId
                ? !registration.isOwnedBy(port->ownerEngineId)
                : registration.generation() == dart_callbacks::kNoGeneration)
          return backendNotInited;
        // The packets in flight went to the listener this one replaces.
        MixerOutput::discardPackets();
        dartMixerOutputDataCallback.store(nullptr, std::memory_order_release);
        mixerPostInteger.store(port->post, std::memory_order_release);
        mixerOutputPort.store(port->port, std::memory_order_release);
        orphanedMixerCapture.store(kNoOrphanedCapture,
                                   std::memory_order_release);
        mixerCallbackGeneration = registration.generation();
      }
      capture.setDataCallback(dispatchMixerOutputToDart);
    }
#endif

    const PlayerErrors result = noThrow([&]
                                        { return capture.start(
                                              outputFormat, sr, ch,
                                              static_cast<size_t>(bufferSizeBytes),
                                              static_cast<size_t>(notificationThresholdBytes),
                                              chunkPCMFrames); });
#ifndef __EMSCRIPTEN__
    if (result != noError && port != nullptr)
    {
      // Nothing runs for this listener. Do not keep a port its isolate may
      // close as soon as it sees the error.
      dart_callbacks::Registration registration;
      mixerOutputPort.store(0, std::memory_order_release);
      mixerPostInteger.store(nullptr, std::memory_order_release);
      mixerCallbackGeneration = dart_callbacks::kNoGeneration;
    }
#endif
    // Read before the lifecycle lock is released: a later query could see a
    // capture another isolate started meanwhile.
    if (result == noError && captureId != nullptr)
      *captureId = capture.captureId();
    return result;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors startMixerCapture(
      int format, int sampleRate, int channels,
      int bufferSizeBytes,
      int notificationThresholdBytes,
      int chunkPCMFrames)
  {
    return startMixerCaptureFor(format, sampleRate, channels, bufferSizeBytes,
                                notificationThresholdBytes, chunkPCMFrames,
                                nullptr, nullptr);
  }

#ifndef __EMSCRIPTEN__
  FFI_PLUGIN_EXPORT enum PlayerErrors startMixerCaptureOnPort(
      int format, int sampleRate, int channels, int bufferSizeBytes,
      int notificationThresholdBytes, int chunkPCMFrames,
      unsigned int *captureId, void *apiData, int64_t port,
      int64_t ownerEngineId)
  {
    if (captureId != nullptr)
      *captureId = 0;
    const MixerCapturePort listener{mixer_output_port::resolve(apiData), port,
                                    ownerEngineId};
    if (listener.post == nullptr || port == 0)
      return invalidParameter;
    return startMixerCaptureFor(format, sampleRate, channels, bufferSizeBytes,
                                notificationThresholdBytes, chunkPCMFrames,
                                &listener, captureId);
  }
#endif

  /// The caller holds mixer_lifecycle_mutex. That serializes this against
  /// engine teardown's own stop, and against another isolate's:
  /// MixerOutput::stop() joins both worker threads and resets the encoder and
  /// queue, none of which survives being run twice at once.
  static void stopMixerCaptureLocked()
  {
#ifdef __EMSCRIPTEN__
    // On the multi-threaded (AudioWorklet) build the audio callback runs on
    // the worklet rendering thread and encodes inline in onAudioData().
    // Synchronize with it before finalizing/freeing the encoder, otherwise
    // stop() can race an in-flight encode (use-after-free / OOB). The main
    // thread may block on the mutex (ALLOW_BLOCKING_ON_MAIN_THREAD); the
    // worklet side never blocks — it try-locks and emits silence on
    // contention (see soloud_miniaudio_audiomixer).
    const PlayerPin pin(PlayerPinKind::operation);
    // Refused: a teardown owns the Player and stops the capture itself, once
    // the pins have drained.
    if (pin.get() == nullptr)
      return;
    if (pin.get()->isInited())
    {
      pin.get()->soloud.lockAudioMutex_internal();
      MixerOutput::instance().stop();
      pin.get()->soloud.unlockAudioMutex_internal();
      return;
    }
#endif
    MixerOutput::instance().stop();
  }

  FFI_PLUGIN_EXPORT void stopMixerCapture()
  {
    std::lock_guard<std::mutex> mixerGuard(mixer_lifecycle_mutex);
    stopMixerCaptureLocked();
  }

  /// Stops the capture [captureId] names, if it is still the current one, and
  /// returns what its listener has not been given: the chunks notified but
  /// never claimed, then the ring's unread tail. All of it is copied before
  /// the lifecycle lock is released, so no start from another isolate can
  /// replace the ring in between. A capture another start has superseded is
  /// left running: only the old capture's own unclaimed chunks come back.
  ///
  /// The caller frees the result with nativeFree(). [chunkBytes] receives the
  /// size of a fixed chunk when the capture emitted them (0 otherwise), so the
  /// result can be delivered chunk by chunk, and [length] its size.
  FFI_PLUGIN_EXPORT unsigned char *stopMixerCaptureAndDrain(
      unsigned int captureId, size_t *chunkBytes, size_t *length)
  {
    size_t chunk = 0;
    size_t total = 0;
    unsigned char *result = nullptr;
    {
      std::lock_guard<std::mutex> mixerGuard(mixer_lifecycle_mutex);
      MixerOutput &capture = MixerOutput::instance();
      if (capture.captureId() != captureId)
      {
        result = MixerOutput::takeStoppedPackets(captureId, total, &chunk);
      }
      else
      {
        stopMixerCaptureLocked();
        size_t packetLength = 0;
        size_t tailLength = 0;
        uint8_t *packets =
            MixerOutput::takeStoppedPackets(captureId, packetLength);
        uint8_t *tail = capture.copyStoppedTail(tailLength);
        chunk = capture.chunkBytes();
        if (tailLength == 0)
        {
          result = packets;
          total = packetLength;
          packets = nullptr;
        }
        else if (packetLength == 0)
        {
          result = tail;
          total = tailLength;
          tail = nullptr;
        }
        else
        {
          result = static_cast<unsigned char *>(
              malloc(packetLength + tailLength));
          if (result != nullptr)
          {
            std::memcpy(result, packets, packetLength);
            std::memcpy(result + packetLength, tail, tailLength);
            total = packetLength + tailLength;
          }
        }
        free(packets);
        free(tail);
      }
    }
    if (chunkBytes != nullptr)
      *chunkBytes = result != nullptr ? chunk : 0;
    if (length != nullptr)
      *length = result != nullptr ? total : 0;
    return result;
  }

  /// A notification carries a packet token, never a borrowed ring pointer.
  /// Claiming it hands its immutable bytes to the caller, who frees them with
  /// nativeFree(); a token already claimed, or discarded because its listener
  /// was retired, returns null.
  FFI_PLUGIN_EXPORT unsigned char *takeMixerOutputPacket(
      unsigned char *token, unsigned int *captureId, size_t *length)
  {
    uint32_t id = 0;
    unsigned char *bytes = MixerOutput::takePacket(token, id, length);
    if (captureId != nullptr)
      *captureId = id;
    return bytes;
  }

  FFI_PLUGIN_EXPORT unsigned int getMixerCaptureId()
  {
    return MixerOutput::instance().captureId();
  }

  FFI_PLUGIN_EXPORT int isMixerCaptureRunning()
  {
    return MixerOutput::instance().isRunning() ? 1 : 0;
  }

  FFI_PLUGIN_EXPORT unsigned char *getMixerCaptureBufferPointer()
  {
    return MixerOutput::instance().getBufferPointer();
  }

  FFI_PLUGIN_EXPORT int getMixerCaptureBufferSize()
  {
    return static_cast<int>(MixerOutput::instance().getBufferSize());
  }

  FFI_PLUGIN_EXPORT int getMixerCaptureAvailableBytes()
  {
    return static_cast<int>(MixerOutput::instance().getAvailableBytes());
  }

  FFI_PLUGIN_EXPORT int getMixerCaptureReadOffset()
  {
    return static_cast<int>(MixerOutput::instance().getReadOffset());
  }

  FFI_PLUGIN_EXPORT void advanceMixerCaptureReadPosition(
      int bytes)
  {
    MixerOutput::instance().advanceReadPosition(
        static_cast<size_t>(bytes));
  }

  FFI_PLUGIN_EXPORT unsigned char *getMixerOutputWavHeader()
  {
    // start() and stop() rewrite the header under this lock.
    std::lock_guard<std::mutex> mixerGuard(mixer_lifecycle_mutex);
    const auto &header = MixerOutput::instance().getWavHeader();
    if (header.empty())
    {
      return nullptr;
    }

    auto *result = static_cast<unsigned char *>(malloc(header.size()));
    if (result == nullptr)
    {
      return nullptr;
    }
    std::memcpy(result, header.data(), header.size());
    return result;
  }

  /// What MixerOutput calls on its notification thread. Named rather than a
  /// lambda so a test can drive the exact function MixerOutput holds.
  ///
  /// [data] is a packet token (see MixerOutputDataCallback). Whatever does
  /// not hand it to a consumer discards it, or it would stay pending forever.
  static void dispatchMixerOutputToDart(uint8_t *data, size_t length)
  {
#ifdef __EMSCRIPTEN__
    // On the web the callback may fire from the audio thread, so we cannot call
    // Dart directly. Send the packet token to the web worker, which forwards
    // it to the main isolate.
    if (length == 0)
    {
      MixerOutput::discardPacket(data);
      return;
    }
    sendMixerOutputToWorker(reinterpret_cast<size_t>(data), length,
                            MixerOutput::instance().captureId());
#else
    // Held across the call so a retirement cannot return — and the owning
    // isolate cannot go away — while this trampoline is running. Checked
    // against the generation *this callable* was published at, not the one
    // currently live: those differ whenever the mixer callable outlives the
    // registration it joined.
    const dart_callbacks::InvocationPass pass;
    if (!pass.isLive(mixerCallbackGeneration))
    {
      MixerOutput::discardPacket(data);
      return;
    }
    const int64_t port = mixerOutputPort.load(std::memory_order_acquire);
    if (port != 0)
    {
      // A port outlives its isolate: once that isolate has ended the post is
      // refused, where a callable of it would abort the VM.
      if (!mixer_output_port::send(
              mixerPostInteger.load(std::memory_order_acquire), port, data))
        orphanedMixerCapture.store(MixerOutput::instance().captureId(),
                                   std::memory_order_release);
      return;
    }
    auto cb = dartMixerOutputDataCallback.load(std::memory_order_acquire);
    if (cb != nullptr)
    {
      cb(data, static_cast<uint64_t>(length));
    }
    else
    {
      MixerOutput::discardPacket(data);
    }
#endif
  }

  /// Publish the mixer-output callable and tag it with the registration it
  /// joins. [require_live] is false only for the lifecycle-free entry point
  /// below.
  static bool publishMixerOutputCallback(dartMixerOutputDataCallback_t callback,
                                         int64_t owner_engine_id,
                                         bool require_live)
  {
    {
      dart_callbacks::Registration registration;

      if (owner_engine_id != kNoEngineId)
      {
        // A caller that can name its engine must own the live registration.
        if (!registration.isOwnedBy(owner_engine_id))
          return false;
      }
      else if (require_live &&
               registration.generation() == dart_callbacks::kNoGeneration)
      {
        // A caller that cannot name its engine may still only join a
        // registration that is actually live.
        return false;
      }

      // The packets in flight went to the callable this one replaces.
      MixerOutput::discardPackets();
      dartMixerOutputDataCallback.store(callback, std::memory_order_release);
#ifndef __EMSCRIPTEN__
      // A callable replaces a port listener, and whatever capture it hears
      // from has a listener again.
      mixerOutputPort.store(0, std::memory_order_release);
      mixerPostInteger.store(nullptr, std::memory_order_release);
      orphanedMixerCapture.store(kNoOrphanedCapture, std::memory_order_release);
#endif
      mixerCallbackGeneration = registration.generation();
    }

    MixerOutput::instance().setDataCallback(dispatchMixerOutputToDart);
    return true;
  }

  /// Publish the mixer-output data callable for [owner_engine_id].
  ///
  /// Unlike the other three this one is published on its own, and re-published
  /// whenever mixer capture starts, so it cannot lean on setDartEventCallback()
  /// having just recorded the owner. It joins the live registration instead and
  /// carries that generation, so it dies with the registration it joined and
  /// cannot be revived by a later engine claiming a new one.
  ///
  /// [owner_engine_id] of -1 means "I cannot name my engine", not "there is no
  /// engine": a worker isolate reaches this through
  /// `SoLoudIsolate.startMixerOutputStream()`, and `PlatformDispatcher.engineId`
  /// is only set on the isolate the engine runs. Such a caller still may not
  /// publish into a retired registration — that is how a capture isolate that
  /// is still running while its FlutterEngine is being destroyed is stopped
  /// from re-arming a callable retirement has just made inert.
  ///
  /// What it cannot tell apart is a worker of engine A publishing while a
  /// *replacement* engine B holds the live registration; it would join B's.
  /// Closing that needs the worker to name its engine, which needs the id
  /// plumbed through the isolate that spawned it, and it only arises with
  /// overlapping FlutterEngines — which this package does not support.
  ///
  /// Returns whether the callable was published.
  FFI_PLUGIN_EXPORT bool setMixerOutputCallbackForEngine(
      dartMixerOutputDataCallback_t callback, int64_t owner_engine_id)
  {
    return publishMixerOutputCallback(callback, owner_engine_id,
                                      /*require_live=*/true);
  }

  /// Lifecycle-free entry point, for hosts where no registration is ever
  /// claimed. The web build binds this exported symbol directly from the
  /// prebuilt wasm, so its signature must not change — and it must keep
  /// publishing unconditionally, because the web never claims a generation and
  /// its dispatch does not consult one.
  FFI_PLUGIN_EXPORT void setMixerOutputCallback(
      dartMixerOutputDataCallback_t callback)
  {
    publishMixerOutputCallback(callback, kNoEngineId, /*require_live=*/false);
  }

#ifdef __EMSCRIPTEN__
  // Hand a packet to `_wasmVisualizationCallback`, which copies it out of the
  // wasm heap before returning.
  static void callWasmVisualizationCallback(int sourceId, int channelCount,
                                            int data, int waveSamples,
                                            int fftSamples)
  {
    EM_ASM(
        {
          if (globalThis._wasmVisualizationCallback)
          {
            globalThis._wasmVisualizationCallback($0, $1, $2, $3, $4);
          }
        },
        sourceId, channelCount, data, waveSamples, fftSamples);
  }
#endif

#if defined(__EMSCRIPTEN__) && defined(MA_ENABLE_AUDIO_WORKLETS)
  static void visualizationForwardToMain(int sourceId,
                                         int serial,
                                         int channelCount,
                                         int data,
                                         int waveSamples,
                                         int fftSamples)
  {
    // The analyzer may have been disabled, destroyed or restarted while this
    // was queued, and [data] freed with it: deliver only if it is still the
    // run that posted it. Disabling happens on this thread too, so it cannot
    // interleave with the read below.
    if (!Analyzer::finishWebDispatch(sourceId, static_cast<uint32_t>(serial)))
      return;
    callWasmVisualizationCallback(sourceId, channelCount, data, waveSamples,
                                  fftSamples);
  }
#endif

  void dispatchVisualizationToDart(Analyzer &source,
                                   const float *data,
                                   int32_t channelCount,
                                   int32_t waveSamples,
                                   int32_t fftSamples)
  {
#ifdef __EMSCRIPTEN__
#ifdef MA_ENABLE_AUDIO_WORKLETS
    if (!emscripten_is_main_browser_thread())
    {
      if (!source.tryBeginDispatch())
      {
        return;
      }
      emscripten_audio_worklet_post_function_sig(
          EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)visualizationForwardToMain, "iiiiii",
          source.sourceId(), static_cast<int>(source.serial()), channelCount,
          (int)(uintptr_t)data, waveSamples, fftSamples);
      return;
    }
#endif
    callWasmVisualizationCallback(source.sourceId(), channelCount,
                                  (int)(uintptr_t)data, waveSamples, fftSamples);
#else
    const dart_callbacks::InvocationPass pass;
    if (!pass.isLive(visualizationCallbackGeneration))
      return;
    auto cb = dartVisualizationCallback.load(std::memory_order_acquire);
    if (cb == nullptr)
      return;
    // The listener reads the packet later, on the Dart event loop, while the
    // analyzer reuses [data] for the next window (or frees it when disabled).
    // Hand Dart a copy, which it hands back to visualizationPacketDone(). The
    // analyzer sends nothing more until then.
    const size_t bytes = static_cast<size_t>(channelCount) *
                         static_cast<size_t>(waveSamples + fftSamples) *
                         sizeof(float);
    auto *packet = static_cast<float *>(malloc(bytes));
    if (packet == nullptr)
      return;
    memcpy(packet, data, bytes);
    // Before the call: Dart can report the copy done as soon as it has it.
    source.beginDartDispatch(packet);
    cb(source.sourceId(), channelCount, packet, waveSamples, fftSamples);
#endif
  }

  static bool publishVisualizationCallback(dartVisualizationCallback_t callback,
                                           int64_t owner_engine_id,
                                           bool require_live)
  {
    {
      dart_callbacks::Registration registration;

      if (owner_engine_id != kNoEngineId)
      {
        if (!registration.isOwnedBy(owner_engine_id))
          return false;
      }
      else if (require_live &&
               registration.generation() == dart_callbacks::kNoGeneration)
      {
        return false;
      }

      dartVisualizationCallback.store(callback, std::memory_order_release);
      visualizationCallbackGeneration = registration.generation();
      // The packets in flight went to the previous callable, which may be
      // closed. Even the same address may be a new callable by now.
      Analyzer::abandonDartDispatches();
    }

    Analyzer::setDataCallback(dispatchVisualizationToDart);
    return true;
  }

  FFI_PLUGIN_EXPORT bool setVisualizationCallbackForEngine(
      dartVisualizationCallback_t callback, int64_t owner_engine_id)
  {
    return publishVisualizationCallback(callback, owner_engine_id,
                                        /*require_live=*/true);
  }

  /// Native: Dart is done with a visualization packet it was handed. Frees it
  /// and lets the source that sent it send the next one: each source has at
  /// most one packet in flight, so a Dart isolate that falls behind is sent
  /// fewer, newer packets instead of a growing backlog.
  FFI_PLUGIN_EXPORT void visualizationPacketDone(float *packet)
  {
    if (packet == nullptr)
      return;
    Analyzer::finishDartDispatch(packet);
    free(packet);
  }

  FFI_PLUGIN_EXPORT void setVisualizationCallback(
      dartVisualizationCallback_t callback)
  {
    publishVisualizationCallback(callback, kNoEngineId, /*require_live=*/false);
  }

  //////////////////////////////////////////////////////////////////////////////////
  //////////////////////////////////////////////////////////////////////////////////
  //////////////////////////////////////////////////////////////////////////////////
  //////////////////////////////////////////////////////////////////////////////////
  //////////////////////////////////////////////////////////////////////////////////
  //////////////////////////////////////////////////////////////////////////////////
  //////////////////////////////////////////////////////////////////////////////////

  /// Check if the libopus and libogg are available at build time.
  FFI_PLUGIN_EXPORT bool areXiphLibsAvailable()
  {
#if !defined(NO_XIPH_LIBS)
    return true;
#else
  return false;
#endif
  }

  /// Initialize the player. Must be called before any other player functions.
  ///
  /// [sampleRate] the sample rate. Usually is 22050, 44100 (CD quality) or 48000.
  /// [bufferSize] the audio buffer size. Usually is 2048, but can be also 512
  /// when low latency is needed for example in games. [channels] 1=mono,
  /// 2=stereo, 4=quad, 6=5.1, 8=7.1.
  /// [devicePeriodFrames] small output device period used when
  /// [renderAheadFrames] enables the render-ahead ring; 0 = default (512).
  /// [renderAheadFrames] depth of the engine-owned render-ahead ring in
  /// frames; 0 disables it and keeps direct-to-device mixing.
  ///
  /// Returns [PlayerErrors.noError] if success.
  FFI_PLUGIN_EXPORT enum PlayerErrors initEngine(int deviceID,
                                                 unsigned int sampleRate,
                                                 unsigned int bufferSize,
                                                 unsigned int channels,
                                                 unsigned int lowLatency,
                                                 unsigned int devicePeriodFrames,
                                                 unsigned int renderAheadFrames)
  {
    std::lock_guard<std::mutex> guard(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);

    if (engine_shutdown_requested.load(std::memory_order_acquire))
    {
      engine_initialized.store(false, std::memory_order_release);
      return backendNotInited;
    }

    if (player.get() == nullptr)
    {
      // Published under player_pin_mutex, which is what PlayerPin reads
      // `player` under. With `player` null no pin can be holding one.
      std::unique_ptr<Player> created = std::make_unique<Player>();
      std::lock_guard<std::mutex> pinGuard(player_pin_mutex);
      player = std::move(created);
    }

    player.get()->setStateChangedCallback(stateChangedCallback);
    PlayerErrors res = (PlayerErrors)player.get()->init(
        sampleRate, bufferSize, channels, deviceID, lowLatency != 0,
        devicePeriodFrames, renderAheadFrames);
    if (res != noError)
    {
      engine_initialized.store(false, std::memory_order_release);
      return res;
    }

    // Set the callback for when a voice is ended/stopped
    player.get()->setVoiceEndedCallback(voiceEndedCallback);
    player.get()->setVoiceInactiveCallback(voiceInactiveFromMixer);
    Analyzer::setDataCallback(dispatchVisualizationToDart);

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
    soloudTestInitBarrier();
#endif

    if (engine_shutdown_requested.load(std::memory_order_acquire))
    {
      engine_initialized.store(false, std::memory_order_release);
      return backendNotInited;
    }

    engine_initialized.store(true, std::memory_order_release);

    return PlayerErrors::noError;
  }

  /// Android only: how SoLoud tags the AAudio stream's usage/contentType. Only
  /// takes effect with low-latency disabled. Call before initEngine(). No
  /// effect on other backends. [attributes]: 1 → media/music (default); 0 →
  /// leave unset, so the app can manage AudioAttributes externally (e.g. via
  /// the audio_session plugin); 2 → voice communication/speech.
  FFI_PLUGIN_EXPORT void setAndroidAAudioAttributes(unsigned int attributes)
  {
    SoLoud::miniaudio_setAndroidAAudioAttributes(attributes);
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors setLinuxAudioBackend(unsigned int backend)
  {
#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
    std::lock_guard<std::mutex> guard(init_deinit_mutex);
    if (player.get() == nullptr)
    {
      SoLoud::miniaudio_setLinuxAudioBackend(static_cast<int>(backend));
      return noError;
    }
    return player.get()->setLinuxAudioBackend(static_cast<LinuxAudioBackend>(backend));
#else
    (void)backend;
    return noError;
#endif
  }

  /// Set how long the audio output device keeps running while the engine is
  /// idle (no active voices) before it is automatically stopped, on every
  /// platform. [timeoutMs] < 0 keeps the device running indefinitely while idle
  /// (the deferred idle-pause is suppressed, so the device keeps rendering
  /// silence and the app keeps its OS audio session alive) and starts it
  /// immediately if it was stopped. [timeoutMs] == 0 stops the device as soon
  /// as possible once idle. [timeoutMs] > 0 keeps it running for that many
  /// milliseconds after going idle. Any play/unpause before the deadline
  /// cancels the pending stop. The default is 500. Can be called any time.
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
  /// Incremented once per completed FlutterEngine-owned teardown worker. Only
  /// the tests use it; the production API deliberately does not await that
  /// worker.
  std::atomic<int> engine_teardown_completed{0};
#endif

  /// Coalesces deferred applications of the idle-timeout policy. Every worker
  /// re-reads the published value, so one pending worker is enough no matter
  /// how many times the setter is called while the lifecycle mutex is busy.
  /// Bookkeeping for the single deferred idle-timeout worker.
  ///
  /// Guarded by its own tiny mutex, never by init_deinit_mutex: the setter runs
  /// on the UI isolate and must not wait behind a device operation. Nothing
  /// blocking happens under it.
  std::mutex idle_timeout_worker_mutex;
  /// Bumped by every publication. The worker compares it before going idle, so
  /// a value published while the worker was applying the previous one cannot be
  /// missed.
  uint64_t idle_timeout_publication = 0;
  bool idle_timeout_worker_running = false;

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
  /// Peak number of deferred workers alive at once. The whole point of the
  /// bookkeeping above is that this never exceeds 1.
  std::atomic<int> idle_timeout_worker_live{0};
  std::atomic<int> idle_timeout_worker_peak{0};
#endif

  /// Apply the published idle-timeout policy once init_deinit_mutex becomes
  /// available, without making the caller wait for it.
  ///
  /// Exactly one worker exists at a time and it always applies the newest
  /// published value. The naive alternatives both fail: clearing a "queued"
  /// flag before blocking lets every setter call spawn its own waiter, so a
  /// slow init collects a pile of threads; clearing it after applying instead
  /// drops a value published in the gap between the apply and the flag store.
  static void queueAudioDeviceIdleTimeoutApply()
  {
    {
      std::lock_guard<std::mutex> guard(idle_timeout_worker_mutex);
      ++idle_timeout_publication;
      if (idle_timeout_worker_running)
        return; // The running worker will observe the newer publication.
      idle_timeout_worker_running = true;
    }

    try
    {
      std::thread([]()
                  {
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
        const int live = idle_timeout_worker_live.fetch_add(
                             1, std::memory_order_acq_rel) + 1;
        int peak = idle_timeout_worker_peak.load(std::memory_order_acquire);
        while (live > peak &&
               !idle_timeout_worker_peak.compare_exchange_weak(
                   peak, live, std::memory_order_acq_rel))
        {
        }
#endif
        for (;;)
        {
          uint64_t applied;
          {
            std::lock_guard<std::mutex> guard(idle_timeout_worker_mutex);
            applied = idle_timeout_publication;
          }

          {
            std::lock_guard<std::mutex> guard(init_deinit_mutex);
            if (player.get() != nullptr)
              player.get()->applyPublishedAudioDeviceIdleTimeout();
          }

          SOLOUD_TEST_BARRIER(idleTimeoutWorkerApplied);

          std::lock_guard<std::mutex> guard(idle_timeout_worker_mutex);
          if (idle_timeout_publication == applied)
          {
            // Going idle and observing "nothing newer" happen under the same
            // lock the setter increments under, so a publication either sees
            // this worker still running (and is picked up by the loop above)
            // or starts a fresh one. It cannot fall between the two.
            idle_timeout_worker_running = false;
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
            idle_timeout_worker_live.fetch_sub(1, std::memory_order_acq_rel);
#endif
            return;
          }
        } })
          .detach();
    }
    catch (...)
    {
      std::lock_guard<std::mutex> guard(idle_timeout_worker_mutex);
      idle_timeout_worker_running = false;
      // Best effort. The policy is already published process-wide, so the next
      // init() still observes it.
    }
  }

  /// Set the idle-timeout policy. This is called synchronously from the UI
  /// isolate and is documented as callable at any time, so it must not block.
  FFI_PLUGIN_EXPORT void setAudioDeviceIdleTimeout(int64_t timeoutMs)
  {
    // Publish first, with no lock at all. The policy is process-global and
    // outlives any individual Player, so this alone guarantees the next init()
    // uses it even when no Player can consume the update right now.
    Player::publishAudioDeviceIdleTimeout(timeoutMs);

    // Applying it to the *current* Player needs that pointer pinned, which
    // means init_deinit_mutex -- and initEngine() holds that across the entire
    // native device open, which is seconds on Android and is exactly the stall
    // #481 moved off the UI isolate. Waiting for it here would put that stall
    // straight back on the UI thread, so take the lock only if it is free...
    {
      std::unique_lock<std::mutex> guard(init_deinit_mutex, std::try_to_lock);
      if (guard.owns_lock())
      {
        if (player.get() != nullptr)
          player.get()->applyPublishedAudioDeviceIdleTimeout();
        return;
      }
    }

    // ...and otherwise hand it to a thread that can afford to wait.
    queueAudioDeviceIdleTimeoutApply();
  }

  /// Stop the audio output device without deinitializing the engine. By default
  /// this is a successful no-op while voices are active. [force] stops the
  /// device even during active playback without mutating any voice.
  ///
  /// Pinned with a device PlayerPin rather than init_deinit_mutex, exactly as
  /// changeDevice() is -- see there for why and for the lock order. A pin
  /// refused because teardown has begun reports backendNotInited.
  FFI_PLUGIN_EXPORT enum PlayerErrors stopAudioDevice(unsigned int force)
  {
    const PlayerPin pin(PlayerPinKind::device);
    if (pin.get() == nullptr)
      return backendNotInited;

    SOLOUD_TEST_BARRIER(stopAudioDeviceEntered);

    return pin.get()->stopAudioDevice(force != 0);
  }

  /// Restart the audio output device previously stopped by stopAudioDevice(),
  /// so existing voices and loaded sounds keep operating. Idempotent: a no-op
  /// if the device is already started.
  ///
  /// Pinned like stopAudioDevice().
  FFI_PLUGIN_EXPORT enum PlayerErrors startAudioDevice()
  {
    const PlayerPin pin(PlayerPinKind::device);
    if (pin.get() == nullptr)
      return backendNotInited;

    SOLOUD_TEST_BARRIER(startAudioDeviceEntered);

    return pin.get()->startAudioDevice();
  }

  /// Get the current state of the audio output device. Returns
  /// [AudioDeviceState.audioDeviceUninitialized] if the engine is not
  /// initialized.
  FFI_PLUGIN_EXPORT enum AudioDeviceState getAudioDeviceState()
  {
    // Read the process-global backend state directly so this cheap synchronous
    // query never waits behind an initialization or lifecycle API call.
    return (AudioDeviceState)SoLoud::miniaudio_getAudioDeviceState();
  }

  /// Test-only hook that sends an interruption through miniaudio's normal
  /// notification callback. This is intentionally absent from the public API.
  FFI_PLUGIN_EXPORT void debugTriggerAudioInterruption(unsigned int began)
  {
    std::lock_guard<std::mutex> guard(init_deinit_mutex);
    if (player.get() == nullptr || !player.get()->isInited())
      return;
    SoLoud::miniaudio_debugTriggerAudioInterruption(began != 0);
  }

  /// List at most [capacity] playback devices into the caller's arrays, each
  /// of which must hold [capacity] entries. [n_devices] is the number
  /// written.
  FFI_PLUGIN_EXPORT void listPlaybackDevicesBounded(char **devicesName,
                                                    int **deviceId,
                                                    int **isDefault,
                                                    int *n_devices,
                                                    int capacity)
  {
    if (n_devices == nullptr)
      return;
    *n_devices = 0;
    if (capacity <= 0 || devicesName == nullptr || deviceId == nullptr ||
        isDefault == nullptr)
      return;

    // Deliberately not routed through the global `player`: `dispose()` now runs
    // on a worker isolate, so reading that `unique_ptr` here would race with it
    // being reset and replaced. Enumeration needs no player state, so call it
    // directly instead of guarding with the lifecycle mutex — taking that lock
    // would stall this (UI-thread) call for the whole of an in-flight
    // `initEngine()`, which is the very block this release removes.
    std::vector<PlaybackDevice> d = Player::listPlaybackDevices();

    int numDevices = 0;
    for (int i = 0; i < (int)d.size() && numDevices < capacity; i++)
    {
      /// A device needs a name, but a short one ("DAC", "HDMI") is fine.
      if (d[i].name.empty())
        continue;

      bool hasSpecialChar = false;
      /// check if the device name has some strange chars (happens on Linux)
      /// It happens that some results had the name composed of non-text
      /// ASCII characters with values <0x20 (blank space) which cannot be
      /// real devices and should be ignored. Doesn't happen on my Linux
      /// anymore (maybe was a bug on audio drivers?), but worth checking
      /// to be sure. Only the bytes the name has are scanned: the
      /// terminating NUL of a shorter name is not a control character.
      for (size_t n = 0; n < 5 && n < d[i].name.size(); n++)
      {
        if (d[i].name[n] < 0x20 && d[i].name[n] >= 0)
          hasSpecialChar = true;
      }
      if (hasSpecialChar)
        continue;

      devicesName[numDevices] = soloud_strdup(d[i].name.c_str());
      isDefault[numDevices] = (int *)malloc(sizeof(int));
      *isDefault[numDevices] = d[i].isDefault;
      deviceId[numDevices] = (int *)malloc(sizeof(int));
      *deviceId[numDevices] = d[i].id;

      numDevices++;
    }
    *n_devices = numDevices;
  }

  /// List playback devices, at most 50 of them. This export takes no
  /// capacity, and the web bindings, which still call it, allocate arrays of
  /// 50 entries. Prefer listPlaybackDevicesBounded().
  FFI_PLUGIN_EXPORT void listPlaybackDevices(char **devicesName, int **deviceId,
                                             int **isDefault, int *n_devices)
  {
    constexpr int kLegacyPlaybackDeviceCapacity = 50;
    listPlaybackDevicesBounded(devicesName, deviceId, isDefault, n_devices,
                               kLegacyPlaybackDeviceCapacity);
  }

  /// The sample rate, in Hz, the playback device [deviceID] works at now, or
  /// 0 when the device is not found or the audio backend does not report a
  /// single rate for it. -1 is the default OS output device. Can be called
  /// before the engine is initialized.
  FFI_PLUGIN_EXPORT unsigned int getPlaybackDeviceSampleRate(int deviceID)
  {
    // Not routed through the global `player`, for the reasons given in
    // listPlaybackDevicesBounded().
    try
    {
      return Player::getPlaybackDeviceSampleRate(deviceID);
    }
    catch (...)
    {
      return 0;
    }
  }

  /// Change the playback device.
  ///
  /// [deviceID] the device ID. -1 for default OS output device.
  FFI_PLUGIN_EXPORT enum PlayerErrors changeDevice(int deviceID)
  {
    // Pins the global `player` for the whole operation, exactly as the
    // start/stop exports do. Without it a change worker can be inside
    // Player::changeDevice() while a teardown worker disposes that Player and
    // installs a replacement -- the change then runs on freed memory. The
    // window is wide on this path because device enumeration deliberately
    // happens before Player::mDeviceLifecycleOperationMutex is taken.
    //
    // The pin is a device PlayerPin, not init_deinit_mutex. Holding that mutex
    // across enumeration and device replacement made every other caller of it
    // wait for the device, among them disposeSound(), which Dart calls on the
    // UI thread. A pin only holds off teardown, which waits for it; a pin
    // refused because teardown has begun reports backendNotInited.
    //
    // Lock order. The pin is not a lock: it is taken first and held
    // throughout, and teardown waits for it while holding init_deinit_mutex
    // and loadMutex, so nothing below may take either. Below it is a partial
    // order, not a chain:
    //
    //   Player::mDeviceLifecycleOperationMutex
    //     -> Player::mInterruptionMutex -> Player::mPauseMutex
    //     -> SoLoud::gDeviceOperationMutex        (backend device call)
    //
    //   SoLoud::gDeviceOperationMutex
    //     -> Player::mInterruptionMutex -> Player::mPauseMutex
    //          (an OS interruption notification, which miniaudio can deliver
    //           inline from a backend device call)
    //
    // gDeviceOperationMutex and mInterruptionMutex are therefore both reachable
    // from the operation mutex, but never in opposite orders: neither
    // mInterruptionMutex nor mPauseMutex is ever held across a backend device
    // call. mPauseMutex is a leaf -- nothing blocking runs under it.
    //
    // The dispose exports stay off all of this. disposeSound() and
    // disposeAllSound() take Player::sounds_mutex -> SoLoud's audio mutex,
    // and post idle work through mInterruptionMutex -> mPauseMutex. None of
    // those is held across a backend device call, so a disposal never waits
    // for this one.
    const PlayerPin pin(PlayerPinKind::device);
    if (pin.get() == nullptr)
      return backendNotInited;

    SOLOUD_TEST_BARRIER(changeDeviceEntered);

    return pin.get()->changeDevice(deviceID);
  }

  /// Free the list of playback devices.
  FFI_PLUGIN_EXPORT void freeListPlaybackDevices(char **devicesName,
                                                 int **deviceId, int **isDefault,
                                                 int n_devices)
  {
    for (int i = 0; i < n_devices; i++)
    {
      if (deviceId != nullptr)
        free(deviceId[i]);
      if (isDefault != nullptr)
        free(isDefault[i]);
      if (devicesName != nullptr)
        free(devicesName[i]);
    }
  }

  /// Teardown body. The caller must hold init_deinit_mutex and loadMutex.
  ///
  /// It first waits out every pinned call (see PlayerPin): the device
  /// operations in flight, then the other pinned calls. Holding
  /// init_deinit_mutex does not exclude the device operations, so this wait
  /// is what keeps a device change from running inside a Player that teardown
  /// is destroying. While it waits for a device operation, the other pinned
  /// calls still run against the live Player; once it moves on, they are
  /// refused and return at once, and Player::dispose() below destroys every
  /// sound.
  ///
  /// [ownedClaim] is the claim this teardown is entitled to retire, or nullptr
  /// for an unscoped teardown that retires whatever claim is current. A scoped
  /// caller must not strip a claim that has moved on: doing so would leave the
  /// engine that took it initialized but unowned, and an unowned engine can
  /// never be torn down when its own FlutterEngine is destroyed.
  static void disposeLocked(const EngineLifecycleClaim *ownedClaim)
  {
    // An in-flight init may have published readiness before releasing the
    // lifecycle lock. Reassert shutdown after acquiring it.
    engine_initialized.store(false, std::memory_order_release);

    // Taken before anything is torn down, so teardown still starts only once
    // the device operation in flight has finished -- the order it had when
    // that operation held init_deinit_mutex. Held to the end: the Player must
    // not be pinned again until its replacement is installed.
    const PlayerPinExclusion pinExclusion;

    // Make every callable inert first, waiting out any invocation currently
    // executing. The gate is not retained past this point: what follows stops
    // devices, joins threads and destroys sources.
    {
      dart_callbacks::Registration registration;
      registration.retireAll();
      clearDartCallbackPointersLocked();
    }
    stopCaptureThreads();
    {
      // The capture's header belongs to this engine session.
      std::lock_guard<std::mutex> mixerGuard(mixer_lifecycle_mutex);
      MixerOutput::instance().clearWavHeader();
    }

    // Nothing is left for a FlutterEngine to own. A detach arriving after this
    // finds no claim and correctly declines to tear anything down; the next
    // prepareEngineInit() takes a fresh claim.
    if (ownedClaim == nullptr)
      releaseEngineLifecycleClaim();
    else
      releaseEngineLifecycleClaimIf(*ownedClaim);

    if (player.get() == nullptr)
      return;

    clearPlayerDartCallbackRegistrationsLocked();
    // Deliberately NOT disposeAllSound(): that is a runtime operation which
    // honours the configured idle policy, so with an indefinite keep-alive it
    // ends by queueing a device *start*. Running it here would have teardown
    // ask the scheduler to start the device microseconds before joining that
    // same scheduler -- an entirely pointless ma_device_start() that deinit()
    // then has to wait out, on exactly the backends where starting is slow.
    // Player::dispose() destroys the sounds itself, as the sole owner of native
    // sound destruction during teardown.
    {
      // pinExclusion has waited out the pinned calls (e.g. a feeder isolate
      // pushing into a realtime stream) and keeps new ones out while the
      // engine is deinitialized and the Player destroyed.
      player.get()->dispose();
#ifdef SOLOUD_ENABLE_VST3
      // The device is stopped: no mix can be using a plugin, so no barrier.
      SoLoud::Vst3HostManager::instance().setParameterEditCallback(nullptr);
      SoLoud::Vst3HostManager::instance().unloadAll();
#endif
      player.reset();
      player = std::make_unique<Player>();
    }
    // Bump the engine session counter only now that the old engine is fully
    // torn down: voiceEnded events posted while it was stopping its voices
    // keep the old generation, and the Dart side (which reads the counter
    // after the next successful initEngine) can drop them as stale.
    engineGeneration.fetch_add(1, std::memory_order_acq_rel);
  }

  /// Must be called when there is no more need of the player or when closing
  /// the app.
  ///
  /// Ownership-unaware: it retires whatever claim is current, which is right
  /// for a deliberate Dart deinit. The FlutterEngine-scoped teardown below is
  /// what a *destroyed* engine uses.
  FFI_PLUGIN_EXPORT void dispose()
  {
    {
      std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
      requestShutdownLocked();
    }
    engine_initialized.store(false, std::memory_order_release);
    std::lock_guard<std::mutex> guard(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);

    disposeLocked(nullptr);
  }

  /// Claim the native engine for a FlutterEngine ahead of initializing it.
  ///
  /// [owner_engine_id] is the FlutterEngine that will own the engine this
  /// initialization creates, or -1 on platforms with no engine-lifecycle hooks.
  ///
  /// Called synchronously by Dart *before* it dispatches the initialization
  /// worker. Ownership must not wait for callback registration: initEngine()
  /// opens the audio device and can take seconds on Android, and Dart registers
  /// callbacks only after it returns. An engine destroyed during that window
  /// still has to be able to tear down what it just built.
  FFI_PLUGIN_EXPORT void prepareEngineInit(int64_t owner_engine_id)
  {
#if defined(__ANDROID__)
    // Before the claim, and outside the lifecycle mutex, so the plugin can
    // find the library loaded by the time there is a claim to tear down.
    publishLoadedMarkerIfMissing();
#endif
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
    // Lowered under the same mutex that publishes the claim, so a teardown for
    // the previous engine cannot raise it again after this point. See
    // tryBeginEngineTeardown().
    engine_shutdown_requested.store(false, std::memory_order_release);
    engine_initialized.store(false, std::memory_order_release);
    nativeInitOwnerEngineId = owner_engine_id;
    // Invalidate any teardown queued by a previous engine's detach so it cannot
    // dispose the engine this initialization is about to create.
    ++engineInitGeneration;
  }

  FFI_PLUGIN_EXPORT void requestEngineShutdown()
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
    requestShutdownLocked();
  }

  /// The epoch a prepare request must quote to be accepted.
  ///
  /// Read it synchronously, before starting a claim that cannot complete
  /// synchronously; pass it to prepareEngineInitForRequest() when the claim
  /// finally happens. Anything that requests a shutdown in between moves the
  /// epoch and the claim is refused.
  FFI_PLUGIN_EXPORT uint64_t currentEngineShutdownEpoch()
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);
    return engineShutdownEpoch;
  }

  /// prepareEngineInit() for a claim that was decided earlier than it is taken.
  ///
  /// Returns false, changing nothing, when a shutdown has been requested since
  /// [shutdown_epoch] was read — the initialization that asked for this claim
  /// has been superseded, and letting it land would lower the shutdown flag and
  /// leave an ownership claim behind a teardown that already won.
  ///
  /// This is not a second way to claim the engine: it is the same claim, taken
  /// under the condition that nothing has cancelled it. A caller that can claim
  /// synchronously has no such window and should keep using prepareEngineInit().
  FFI_PLUGIN_EXPORT bool prepareEngineInitForRequest(int64_t owner_engine_id,
                                                     uint64_t shutdown_epoch)
  {
    std::lock_guard<std::mutex> guard(engine_lifecycle_mutex);

    if (engineShutdownEpoch != shutdown_epoch)
      return false;

    engine_shutdown_requested.store(false, std::memory_order_release);
    engine_initialized.store(false, std::memory_order_release);
    nativeInitOwnerEngineId = owner_engine_id;
    ++engineInitGeneration;
    return true;
  }

  /// Tear the engine down because its owning FlutterEngine is being destroyed
  /// while the process keeps running (the audio_service / add-to-app case).
  ///
  /// Without this the native engine stays initialized with a live output device
  /// and a running scheduler after the last Dart code that could drive it is
  /// gone. Returns false unless [engine_id] still owns the native engine.
  ///
  /// Ownership here is the *lifecycle* claim taken by prepareEngineInit(), not
  /// dartCallbackOwnerEngineId. Gating on callback ownership would be wrong in
  /// both directions: it is unset for the whole of an initialization — so an
  /// engine destroyed after initEngine() opened the device but before Dart
  /// registered callbacks could not tear down what it had just built — and it
  /// still names the *previous* engine once a replacement has called
  /// prepareEngineInit(), so a detaching engine would be accepted and would
  /// then capture the replacement's already-bumped generation and dispose a
  /// live engine. The generation cannot rescue either case: it is bumped when
  /// an initialization starts, which is before this teardown reads it.
  ///
  /// The blocking teardown is handed to a detached worker: this is invoked from
  /// the Android platform thread, which must never wait on a device operation.
  FFI_PLUGIN_EXPORT bool requestEngineTeardownForEngine(int64_t engine_id)
  {
    if (engine_id == kNoEngineId)
      return false;

    // Retire this engine's callables first, whatever the lifecycle decision
    // below turns out to be, and gated on callback ownership rather than the
    // lifecycle claim. The isolate that created them is going away and invoking
    // one afterwards is undefined behaviour, so this must not be conditional on
    // also being allowed to dispose the engine.
    //
    // An engine can legitimately own the callables without owning the lifecycle
    // claim — its initialization worker can win init_deinit_mutex after a later
    // engine has already claimed — and gating the clear on the claim would
    // leave that engine's callables live after its isolate died.
    clearDartCallbackRegistrationsForEngine(engine_id);

    // A different engine has claimed the native engine, so it is live and owns
    // its own teardown. An unclaimed engine means Dart already deinited
    // cleanly, leaving nothing to dispose.
    EngineLifecycleClaim claim;
    if (!tryBeginEngineTeardown(engine_id, &claim))
      return false;

    try
    {
      std::thread([claim]()
                  {
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
        // Published when the worker is completely finished -- after
        // disposeLocked() has reset the Player and the backend is down.
        // `engine_initialized` goes false at the *start* of teardown, so it is
        // not the same state and a test that waits on it is not synchronized
        // with this worker at all.
        struct CompletionSignal
        {
          ~CompletionSignal()
          {
            engine_teardown_completed.fetch_add(1, std::memory_order_acq_rel);
          }
        } completionSignal;
#endif

        std::lock_guard<std::mutex> guard(init_deinit_mutex);
        std::lock_guard<std::mutex> guard_load(loadMutex);

        // A replacement engine claimed the native engine while this worker was
        // waiting for the mutex. Its engine is live and must not be torn down.
        if (!engineLifecycleClaimIsCurrent(claim))
          return;

        disposeLocked(&claim); })
          .detach();
    }
    catch (...)
    {
      // Thread creation failed. The bridges are already inert, and the next
      // init() still recovers by deiniting the stale engine itself.
      return false;
    }

    return true;
  }

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
  /// Test-only entry points, compiled out of every shipping build. See
  /// `test/common/engine_lifecycle_test.cpp`.
  ///
  /// The interleavings that matter on this path are between a lifecycle hook
  /// running on the platform thread and native work that already holds
  /// init_deinit_mutex. That mutex is internal and no exported call holds it
  /// for a controllable length of time, so without a hook a test can only hope
  /// the scheduler puts the teardown inside that window.

  /// Peak number of deferred idle-timeout workers alive at once. The
  /// coalescing is only meaningful if this stays at 1 no matter how many times
  /// the setter is called while init_deinit_mutex is held.
  FFI_PLUGIN_EXPORT int soloudTestIdleTimeoutWorkerPeak()
  {
    return idle_timeout_worker_peak.load(std::memory_order_acquire);
  }

  FFI_PLUGIN_EXPORT void soloudTestResetIdleTimeoutWorkerPeak()
  {
    idle_timeout_worker_peak.store(0, std::memory_order_release);
  }

  /// The policy the current Player is actually running with, as opposed to the
  /// process-global publication.
  FFI_PLUGIN_EXPORT int64_t soloudTestAppliedIdleTimeoutMs()
  {
    std::lock_guard<std::mutex> guard(init_deinit_mutex);
    if (player.get() == nullptr)
      return 0;
    return player.get()->currentAudioDeviceIdleTimeoutMs();
  }

  /// Set or clear the *engine-level* state callback -- the pointer
  /// SoLoud::notifyStateChanged() dispatches through, which the miniaudio
  /// notification threads read. Deliberately without init_deinit_mutex,
  /// because that is exactly how teardown clears it relative to a notification
  /// already in flight.
  FFI_PLUGIN_EXPORT void soloudTestSetEngineStateCallback(unsigned int enable)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return;
    pin.get()->setStateChangedCallback(enable != 0 ? stateChangedCallback
                                                      : nullptr);
  }

  /// How many FlutterEngine-owned teardown workers have run to completion.
  /// Distinct from isInited(): that goes false when teardown *starts*.
  FFI_PLUGIN_EXPORT int soloudTestEngineTeardownCompletedCount()
  {
    return engine_teardown_completed.load(std::memory_order_acquire);
  }

  FFI_PLUGIN_EXPORT void soloudTestLockInitDeinit()
  {
    init_deinit_mutex.lock();
  }

  FFI_PLUGIN_EXPORT void soloudTestUnlockInitDeinit()
  {
    init_deinit_mutex.unlock();
  }

  /// Dispatch through the native state-changed bridge, which is what a real
  /// engine event does. Used to prove a retired callable is never invoked.
  FFI_PLUGIN_EXPORT void soloudTestInvokeStateChanged(unsigned int state)
  {
    stateChangedCallback(state);
  }

  /// Dispatch through a real BufferStream/PullBufferStream, the way the audio
  /// thread does. These are the callables a retirement cannot reach directly,
  /// so this is what proves the generation gate covers them.
  ///
  /// Returns false when [hash] names no buffer-backed sound.
  ///
  /// loadMutex keeps teardown off the Player, but no longer keeps
  /// disposeSound() off the sound: a test must not dispose [hash] concurrently.
  FFI_PLUGIN_EXPORT bool soloudTestInvokeStreamCallbacks(unsigned int hash)
  {
    std::lock_guard<std::mutex> guard_load(loadMutex);
    if (player.get() == nullptr)
      return false;

    ActiveSound *sound = player.get()->findByHash(hash);
    if (sound == nullptr || sound->sound == nullptr)
      return false;

    AudioMetadata metadata;
    if (sound->soundType == SoundType::TYPE_PULL_BUFFER_STREAM)
    {
      auto *stream =
          static_cast<SoLoud::PullBufferStream *>(sound->sound.get());
      stream->callOnMoreDataIsNeededCallback(0);
      stream->callOnBufferingCallback(true, 0, 0.0);
      stream->callOnMetadataCallback(metadata);
      stream->callOnAudioDurationCallback(1.0);
      return true;
    }

    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
    {
      auto *stream = static_cast<SoLoud::BufferStream *>(sound->sound.get());
      stream->callOnBufferingCallback(true, 0, 0.0);
      stream->callOnMetadataCallback(metadata);
      return true;
    }

    return false;
  }

  /// Park an initialization inside initEngine(), just after the audio device
  /// has been opened. That is the window a real Android device-open occupies
  /// for seconds, and the one a FlutterEngine can be destroyed in.
  std::mutex test_init_barrier_mutex;
  std::condition_variable test_init_barrier_cv;
  bool test_init_barrier_armed = false;
  bool test_init_barrier_reached = false;

  static void soloudTestInitBarrier()
  {
    std::unique_lock<std::mutex> lock(test_init_barrier_mutex);
    if (!test_init_barrier_armed)
      return;

    test_init_barrier_reached = true;
    test_init_barrier_cv.notify_all();
    test_init_barrier_cv.wait(lock, [] { return !test_init_barrier_armed; });
  }

  FFI_PLUGIN_EXPORT void soloudTestArmInitBarrier()
  {
    std::lock_guard<std::mutex> guard(test_init_barrier_mutex);
    test_init_barrier_armed = true;
    test_init_barrier_reached = false;
  }

  FFI_PLUGIN_EXPORT void soloudTestWaitInitBarrierReached()
  {
    std::unique_lock<std::mutex> lock(test_init_barrier_mutex);
    test_init_barrier_cv.wait(lock, [] { return test_init_barrier_reached; });
  }

  FFI_PLUGIN_EXPORT void soloudTestReleaseInitBarrier()
  {
    {
      std::lock_guard<std::mutex> guard(test_init_barrier_mutex);
      test_init_barrier_armed = false;
    }
    test_init_barrier_cv.notify_all();
  }

  /// How many sounds the current Player holds.
  FFI_PLUGIN_EXPORT int soloudTestSoundCount()
  {
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);
    return player.get() == nullptr ? 0 : player.get()->getSoundsCount();
  }

  /// How many voices the current Player's handle index maps to a sound.
  FFI_PLUGIN_EXPORT int soloudTestSoundHandleCount()
  {
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);
    return player.get() == nullptr ? 0
                                   : player.get()->getSoundByHandleCount();
  }

  /// Drive the exact function MixerOutput holds on its notification thread.
  FFI_PLUGIN_EXPORT void soloudTestInvokeMixerOutput()
  {
    unsigned char scratch[4] = {0, 0, 0, 0};
    uint8_t *token = MixerOutput::copyPacket(
        scratch, sizeof(scratch), MixerOutput::instance().captureId());
    dispatchMixerOutputToDart(token, sizeof(scratch));
  }

  /// True while a Dart callable registered at the current generation may run.
  /// Lets a test observe the gate itself, not only its effect on one callable.
  FFI_PLUGIN_EXPORT int soloudTestCallbacksAreLive()
  {
    const uint64_t generation = dart_callbacks::currentGeneration();
    const dart_callbacks::InvocationPass pass;
    return pass.isLive(generation) ? 1 : 0;
  }

  /// Whether the Player itself is initialized, as opposed to the
  /// `engine_initialized` flag that prepareEngineInit() also lowers. This is
  /// what answers "did that teardown actually dispose the native engine?".
  FFI_PLUGIN_EXPORT int soloudTestPlayerIsInited()
  {
    std::lock_guard<std::mutex> guard(init_deinit_mutex);
    return (player.get() != nullptr && player.get()->isInited()) ? 1 : 0;
  }

  /// Which pins teardown is refusing right now (see PlayerPin): bit 0 device
  /// pins, bit 1 operation pins. Lets a test tell that a teardown has reached
  /// its drain without sleeping and hoping.
  FFI_PLUGIN_EXPORT int soloudTestRefusedPlayerPins()
  {
    std::lock_guard<std::mutex> guard(player_pin_mutex);
    return (player_device_pins_refused ? 1 : 0) |
           (player_operation_pins_refused ? 2 : 0);
  }

  /// Whether [hash] is loaded in the current Player. Reached through an
  /// operation pin, as disposeSound() reaches it, so it never waits for
  /// init_deinit_mutex. -1 when teardown refused the pin.
  FFI_PLUGIN_EXPORT int soloudTestSoundIsLoaded(unsigned int hash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return -1;
    return pin.get()->findByHash(hash) != nullptr ? 1 : 0;
  }

  /// Whether [handle] is a live voice in the current Player, reached like
  /// soloudTestSoundIsLoaded(). -1 when teardown refused the pin.
  FFI_PLUGIN_EXPORT int soloudTestVoiceIsValid(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return -1;
    return (pin.get()->isInited() && pin.get()->isValidHandle(handle)) ? 1 : 0;
  }

  /// The filters of voice [handle] in the current Player, slot by slot: in
  /// [paramCounts] (FILTERS_PER_STREAM entries) the parameter count of the
  /// live instance in each slot, 0 for an empty slot. Returns how many slots
  /// hold one, or -1 when [handle] is no voice or teardown refused the pin.
  FFI_PLUGIN_EXPORT int soloudTestVoiceFilters(unsigned int handle,
                                               int *paramCounts)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || paramCounts == nullptr)
      return -1;
    SoLoud::Soloud &soloud = pin.get()->soloud;
    int count = -1;
    soloud.lockAudioMutex_internal();
    const int voice = soloud.getVoiceFromHandle_internal(handle);
    if (voice >= 0 && soloud.mVoice[voice] != nullptr)
    {
      count = 0;
      for (int i = 0; i < FILTERS_PER_STREAM; i++)
      {
        const SoLoud::FilterInstance *filter = soloud.mVoice[voice]->mFilter[i];
        paramCounts[i] = filter != nullptr ? static_cast<int>(filter->mNumParams) : 0;
        if (filter != nullptr)
          ++count;
      }
    }
    soloud.unlockAudioMutex_internal();
    return count;
  }

  /// Where the instance in [slot] of voice [handle]'s filters fades to
  /// (FilterInstance::mFadeTarget: 1 heard, 0 not), in the current Player.
  /// -1 when there is no such instance or teardown refused the pin.
  FFI_PLUGIN_EXPORT float soloudTestVoiceFilterFadeTarget(unsigned int handle,
                                                          int slot)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || slot < 0 || slot >= FILTERS_PER_STREAM)
      return -1;
    SoLoud::Soloud &soloud = pin.get()->soloud;
    float target = -1;
    soloud.lockAudioMutex_internal();
    const int voice = soloud.getVoiceFromHandle_internal(handle);
    if (voice >= 0 && soloud.mVoice[voice] != nullptr &&
        soloud.mVoice[voice]->mFilter[slot] != nullptr)
      target = soloud.mVoice[voice]->mFilter[slot]->mFadeTarget;
    soloud.unlockAudioMutex_internal();
    return target;
  }
#endif

#if defined(__ANDROID__)
  /// Whether the loaded marker is in place. Set once, by whichever attempt
  /// publishes it, and never cleared: the page is never unmapped.
  ///
  /// Constant-initialized, like loadedMarkerMutex, so both are valid when the
  /// constructor below runs, whatever order dlopen() runs this library's
  /// initializers in.
  static std::atomic<bool> loadedMarkerPublished{false};

  /// Serializes publishing attempts, so that two racing retries never map two
  /// markers.
  static std::mutex loadedMarkerMutex;

  /// Maps one PROT_NONE page and names it. Returns false, leaving nothing
  /// mapped, when either step fails: mmap() with ENOMEM or at
  /// vm.max_map_count, prctl() when the kernel cannot allocate the name or
  /// split the mapping it merged the page into.
  ///
  /// The name is a string literal because older Android kernels keep a
  /// pointer to it rather than a copy.
  static bool mapLoadedMarker()
  {
    const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
    void *marker = mmap(nullptr, page, PROT_NONE,
                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (marker == MAP_FAILED)
      return false;
    if (prctl(PR_SET_VMA, PR_SET_VMA_ANON_NAME, marker, page,
              "flutter_soloud_plugin") != 0)
    {
      munmap(marker, page);
      return false;
    }
    return true;
  }

  /// Publishes the loaded marker unless it is already in place. Thread-safe,
  /// and one atomic load once the marker exists.
  ///
  /// The constructor below is the first attempt. When it fails the library
  /// stays loaded, unmarked, and Java's probe reads it as absent, so
  /// prepareEngineInit() and setDartEventCallback() -- the two calls that
  /// create state an engine teardown has to undo -- try again before they
  /// create it. That covers a Dart isolate that cannot tell the plugin it uses
  /// the library (one with no Flutter messaging); every other isolate has
  /// already told it, and the plugin no longer consults the marker. A retry
  /// that fails too costs a syscall or two, and is retried by the next call.
  static void publishLoadedMarkerIfMissing()
  {
    if (loadedMarkerPublished.load(std::memory_order_acquire))
      return;
    std::lock_guard<std::mutex> guard(loadedMarkerMutex);
    if (loadedMarkerPublished.load(std::memory_order_relaxed))
      return;
    if (mapLoadedMarker())
      loadedMarkerPublished.store(true, std::memory_order_release);
  }

  /// Leaves a marker FlutterSoloudPlugin can find in /proc/self/maps, so Java
  /// can tell this library is already loaded without loading it. The name
  /// must match ProcessMapsProbe.MARKER_NAME.
  ///
  /// This runs inside dlopen() -- whether Dart's first @Native call or
  /// System.loadLibrary caused it -- before any exported function can run, so
  /// when it succeeds the marker is in place before Dart can create native
  /// state that an engine teardown would have to undo. When it fails it is
  /// retried at the points where Dart creates that state; see
  /// publishLoadedMarkerIfMissing().
  ///
  /// A named mapping, not an environment variable: setenv() here would race
  /// every other thread's getenv()/setenv(), since bionic's environment has no
  /// lock and this runs on whichever Dart thread first calls in. The kernel
  /// serializes the name against readers of /proc/self/maps.
  ///
  /// One PROT_NONE page: address space only, never touched and never unmapped.
  /// A marker that outlived the library would only cost the plugin a load,
  /// never a skipped teardown.
  __attribute__((constructor)) static void publishLoadedMarker()
  {
    publishLoadedMarkerIfMissing();
  }

  /// JNI entry points for FlutterSoloudPlugin. The names must match
  /// `flutter.soloud.flutter_soloud.FlutterSoloudPlugin` exactly (an underscore
  /// in a package or class name is escaped as `_1`); verify them with
  /// `javac -h` rather than by eye.
  JNIEXPORT jboolean JNICALL
  Java_flutter_soloud_flutter_1soloud_FlutterSoloudPlugin_nativeClearDartCallbackRegistrationsForEngine(
      JNIEnv *, jclass, jlong engine_id)
  {
    return clearDartCallbackRegistrationsForEngine(
               static_cast<int64_t>(engine_id))
               ? JNI_TRUE
               : JNI_FALSE;
  }

  JNIEXPORT jboolean JNICALL
  Java_flutter_soloud_flutter_1soloud_FlutterSoloudPlugin_nativeRequestEngineTeardownForEngine(
      JNIEnv *, jclass, jlong engine_id)
  {
    return requestEngineTeardownForEngine(static_cast<int64_t>(engine_id))
               ? JNI_TRUE
               : JNI_FALSE;
  }
#endif

  FFI_PLUGIN_EXPORT int isInited()
  {
    return engine_initialized.load(std::memory_order_acquire) ? 1 : 0;
  }

  /// What a sound load needs from the engine, captured by [beginSoundLoad].
  struct SoundLoadTicket
  {
    unsigned int generation = 0;
    uint64_t callbackGeneration = dart_callbacks::kNoGeneration;
    unsigned int sampleRate = 0;
    unsigned int channels = 0;
  };

  /// First half of a sound load: confirm the engine is up and capture what
  /// the decode needs from it.
  ///
  /// Loads take the lifecycle locks only around this and [finishSoundLoad],
  /// never across the decode between them. A decode can take seconds — M4A/MP4,
  /// AAC, AC-3, E-AC-3 and Ogg Opus/FLAC are decoded in full even for
  /// LoadMode.disk — and every lifecycle call, including the disposeSound()
  /// Dart makes synchronously on the UI thread, would otherwise wait for it
  /// (an ANR on Android).
  static bool beginSoundLoad(SoundLoadTicket &ticket)
  {
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);
    Player *p = player.get();
    if (p == nullptr || !p->isInited())
      return false;
    ticket.generation = engineGeneration.load(std::memory_order_acquire);
    ticket.sampleRate = p->mSampleRate;
    ticket.channels = p->mChannels;
    {
      // globalCallbackGeneration is published under the gate.
      const dart_callbacks::InvocationPass pass;
      ticket.callbackGeneration = globalCallbackGeneration;
    }
    return true;
  }

  /// Second half of a sound load: hand [pending] to the player, unless the
  /// engine it was decoded for was torn down meanwhile. [pending] binds to no
  /// Player, so it can be dropped safely in that case.
  static PlayerErrors finishSoundLoad(const SoundLoadTicket &ticket,
                                      Player::PendingSound pending,
                                      unsigned int &hash)
  {
    hash = 0;
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);
    if (player.get() == nullptr || !player.get()->isInited() ||
        engineGeneration.load(std::memory_order_acquire) != ticket.generation)
      return backendNotInited;
    return player.get()->registerSound(std::move(pending), hash);
  }

  /// Load a new sound to be played once or multiple times later.
  ///
  /// After loading the file, the [fileLoadedCallback] will call the
  /// Dart function defined with [setDartEventCallback] which gives back
  /// the error and the new hash.
  ///
  /// [completeFileName] the complete file path.
  /// [loadIntoMem] if true Soloud::wav will be used which loads
  /// all audio data into memory. This will be useful when
  /// the audio is short, ie for game sounds, mainly used to prevent
  /// gaps or lags when starting a sound (less CPU, more memory allocated).
  /// If false, Soloud::wavStream will be used and the audio data is loaded
  /// from the given file when needed (more CPU, less memory allocated).
  /// See the [seek] note problem when using [loadIntoMem] = false
  /// [hash] return the hash of the sound
  /// Returns [PlayerErrors.noError] if success
  FFI_PLUGIN_EXPORT void loadFile(
      char *completeFileName,
      bool loadIntoMem,
      uint64_t counter)
  {
    SoundLoadTicket ticket;
    if (!beginSoundLoad(ticket))
    {
      printf("WARNING (from SoLoud C++ binding code): the player has "
             "not yet been initialized. This is likely a bug in flutter_soloud. "
             "Please report the bug.\n");
      return;
    }
    char noName[] = "";
    unsigned int hash = 0;
    if (completeFileName == nullptr)
    {
      fileLoadedCallback(invalidParameter, noName, &hash, counter,
                         ticket.callbackGeneration);
      return;
    }

    const PlayerErrors error = noThrow([&]
                                       { return finishSoundLoad(
                                             ticket,
                                             Player::decodeFile(completeFileName, loadIntoMem,
                                                                ticket.sampleRate,
                                                                ticket.channels),
                                             hash); });
    fileLoadedCallback(error, completeFileName, (unsigned int *)&hash, counter,
                       ticket.callbackGeneration);
  }

  /// Load a new sound stored into [buffer] to be played once or multiple times
  /// later. Mainly used on web because the browsers are not allowed to read files
  /// directly.
  ///
  /// [uniqueName] the unique name of the sound. Used only to have the [hash].
  /// [buffer] the audio data. These contains the audio file bytes.
  /// [length] the length of [buffer].
  /// [loadIntoMem] if true Soloud::wav will be used which loads
  /// all audio data into memory. This will be useful when
  /// the audio is short, ie for game sounds, mainly used to prevent
  /// gaps or lags when starting a sound (less CPU, more memory allocated).
  /// If false, Soloud::wavStream will be used and the audio data is loaded
  /// from the given file when needed (more CPU, less memory allocated).
  /// See the [seek] note problem when using [loadIntoMem] = false
  /// [hash] return the hash of the sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors loadMem(char *uniqueName,
                                              unsigned char *buffer, int length,
                                              int loadIntoMem,
                                              unsigned int *hash)
  {
    if (hash != nullptr)
      *hash = 0;
    SoundLoadTicket ticket;
    // this check is already been done in Dart
    if (!beginSoundLoad(ticket))
      return backendNotInited;
    if (hash == nullptr || uniqueName == nullptr)
      return nullPointer;
    return noThrow([&]
                   { return finishSoundLoad(
                         ticket,
                         Player::decodeMem(uniqueName, buffer, length,
                                           loadIntoMem != 0, ticket.sampleRate,
                                           ticket.channels),
                         *hash); });
  }

  /// Load 2 audios, convert to mono if needed, and join them into a single stereo AudioSource.
  /// [hash] return the hash of the sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors joinTwoSources(char *uniqueName,
                                                     unsigned char *mem1,
                                                     unsigned char *mem2,
                                                     int length1,
                                                     int length2,
                                                     unsigned int *hash)
  {
    if (hash != nullptr)
      *hash = 0;
    SoundLoadTicket ticket;
    if (!beginSoundLoad(ticket))
      return backendNotInited;
    if (hash == nullptr || uniqueName == nullptr)
      return nullPointer;
    return noThrow([&]
                   { return finishSoundLoad(
                         ticket,
                         Player::decodeJoinedSources(uniqueName, mem1, mem2,
                                                     length1, length2,
                                                     ticket.sampleRate),
                         *hash); });
  }

  /// Set up an audio stream.
  ///
  /// [maxBufferSize] the max buffer size in **bytes**. When adding audio data
  /// using [addAudioDataStream] and this values is reached, the stream will
  /// be considered ended (likewise we called [setDataIsEnded]). This means that
  /// when playing it, it will stop at that point (if loop is not set).
  ///
  /// **Note:** this parameter doesn't allocate any memory, but it just limits
  /// the amount of data that can be added.
  ///
  /// [bufferingTimeNeeds] the buffering time needed in seconds. If a handle
  /// reaches the current buffer length, it will start to buffer pausing it and
  /// waiting until the buffer will have enough data to cover this time.
  ///
  /// [sampleRate] the sample rate. Usually is 22050 or 44100 (CD quality).
  /// When using [format] as `opus`, the sample rate can be 48000, 24000,
  /// 16000, 12000 or 8000. Whatever the sample rate of the incoming data is,
  /// it will be resampled to this value. So, if you are adding Opus data at
  /// 48 KHz, and you set this to 24000, the data will be resampled to 24 KHz.
  ///
  /// [channels] choose the number of channels. The `opus` format
  /// supports only mono and stereo.
  ///
  /// [format] choose from `f32le`, `s8`, `s16le`, `s32le` and
  /// `opus`. The last one is a special format that uses the Opus codec with
  /// Ogg container. It supports only 48, 24, 16, 12 and 8 KHz sample rates
  /// and mono and stereo.
  ///
  /// [onBufferingCallback] a callback that is called when starting to buffer
  /// (isBuffering = true) and when the buffering is done (isBuffering = false).
  /// The callback is called with the `handle` which triggered the event and
  /// the `time` in seconds.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  setBufferStream(unsigned int *hash, unsigned long maxBufferSize,
                  int bufferingType, double bufferingTimeNeeds,
                  unsigned int sampleRate, unsigned int channels, int format,
                  dartOnBufferingCallback_t onBufferingCallback,
                  dartOnMetadataCallback_t onMetadataCallback)
  {
    if (hash != nullptr)
      *hash = 0;
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);
    if (player.get() == nullptr || !player.get()->isInited())
      return backendNotInited;
    if (hash == nullptr)
      return nullPointer;
    // The enums travel as plain integers. Every format needs a frame size
    // (the buffer is cut to whole frames), so 0 channels would divide by 0.
    if (maxBufferSize == 0 ||
        (bufferingType != BufferingType::PRESERVED &&
         bufferingType != BufferingType::RELEASED) ||
        !(bufferingTimeNeeds >= 0 && std::isfinite(bufferingTimeNeeds)) ||
        format < BufferType::PCM_F32LE || format > BufferType::AUTO ||
        sampleRate == 0 || channels == 0 || channels > MAX_CHANNELS)
      return invalidParameter;
    unsigned int bytesPerSample = 4; // Default to 4 bytes for PCM_F32LE
    switch (format)
    {
    case BufferType::AUTO:
    case BufferType::PCM_F32LE:
      bytesPerSample = 4;
      break;
    case BufferType::PCM_S8:
      bytesPerSample = 1;
      break;
    case BufferType::PCM_S16LE:
      bytesPerSample = 2;
      break;
    case BufferType::PCM_S32LE:
      bytesPerSample = 4;
      break;
    default:
      bytesPerSample = 4;
      break;
    }
    PCMformat dataType = {sampleRate, channels, bytesPerSample,
                          (BufferType)format};
    return noThrow([&]
                   { return player.get()->setBufferStream(
                         *hash, maxBufferSize, (BufferingType)bufferingType,
                         bufferingTimeNeeds, dataType, onBufferingCallback,
                         onMetadataCallback); });
  }

  // Resets the buffer of the data stream.
  // [hash] the hash of the stream sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors resetBufferStream(unsigned int hash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    return noThrow([&]
                   { return pin.get()->resetBufferStream(hash); });
  }

  /// Get the time consumed by the stream of a type `BufferingType.RELEASED`with
  /// hash [hash].
  FFI_PLUGIN_EXPORT enum PlayerErrors getStreamTimeConsumed(unsigned int hash,
                                                            float *timeConsumed)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;

    return pin.get()->getStreamTimeConsumed(hash, timeConsumed);
  }

  /// Set the icy metadata integer value. Must be set once before calling
  /// the first time [addAudioDataStream] to be able to get MP3 metadata
  /// of a stream.
  ///
  /// **Note:** this function is only for MP3 streams. It must
  /// be called before calling [addAudioDataStream] to be able to get MP3
  /// metadata of a stream. It will set the `icy-metaint` value of the
  /// MP3 stream to retrieve the metadata from the stream.
  /// When adding data, for example from an online stream, the request
  /// must contain the `icy-metaint` header:
  /// ```dart
  ///   http.StreamedResponse? currentStream;
  ///   client = http.Client();
  ///   final request = http.Request('GET', Uri.parse(url));
  ///   request.headers.addAll({'Icy-MetaData': '1'});
  /// ```
  /// When the first chunk of data has been received, the `icy-metaint`
  /// value can be read as follows:
  /// ```dart
  /// bool mp3IcyMetaIntSent = false;
  /// currentStream!.stream.listen(
  ///   (data) {
  ///     if (!mp3IcyMetaIntSent) {
  ///         mp3IcyMetaIntSent = true;
  ///         // set it when receiving the first audio chunk
  ///         SoLoud.instance.setMp3BufferIcyMetaInt(
  ///             sound,
  ///             int.parse(currentStream!.headers['icy-metaint'] ?? '0'),
  ///         );
  ///     }
  ///     ...
  ///   ```
  ///
  /// [hash] the hash of the stream sound.
  /// [icyMetaInt] the icy metadata integer value. There is no default:
  /// nothing is stripped until it is set (16000 is a common value).
  FFI_PLUGIN_EXPORT enum PlayerErrors setBufferIcyMetaInt(unsigned int hash,
                                                          int icyMetaInt)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (icyMetaInt < 0)
      icyMetaInt = 0;
    return noThrow([&]
                   { return pin.get()->setBufferIcyMetaInt(hash, icyMetaInt); });
  }

  /// [audioSizeBytes] the total size in **bytes** of the original encoded or
  /// PCM stream. This is used to compute the total audio duration and to
  /// request the tail chunk for formats where the duration is not in the
  /// header (Ogg Vorbis/Opus).
  ///
  /// [onBufferingCallback] a callback that is called when starting to buffer
  /// and when the buffering is done.
  ///
  /// [onMetadataCallback] a callback that is called when metadata is detected.
  ///
  /// [onMoreDataIsNeededCallback] a callback that is called when the engine
  /// needs more encoded audio data. The parameter is the byte offset in the
  /// original encoded stream.
  ///
  /// [onAudioDurationCallback] a callback that is called once the total audio
  /// duration has been determined.
  FFI_PLUGIN_EXPORT enum PlayerErrors setPullBufferStream(
      unsigned int *hash, unsigned int bufferSizeBytes,
      double bufferTriggerPosition, unsigned int sampleRate,
      unsigned int channels, int format, uint64_t audioSizeBytes,
      dartOnBufferingCallback_t onBufferingCallback,
      dartOnMetadataCallback_t onMetadataCallback,
      dartOnMoreDataIsNeededCallback_t onMoreDataIsNeededCallback,
      dartOnAudioDurationCallback_t onAudioDurationCallback)
  {
    if (hash != nullptr)
      *hash = 0;
    std::lock_guard<std::mutex> guard_init(init_deinit_mutex);
    std::lock_guard<std::mutex> guard_load(loadMutex);
    if (player.get() == nullptr || !player.get()->isInited())
      return backendNotInited;
    if (hash == nullptr)
      return nullPointer;
    // The format travels as a plain integer.
    if (format < BufferType::PCM_F32LE || format > BufferType::AUTO ||
        channels > MAX_CHANNELS)
      return invalidParameter;
    return noThrow([&]
                   { return player.get()->setPullBufferStream(
                         *hash, bufferSizeBytes, bufferTriggerPosition,
                         sampleRate, channels, (BufferType)format,
                         audioSizeBytes, onBufferingCallback,
                         onMetadataCallback, onMoreDataIsNeededCallback,
                         onAudioDurationCallback); });
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors resetPullBufferStream(unsigned int hash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    return noThrow([&]
                   { return pin.get()->resetPullBufferStream(hash); });
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  addPullBufferDataStream(unsigned int hash, const unsigned char *data,
                          unsigned int aDataLen, uint64_t offset)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (data == nullptr && aDataLen > 0)
      return nullPointer;
    return noThrow([&]
                   { return pin.get()->addPullBufferDataStream(
                         hash, data, aDataLen, offset); });
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  getPullBufferTimeRange(unsigned int hash, double *startTime, double *endTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    return pin.get()->getPullBufferTimeRange(hash, startTime, endTime);
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  addAudioDataStream(unsigned int hash, const unsigned char *data,
                     unsigned int aDataLen)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (data == nullptr && aDataLen > 0)
      return nullPointer;
    return noThrow([&]
                   { return pin.get()->addAudioDataStream(hash, data,
                                                             aDataLen); });
  }

  // Set the end of the data stream.
  // [hash] the hash of the stream sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors setDataIsEnded(unsigned int hash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    return noThrow([&]
                   { return pin.get()->setDataIsEnded(hash); });
  }

#ifdef __EMSCRIPTEN__
  /// The browser's decoder of the stream [hash] has audio to give, or has
  /// given all of it. Called from JS, on the main thread, in a task of its
  /// own: by the decoder (see WebAACImpl in aac_stream_decoder_web.cpp), and
  /// by the timer of BufferStream::drainDecoder().
  FFI_PLUGIN_EXPORT void streamDecoderHasOutput(unsigned int hash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    noThrow([&]
            { return pin.get()->takeStreamDecoderOutput(hash); });
  }
#endif

  // Get the current buffer size in bytes of this sound with hash [hash].
  // [hash] the hash of the stream sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors getBufferSize(unsigned int hash,
                                                    unsigned int *sizeInBytes)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (sizeInBytes != nullptr)
      *sizeInBytes = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (sizeInBytes == nullptr)
      return nullPointer;
    return pin.get()->getBufferSize(hash, sizeInBytes);
  }

  /// Load a new waveform to be played once or multiple times later
  ///
  /// [waveform]  WAVE_SQUARE = 0,
  ///             WAVE_SAW,
  ///             WAVE_SIN,
  ///             WAVE_TRIANGLE,
  ///             WAVE_BOUNCE,
  ///             WAVE_JAWS,
  ///             WAVE_HUMPS,
  ///             WAVE_FSQUARE,
  ///             WAVE_FSAW
  /// [superWave]
  /// [scale]
  /// [detune]
  /// [hash] return hash of the sound
  /// Returns [PlayerErrors.noError] if success
  FFI_PLUGIN_EXPORT enum PlayerErrors loadWaveform(int waveform, bool superWave,
                                                   float scale, float detune,
                                                   unsigned int *hash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (hash != nullptr)
      *hash = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (hash == nullptr)
      return nullPointer;
    if (!allFinite(scale, detune))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->loadWaveform(waveform, superWave,
                                                       scale, detune, *hash); });
  }

  /// Set the scale of an already loaded waveform identified by [hash]
  ///
  /// [hash] the unique sound hash of a waveform sound
  /// [newScale]
  FFI_PLUGIN_EXPORT void setWaveformScale(unsigned int hash, float newScale)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;

    if (!allFinite(newScale))
      return;
    pin.get()->setWaveformScale(hash, newScale);
  }

  /// Set the detune of an already loaded waveform identified by [hash]
  ///
  /// [hash] the unique sound hash of a waveform sound
  /// [newDetune]
  FFI_PLUGIN_EXPORT void setWaveformDetune(unsigned int hash, float newDetune)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;

    if (!allFinite(newDetune))
      return;
    pin.get()->setWaveformDetune(hash, newDetune);
  }

  /// Set a new frequency of an already loaded waveform identified by [hash]
  ///
  /// [hash] the unique sound hash of a waveform sound
  /// [newFreq]

  /// Thread to oscillate the frequency
  std::thread waveformFreqThread;
  FFI_PLUGIN_EXPORT void setWaveformFreq(unsigned int hash, float newFreq)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;

    pin.get()->setWaveformFreq(hash, newFreq);
  }

  /// Set a new frequence of an already loaded waveform identified by [hash]
  ///
  /// [hash] the unique sound hash of a waveform sound
  /// [superwave]
  FFI_PLUGIN_EXPORT void setSuperWave(unsigned int hash, bool superwave)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;

    pin.get()->setWaveformSuperwave(hash, superwave);
  }

  /// Set a new wave form of an already loaded waveform identified by [hash]
  ///
  /// [hash] the unique sound hash of a waveform sound
  /// [newWaveform]   WAVE_SQUARE = 0,
  ///                 WAVE_SAW,
  ///                 WAVE_SIN,
  ///                 WAVE_TRIANGLE,
  ///                 WAVE_BOUNCE,
  ///                 WAVE_JAWS,
  ///                 WAVE_HUMPS,
  ///                 WAVE_FSQUARE,
  ///                 WAVE_FSAW
  FFI_PLUGIN_EXPORT void setWaveform(unsigned int hash, int newWaveform)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;

    pin.get()->setWaveform(hash, newWaveform);
  }

  /// Speech the text given
  ///
  /// [textToSpeech]
  /// Returns [PlayerErrors.noError] if success and [handle] sound identifier
  /// TODO(marco): add other T2S parameters
  FFI_PLUGIN_EXPORT enum PlayerErrors speechText(char *textToSpeech,
                                                 unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (textToSpeech == nullptr || handle == nullptr)
      return nullPointer;
    return noThrow([&]
                   { return pin.get()->textToSpeech(textToSpeech, *handle); });
  }

  /// Switch pause state for an already loaded sound identified by [handle]
  ///
  /// [handle] the sound handle
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.soundHandleNotFound] if
  /// [handle] is not valid. Unpausing posts an asynchronous device start, so
  /// this never reports [PlayerErrors.audioDeviceFailedToStart].
  FFI_PLUGIN_EXPORT enum PlayerErrors pauseSwitch(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    return pin.get()->pauseSwitch(handle);
  }

  /// Pause or unpause already loaded sound identified by [handle]
  ///
  /// [handle] the sound handle
  /// [pause] the sound handle
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.soundHandleNotFound] if
  /// [handle] is not valid. Unpausing posts an asynchronous device start, so
  /// this never reports [PlayerErrors.audioDeviceFailedToStart].
  FFI_PLUGIN_EXPORT enum PlayerErrors setPause(unsigned int handle, bool pause)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    return pin.get()->setPause(handle, pause);
  }

  /// Pause or unpause the sound identified by [handle] with a fade, so that
  /// neither the pause nor the resume cuts the waveform (a click).
  ///
  /// [handle] a voice or a voice group.
  /// [pause] not 0 to pause, 0 to resume.
  /// [fadeTime] the duration of the fade, in seconds. 0 is [setPause].
  ///
  /// Pausing: a voice that is being heard fades to silence and is paused at
  /// the end of the fade; [getPause] is true from the call on. A voice that
  /// is not heard, and every voice while the audio device is not running,
  /// is paused at once.
  /// Resuming: a paused voice fades in from silence, and one that is still
  /// fading to its pause turns back from where it is.
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.invalidParameter] if
  /// [fadeTime] is negative or not finite,
  /// [PlayerErrors.soundHandleNotFound] if [handle] is not valid.
  FFI_PLUGIN_EXPORT enum PlayerErrors setPauseWithFade(unsigned int handle,
                                                       int pause,
                                                       double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->setPause(handle, pause != 0, true, fadeTime); });
  }

  /// Gets the pause state
  ///
  /// [handle] the sound handle
  /// Return true if paused
  FFI_PLUGIN_EXPORT int getPause(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return false;
    return pin.get()->getPause(handle) ? 1 : 0;
  }

  /// Set a sound's relative play speed.
  /// A negative speed plays the sound backwards from where it is, at that
  /// speed. A speed slower than 0.05 in either direction is raised to 0.05,
  /// and 0 is 0.05 in the direction the sound has.
  /// Change the relative play speed of a sample. This changes the effective
  /// sample rate while leaving the base sample rate alone.
  ///
  /// Note that playing a sound at a higher sample rate will require SoLoud
  /// to request more samples from the sound source, which will require more
  /// memory and more processing power. Playing at a slower sample rate
  /// is cheaper.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [speed] the new speed
  /// Returns noError; invalidParameter for a speed that is not finite;
  /// soundHandleNotFound for an invalid handle; notImplemented, and leaves
  /// the sound as it is, for a negative speed on a sound that cannot play
  /// backwards: it is not held decoded in memory (a disk stream, a buffer
  /// stream that is not preserved, a waveform, a bus), it repeats, or it
  /// keeps its pitch. In a group the sounds that can do it do.
  FFI_PLUGIN_EXPORT enum PlayerErrors setRelativePlaySpeed(unsigned int handle,
                                                           float speed)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(speed))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->setRelativePlaySpeed(handle, speed); });
  }

  /// Play a sound backwards, or forwards again, from where it is and at the
  /// speed it has: setRelativePlaySpeed with the sign of the direction. As
  /// that, it ends a fade of the speed.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [reverse] whether the sound plays backwards.
  /// Returns as setRelativePlaySpeed.
  FFI_PLUGIN_EXPORT enum PlayerErrors setReverse(unsigned int handle,
                                                 bool reverse)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    return noThrow([&]
                   { return pin.get()->setReverse(handle, reverse); });
  }

  /// Put a finger on a sound, as on a record that plays: the sound stops, in
  /// silence, and then goes where scratchTo says, forwards and backwards, until
  /// scratchEnd.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [position] gets the place, in seconds, where the finger stops the sound:
  /// the positions given to scratchTo count from there. 0 when it stops none.
  /// Must not be null.
  /// Returns noError; nullPointer; soundHandleNotFound for an invalid handle;
  /// notImplemented, and leaves the sound as it is, for one that cannot play
  /// backwards (see setRelativePlaySpeed); outOfMemory. In a group the sounds
  /// that can do it do.
  FFI_PLUGIN_EXPORT enum PlayerErrors scratchBegin(unsigned int handle,
                                                   double *position)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (position == nullptr)
      return nullPointer;
    *position = 0;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    return noThrow([&]
                   { return pin.get()->scratchBegin(handle, *position); });
  }

  /// Say where the finger on a sound is (see scratchBegin). Does nothing to a
  /// sound that has none on it.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [position] in seconds of the sound: where scratchBegin said, plus what the
  /// finger has moved since. Of a sound that loops it goes on past the end of
  /// the loop region, and below its start.
  /// [timeStamp] when the finger was there, in seconds of any clock that all
  /// the calls share, or NaN when it is not known.
  /// Returns noError; soundHandleNotFound for an invalid handle;
  /// invalidParameter for a value that is not finite.
  FFI_PLUGIN_EXPORT enum PlayerErrors scratchTo(unsigned int handle,
                                                double position,
                                                double timeStamp)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    return noThrow([&]
                   { return pin.get()->scratchTo(handle, position, timeStamp); });
  }

  /// Take the finger off a sound (see scratchBegin): the sound goes from the
  /// speed it was moved at back to its own. Does nothing to a sound that has
  /// none on it.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [inertia] the seconds the sound takes to change its speed by 1. With 0 it
  /// has its own at once.
  /// Returns noError; soundHandleNotFound for an invalid handle;
  /// invalidParameter for an inertia that is negative or not finite.
  FFI_PLUGIN_EXPORT enum PlayerErrors scratchEnd(unsigned int handle,
                                                 double inertia)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    return noThrow([&]
                   { return pin.get()->scratchEnd(handle, inertia); });
  }

  /// Get a sound's relative play speed.
  /// If an invalid handle is given to getRelativePlaySpeed, it will return 1.
  ///
  /// [handle] the sound handle
  /// Return the current play speed: negative when the sound plays backwards.
  FFI_PLUGIN_EXPORT float getRelativePlaySpeed(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 1;
    return pin.get()->getRelativePlaySpeed(handle);
  }

  /// Makes the relative play speed of a sound change only its duration, and
  /// keep its pitch. With [preserve] false the speed changes both again. Not
  /// retroactive.
  ///
  /// [handle] the sound handle; a voice group applies it to each sound.
  /// [preserve] whether the speed keeps the pitch.
  /// [mode] the algorithm, from the PreservePitchMode enum: a time stretch
  /// made for speech, or one made for music. A new mode on a sound that
  /// keeps its pitch takes over while it plays.
  /// Returns noError; invalidParameter for a mode not in the enum;
  /// soundHandleNotFound for an invalid handle; notImplemented, and leaves
  /// the sound as it is, for a sound it has no effect on (a bus, a realtime
  /// stream, a custom audio source, a format under 8 kHz or over 192 kHz);
  /// outOfMemory.
  FFI_PLUGIN_EXPORT enum PlayerErrors setPreservePitch(unsigned int handle,
                                                       bool preserve,
                                                       int mode)
  {
    if (mode != PRESERVE_PITCH_SPEECH && mode != PRESERVE_PITCH_MUSIC)
      return invalidParameter;
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    return noThrow([&]
                   { return pin.get()->setPreservePitch(handle, preserve, mode); });
  }

  /// Whether the relative play speed of a sound keeps its pitch: see
  /// setPreservePitch. False for an invalid handle, and for a sound the
  /// switch has no effect on.
  ///
  /// [handle] the sound handle.
  FFI_PLUGIN_EXPORT bool getPreservePitch(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return false;
    return pin.get()->getPreservePitch(handle);
  }

  /// Gets the approximate volume for output per output channel (i.e, per speaker).
  ///
  /// [channel] the channel.
  /// Return zero for invalid parameters.
  FFI_PLUGIN_EXPORT float getApproximateVolume(unsigned int channel)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    return pin.get()->getApproximateVolume(channel);
  }

  /// Play already loaded sound identified by [hash]
  ///
  /// Play an already loaded sound.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [volume] 1.0f full volume
  /// [pan] 0.0f centered
  /// [paused] 0 not paused
  /// [looping] whether to start the sound in looping state.
  /// [loopingStartAt] If looping is enabled, the loop point is, by default,
  /// the start of the stream. The loop start point can be set with this
  /// [loopingStartOffsetAt] Optional exact frame offset to restart looping from (-1 = inactive).
  /// [loopingEndOffsetAt] Optional exact frame offset to loop before (-1 = inactive).
  /// [scale] relative playback speed multiplier (1.0f = normal speed), as in
  /// setRelativePlaySpeed. Negative, the sound plays backwards from its end,
  /// or from the end of its loop region; notImplemented, with no sound
  /// started, for one that cannot: also for a buffer stream that still
  /// receives data, and together with [playRepeating] or with the pitch kept.
  /// 0 is the slowest speed, forwards. The same in every play.
  /// [handle] pointer to the handle for this new sound
  /// Return the error if any and a new [handle] of this sound
  FFI_PLUGIN_EXPORT enum PlayerErrors play(
      unsigned int soundHash, unsigned int busId, float volume, float pan,
      bool paused, bool looping, double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      float scale, unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(volume, pan, loopingStartAt, loopingEndAt, scale))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->play(
                         soundHash, *handle, busId, volume, pan,
                         paused, looping, loopingStartAt, loopingEndAt,
                         loopingStartOffsetAt, loopingEndOffsetAt, scale); });
  }

  /// [play] with a fade in: the sound goes from silence to its volume over
  /// [fadeIn] seconds, counted from its first sample.
  ///
  /// This additive entry point preserves the ABI of [play].
  FFI_PLUGIN_EXPORT enum PlayerErrors playWithFadeIn(
      unsigned int soundHash, unsigned int busId, float volume, float pan,
      bool paused, bool looping, double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      float scale, double fadeIn, unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(volume, pan, loopingStartAt, loopingEndAt, scale, fadeIn) ||
        fadeIn < 0)
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->play(
                         soundHash, *handle, busId, volume, pan,
                         paused, looping, loopingStartAt, loopingEndAt,
                         loopingStartOffsetAt, loopingEndOffsetAt, scale,
                         fadeIn); });
  }

  /// Variant of [play] that takes an additional parameter, the time offset
  /// for the sound.
  ///
  /// While the vanilla [play] tries to play sounds as soon as possible,
  /// [playClocked] will delay the start of sounds so that rapidly launched
  /// sounds don't all get clumped to the start of the next outgoing sound
  /// buffer.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [soundTime] your app's "physics time", in seconds. SoLoud will use that
  /// time (as well as the time previously used) to calculate the delay
  /// between two sound effects.
  /// [volume] 1.0f full volume
  /// [pan] 0.0f centered
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [scale] relative playback speed multiplier (1.0f = normal speed).
  /// [looping] whether the sound loops upon reaching the end.
  /// [loopingStartAt] time position in seconds to restart playback when looping.
  /// [loopingEndAt] If greater than zero, loop before this time.
  /// [loopingStartOffsetAt] Optional exact frame offset to restart looping from (-1 = inactive).
  /// [loopingEndOffsetAt] Optional exact frame offset to loop before (-1 = inactive).
  /// [handle] pointer to the handle for this new sound
  /// Return the error if any and a new [handle] of this sound
  FFI_PLUGIN_EXPORT enum PlayerErrors playClocked(
      unsigned int soundHash, double soundTime, unsigned int busId,
      float volume, float pan, float scale, bool looping,
      double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(soundTime, volume, pan, scale, loopingStartAt,
                   loopingEndAt))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->playClocked(
                         soundHash, *handle, soundTime, busId, volume, pan,
                         scale, looping, loopingStartAt, loopingEndAt,
                         loopingStartOffsetAt, loopingEndOffsetAt); });
  }

  /// Set the number of samples to delay before starting to play a sound.
  ///
  /// This is used internally by [playClocked]. In the unlikely event that
  /// you may want to use it manually, it's available here. Note that calling
  /// this on a "live" voice will cause silence to be inserted at the start
  /// of the next audio buffer.
  ///
  /// [handle] the sound handle
  /// [samples] the number of samples to delay the sound with
  FFI_PLUGIN_EXPORT void setDelaySamples(unsigned int handle,
                                         unsigned int samples)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->setDelaySamples(handle, samples);
  }

  /// Get the current stream time of a voice, in seconds.
  ///
  /// [handle] the sound handle
  /// Return the stream time in seconds. 0 if [handle] is invalid.
  FFI_PLUGIN_EXPORT double getStreamTime(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    return pin.get()->getStreamTime(handle);
  }

  /// Reset the clock used by [playClocked] and [play3dClocked] to the state
  /// as if they were never called.
  ///
  /// The next clocked play will anchor the caller's "physics time" to the
  /// audio clock again (leading by two output buffers).
  FFI_PLUGIN_EXPORT void resetStreamTime()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->resetStreamTime();
  }

  /// Get the engine's global stream time, in seconds.
  ///
  /// This is the clock the mixer advances at the start of every output
  /// buffer and the time base used by [playScheduled], [stopScheduled] and
  /// [fadeScheduled]. It only advances while the audio device is mixing.
  ///
  /// Return the engine time in seconds.
  FFI_PLUGIN_EXPORT double getEngineTime()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    return pin.get()->getEngineTime();
  }

  /// Engine time of the sample currently reaching the output device: the mix
  /// clock (see [getEngineTime]) minus the render-ahead ring depth. Equals
  /// [getEngineTime] when the render-ahead ring is disabled (the default).
  FFI_PLUGIN_EXPORT double getPlayheadTime()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    return pin.get()->getPlayheadTime();
  }

  /// Estimated output latency in seconds (render-ahead ring depth plus one
  /// device period). 0 when the render-ahead ring is disabled.
  FFI_PLUGIN_EXPORT double getOutputLatency()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    return pin.get()->getOutputLatency();
  }

  /// Estimated hardware presentation latency in seconds (DAC, OS buffers,
  /// driver queues, and route delays).
  FFI_PLUGIN_EXPORT double getHardwareOutputLatency()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    return pin.get()->getHardwareOutputLatency();
  }

  /// Whether the render-ahead ring (the retroactive re-mix prerequisite) is
  /// active. Enabled at init time via `initEngine`'s `renderAheadFrames`.
  FFI_PLUGIN_EXPORT unsigned int isRenderAheadEnabled()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    return pin.get()->isRenderAheadEnabled() ? 1 : 0;
  }

  /// Start playing a sound at an absolute engine time (see [getEngineTime]),
  /// with sample accuracy.
  ///
  /// Unlike [playClocked] there is no anchor and no re-anchor guard, so
  /// sounds can be scheduled arbitrarily far in the future. A time in the
  /// past plays as soon as possible.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [atTime] the absolute engine time, in seconds, at which the sound
  /// should start
  /// [duration] if greater than zero, the sound is automatically stopped
  /// at [atTime] + [duration]
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [volume] 1.0f full volume
  /// [pan] 0.0f centered
  /// [scale] relative playback speed multiplier (1.0f = normal speed)
  /// [looping] whether the sound loops upon reaching the end
  /// [loopingStartAt] time position in seconds to restart playback when looping
  /// [handle] pointer to the handle for this new sound
  /// Return the error if any and a new [handle] of this sound
  /// [loopingStartOffsetAt] Optional exact frame offset to restart looping from (-1 = inactive).
  /// [loopingEndOffsetAt] Optional exact frame offset to loop before (-1 = inactive).
  FFI_PLUGIN_EXPORT enum PlayerErrors playScheduled(
      unsigned int soundHash, double atTime, double duration,
      unsigned int busId, float volume, float pan, float scale,
      bool looping, double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(atTime, duration, volume, pan, scale, loopingStartAt,
                   loopingEndAt))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->playScheduled(
                         soundHash, *handle, atTime, duration, busId, volume,
                         pan, scale, looping, loopingStartAt, loopingEndAt,
                         loopingStartOffsetAt, loopingEndOffsetAt); });
  }

  /// Start a sound that repeats itself: one voice that starts the sound again
  /// every [repeatEvery] seconds, to the sample, until it is stopped.
  ///
  /// This additive entry point preserves the ABI of [playClocked] and
  /// [playScheduled], whose parameters it takes except the looping ones: a
  /// repeating voice does not loop.
  ///
  /// A pass does not cut the ones that still sound, so a sound longer than
  /// the period overlaps itself. The whole repetition is one voice: stop,
  /// pause, volume, pan and fades on [handle] act on all of it. The period
  /// is measured at the speed the voice starts with ([scale]); a later
  /// change of speed changes the cadence with the pitch.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [clocked] whether [startTime] is on the caller's clock, as the `soundTime`
  /// of [playClocked], or on the engine clock, as the `atTime` of
  /// [playScheduled].
  /// [startTime] when the first pass starts, in seconds.
  /// [duration] with [clocked] false and greater than zero, the voice is
  /// stopped at [startTime] + [duration].
  /// [repeatEvery] the time from the start of a pass to the start of the
  /// next, in seconds.
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [volume] 1.0f full volume
  /// [pan] 0.0f centered
  /// [scale] relative playback speed multiplier (1.0f = normal speed)
  /// [handle] pointer to the handle for this new sound
  /// Return [notImplemented] if the sound is not held decoded in memory (a
  /// disk stream, a buffer stream that is not preserved or still receives
  /// data, a waveform), [invalidParameter] if [repeatEvery] is not
  /// positive, is shorter than one frame of the sound or would make more
  /// than 256 passes sound at once, any other error of the play calls, and
  /// a new [handle] of this sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors playRepeating(
      unsigned int soundHash, bool clocked, double startTime, double duration,
      double repeatEvery, unsigned int busId, float volume, float pan,
      float scale, unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(startTime, duration, repeatEvery, volume, pan, scale) ||
        !(repeatEvery > 0))
      return invalidParameter;
    return noThrow([&]
                   { return clocked
                                ? pin.get()->playClocked(
                                      soundHash, *handle, startTime, busId, volume,
                                      pan, scale, false, 0.0, 0.0, -1, -1,
                                      repeatEvery)
                                : pin.get()->playScheduled(
                                      soundHash, *handle, startTime, duration,
                                      busId, volume, pan, scale, false, 0.0,
                                      0.0, -1, -1, repeatEvery); });
  }

  /// [playWithFadeIn] for a voice that keeps its pitch when its speed
  /// changes, from its first sample, as with [setPreservePitch] right before
  /// it.
  ///
  /// This additive entry point preserves the ABI of [play] and
  /// [playWithFadeIn].
  ///
  /// [preservePitch] the PreservePitchMode of the time stretch.
  /// [preservesPitch] pointer to whether the voice keeps its pitch: 0 where
  /// [setPreservePitch] has no effect, which is not an error.
  /// Return [outOfMemory], with no voice, when the time stretch cannot be
  /// allocated, [invalidParameter] for a [preservePitch] that is not a mode,
  /// any other error of [play], and a new [handle] of this sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors playWithPreservePitch(
      unsigned int soundHash, unsigned int busId, float volume, float pan,
      bool paused, bool looping, double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      float scale, double fadeIn, int preservePitch, unsigned int *handle,
      unsigned int *preservesPitch)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (preservesPitch != nullptr)
      *preservesPitch = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr || preservesPitch == nullptr)
      return nullPointer;
    if (!allFinite(volume, pan, loopingStartAt, loopingEndAt, scale, fadeIn) ||
        fadeIn < 0 ||
        (preservePitch != PRESERVE_PITCH_SPEECH &&
         preservePitch != PRESERVE_PITCH_MUSIC))
      return invalidParameter;
    return noThrow([&]
                   {
                     bool preserves = false;
                     const PlayerErrors e = pin.get()->play(
                         soundHash, *handle, busId, volume, pan,
                         paused, looping, loopingStartAt, loopingEndAt,
                         loopingStartOffsetAt, loopingEndOffsetAt, scale,
                         fadeIn, preservePitch, &preserves);
                     *preservesPitch = preserves ? 1 : 0;
                     return e; });
  }

  /// [playClocked], [playScheduled] or [playRepeating] for a voice that
  /// keeps its pitch when its speed changes, from its first sample, as with
  /// [setPreservePitch] right before it.
  ///
  /// This additive entry point preserves the ABI of those three.
  ///
  /// [clocked] whether [startTime] is on the caller's clock, as the
  /// `soundTime` of [playClocked], or on the engine clock, as the `atTime` of
  /// [playScheduled].
  /// [startTime] when the sound starts, in seconds.
  /// [duration] with [clocked] false and greater than zero, the voice is
  /// stopped at [startTime] + [duration].
  /// [repeatEvery] if greater than zero, the voice starts the sound again
  /// every that many seconds, as with [playRepeating]; the looping
  /// parameters are then not used. 0 plays the sound once.
  /// [preservePitch] the PreservePitchMode of the time stretch.
  /// [preservesPitch] pointer to whether the voice keeps its pitch: 0 where
  /// [setPreservePitch] has no effect, which is not an error.
  /// Return [outOfMemory], with no voice, when the time stretch cannot be
  /// allocated, [invalidParameter] for a [preservePitch] that is not a mode,
  /// any other error of the plays, and a new [handle] of this sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors playTimedWithPreservePitch(
      unsigned int soundHash, bool clocked, double startTime, double duration,
      unsigned int busId, float volume, float pan, float scale, bool looping,
      double loopingStartAt, double loopingEndAt, int loopingStartOffsetAt,
      int loopingEndOffsetAt, double repeatEvery, int preservePitch,
      unsigned int *handle, unsigned int *preservesPitch)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (preservesPitch != nullptr)
      *preservesPitch = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (handle == nullptr || preservesPitch == nullptr)
      return nullPointer;
    if (!allFinite(startTime, duration, volume, pan, scale, loopingStartAt,
                   loopingEndAt, repeatEvery) ||
        repeatEvery < 0 ||
        (preservePitch != PRESERVE_PITCH_SPEECH &&
         preservePitch != PRESERVE_PITCH_MUSIC))
      return invalidParameter;
    return noThrow([&]
                   {
                     bool preserves = false;
                     const PlayerErrors e = clocked
                         ? pin.get()->playClocked(
                               soundHash, *handle, startTime, busId, volume,
                               pan, scale, looping, loopingStartAt,
                               loopingEndAt, loopingStartOffsetAt,
                               loopingEndOffsetAt, repeatEvery, preservePitch,
                               &preserves)
                         : pin.get()->playScheduled(
                               soundHash, *handle, startTime, duration, busId,
                               volume, pan, scale, looping, loopingStartAt,
                               loopingEndAt, loopingStartOffsetAt,
                               loopingEndOffsetAt, repeatEvery, 0.0,
                               preservePitch, &preserves);
                     *preservesPitch = preserves ? 1 : 0;
                     return e; });
  }

  /// Make a repeating voice (see [playRepeating]) start no further pass.
  ///
  /// The passes that sound play to their end and the voice ends with the
  /// last of them, where a stop cuts them all. A pass that is already mixed
  /// still plays. A voice that does not repeat is left alone.
  ///
  /// [handle] the sound handle
  FFI_PLUGIN_EXPORT void stopRepeating(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->stopRepeating(handle);
  }

  /// Stop a sound at an absolute engine time (see [getEngineTime]).
  ///
  /// A time in the past stops the sound immediately.
  ///
  /// [handle] the sound handle
  /// [atTime] the absolute engine time, in seconds, at which the sound
  /// should stop
  FFI_PLUGIN_EXPORT void stopScheduled(unsigned int handle, double atTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->stopScheduled(handle, atTime);
  }

  /// [stopScheduled] with a fade: the sound fades to silence over the
  /// [fadeTime] seconds before [atTime], where the fade ends and the sound
  /// stops. When [atTime] is nearer than [fadeTime] the fade starts now and
  /// takes the time there is; a time in the past stops the sound
  /// immediately. 0 is [stopScheduled]. A [handle] that is not valid is
  /// ignored.
  ///
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.invalidParameter] if
  /// [atTime] or [fadeTime] is not finite or [fadeTime] is negative.
  FFI_PLUGIN_EXPORT enum PlayerErrors stopScheduledWithFade(
      unsigned int handle, double atTime, double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(atTime, fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   {
                     pin.get()->stopScheduled(handle, atTime, fadeTime);
                     return noError;
                   });
  }

  /// Fade the volume of a sound starting at an absolute engine time
  /// (see [getEngineTime]).
  ///
  /// The fade goes from the volume the sound has at call time to [to] over
  /// [fadeTime] seconds. If [thenStop] is true, the sound is stopped when
  /// the fade ends (at [atTime] + [fadeTime]).
  ///
  /// [handle] the sound handle
  /// [atTime] the absolute engine time, in seconds, at which the fade
  /// should start. A time in the past starts the fade immediately.
  /// [to] the ending volume of the fade
  /// [fadeTime] the duration of the fade, in seconds
  /// [thenStop] whether to stop the sound when the fade ends
  FFI_PLUGIN_EXPORT void fadeScheduled(unsigned int handle, double atTime,
                                       float to, double fadeTime,
                                       bool thenStop)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->fadeScheduled(handle, atTime, to, fadeTime, thenStop);
  }

  /// Stop already loaded sound identified by [handle] and clear it
  ///
  /// [handle]
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.soundHandleNotFound] if
  /// [handle] is not valid (for example the voice has already ended).
  FFI_PLUGIN_EXPORT enum PlayerErrors stop(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    const enum PlayerErrors error = pin.get()->stop(handle);
    if (error != noError)
      return error;
    return noError;
  }

  /// Stop the sound identified by [handle] at the end of a fade to silence,
  /// instead of cutting it as [stop] does (a cut waveform is a click).
  ///
  /// [handle] a voice or a voice group.
  /// [fadeTime] the duration of the fade, in seconds. 0 stops at once, as
  /// [stop].
  ///
  /// A voice that is not being heard (paused, under a paused bus, not started
  /// yet, silent) is stopped at once, and so is every voice while the audio
  /// device is not running. A voice with a stop already scheduled keeps the
  /// nearest end.
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.invalidParameter] if
  /// [fadeTime] is negative or not finite,
  /// [PlayerErrors.soundHandleNotFound] if [handle] is not valid.
  FFI_PLUGIN_EXPORT enum PlayerErrors stopWithFade(unsigned int handle,
                                                   double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->stop(handle, fadeTime); });
  }

  /// Stop all playing voices without disposing the loaded sounds.
  ///
  /// Each stopped voice triggers the voice-ended callback (dispatched by
  /// SoLoud itself), so Dart is notified for every handle like with [stop].
  FFI_PLUGIN_EXPORT void stopAll()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->stopAll();
  }

  /// Stop all voices playing the already loaded sound identified by
  /// [soundHash] without disposing it.
  ///
  /// Each stopped voice triggers the voice-ended callback (dispatched by
  /// SoLoud itself), so Dart is notified for every handle like with [stop].
  FFI_PLUGIN_EXPORT void stopAudioSource(unsigned int soundHash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->stopAudioSource(soundHash);
  }

  /// [stopAll] with a fade: the voices that are being heard fade to silence
  /// over [fadeTime] seconds and stop at the end of the fade, as with
  /// [stopWithFade]. 0 stops at once, as [stopAll].
  ///
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.invalidParameter] if
  /// [fadeTime] is negative or not finite.
  FFI_PLUGIN_EXPORT enum PlayerErrors stopAllWithFade(double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   {
                     pin.get()->stopAll(fadeTime);
                     return noError;
                   });
  }

  /// [stopAudioSource] with a fade: the voices of the sound that are being
  /// heard fade to silence over [fadeTime] seconds and stop at the end of
  /// the fade, as with [stopWithFade]. 0 stops at once, as [stopAudioSource].
  /// A [soundHash] that is not loaded is ignored.
  ///
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.invalidParameter] if
  /// [fadeTime] is negative or not finite.
  FFI_PLUGIN_EXPORT enum PlayerErrors stopAudioSourceWithFade(
      unsigned int soundHash, double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   {
                     pin.get()->stopAudioSource(soundHash, fadeTime);
                     return noError;
                   });
  }

  /// Stop all handles of the already loaded sound identified by [hash] and
  /// dispose it
  ///
  /// [soundHash]
  ///
  /// Dart calls this synchronously on the UI thread, so it must never wait for
  /// a device operation. It therefore takes neither init_deinit_mutex nor
  /// loadMutex -- initEngine() and teardown hold both across device work --
  /// and pins the Player with an operation PlayerPin instead. Below the pin it
  /// takes only Player::sounds_mutex, SoLoud's audio mutex and the lifecycle
  /// scheduler's request locks, none of which is held across a backend device
  /// call (see changeDevice() for the lock order).
  ///
  /// When it returns, the sound's voices are stopped and [soundHash] is gone,
  /// with one exception, deferred to a teardown that is already running: once
  /// teardown has started disposing the Player, the pin is refused and this
  /// returns without touching it, and that teardown's Player::dispose() stops
  /// every voice and destroys every sound instead. Nothing is queued, so
  /// nothing can apply to a later engine whose sound has the same hash.
  FFI_PLUGIN_EXPORT void disposeSound(unsigned int soundHash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    Player *const p = pin.get();
    if (p == nullptr || !p->isInited())
      return;
    try
    {
      p->disposeSound(soundHash);
    }
    catch (const std::exception &e)
    {
      printf("Error in disposeSound: %s\n", e.what());
    }
    catch (...)
    {
      printf("Unknown error in disposeSound\n");
    }
  }

  /// Dispose all sounds already loaded
  ///
  /// Pinned and non-blocking exactly like disposeSound(), with the same
  /// guarantee on return and the same single exception.
  FFI_PLUGIN_EXPORT void disposeAllSound()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    Player *const p = pin.get();
    if (p == nullptr || !p->isInited())
      return;
    try
    {
      p->disposeAllSound();
    }
    catch (...)
    {
      printf("Unknown error in disposeAllSound\n");
    }
  }

  /// Query whether a sound is set to loop.
  ///
  /// [handle]
  /// Returns true if flagged for looping.
  FFI_PLUGIN_EXPORT int getLooping(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 0;
    return pin.get()->getLooping(handle) == 1;
  }

  /// This function can be used to set a sample to play on repeat,
  /// instead of just playing once
  ///
  /// [soundHash]
  /// [enable]
  FFI_PLUGIN_EXPORT void setLooping(unsigned int handle, bool enable)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return;
    pin.get()->setLooping(handle, enable);
  }

  /// Get sound loop point value.
  ///
  /// [handle]
  /// Returns the time in seconds.
  FFI_PLUGIN_EXPORT double getLoopPoint(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 0;
    return pin.get()->getLoopPoint(handle);
  }

  /// Set sound loop point value.
  ///
  /// [handle]
  /// [time] in seconds.
  FFI_PLUGIN_EXPORT void setLoopPoint(unsigned int handle, double time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return;
    pin.get()->setLoopPoint(handle, time);
  }

  /// Get the sound loop end point value.
  ///
  /// [handle]
  /// Returns the time in seconds, or zero for the natural stream end.
  FFI_PLUGIN_EXPORT double getLoopEndPoint(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 0;
    return pin.get()->getLoopEndPoint(handle);
  }

  /// Set the sound loop end point value.
  ///
  /// [handle]
  /// [time] in seconds, or zero to use the natural stream end.
  FFI_PLUGIN_EXPORT void setLoopEndPoint(unsigned int handle, double time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return;
    pin.get()->setLoopEndPoint(handle, time);
  }

  /// Get how long the sound fades at the wrap of its loop region.
  ///
  /// [handle]
  /// Returns the time in seconds, or zero for a sample-exact wrap.
  FFI_PLUGIN_EXPORT double getLoopFadeTime(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 0;
    return pin.get()->getLoopFadeTime(handle);
  }

  /// Set how long the sound fades out before the end of its loop region and
  /// in after it wraps to the loop point. Applies only with a loop end point.
  ///
  /// [handle]
  /// [time] in seconds, or zero for a sample-exact wrap.
  FFI_PLUGIN_EXPORT void setLoopFadeTime(unsigned int handle, double time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle) || !(time >= 0) ||
        std::isinf(time))
      return;
    pin.get()->setLoopFadeTime(handle, time);
  }

  /// Enable or disable the visualization of the engine output
  ///
  /// [enabled] enable or disable it
  /// [windowSize] power of two from 128 to 8192 (default 256)
  /// [kind] 0: wave, 1: FFT, 2: wave and FFT
  /// [channel] -1: merged mono, -2: all channels, >= 0: specific channel
  /// index, below the engine's channel count
  FFI_PLUGIN_EXPORT enum PlayerErrors setVisualizationEnabled(
      bool enabled,
      int windowSize,
      int kind,
      int channel)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    // The kind travels as a plain integer.
    if (kind < VISUALIZATION_WAVE || kind > VISUALIZATION_WAVE_AND_FFT)
      return invalidParameter;
    Analyzer::setDataCallback(dispatchVisualizationToDart);
    const int engineChannels = pin.get()->soloud.getBackendChannels();
    return noThrow([&]
                   { return Analyzer::instance().setVisualizationEnabled(
        enabled,
        windowSize,
        static_cast<VisualizationKind>(kind),
        channel,
        engineChannels); });
  }

  /// Get the visualization state of the engine output
  ///
  /// Return true if enabled
  FFI_PLUGIN_EXPORT int getVisualizationEnabled()
  {
    return Analyzer::instance().isVisualizationEnabled() ? 1 : 0;
  }

  /// Smooth FFT data, of the engine output and of every bus: each new
  /// magnitude is `factor * old + (1 - factor) * new`, for a less shaky
  /// visualization.
  ///
  /// [smooth] is the factor for a bin that falls (the decay), [attack] the
  /// factor for a bin that rises. Both must be in the [0.0 ~ 1.0] range.
  /// 0 = no smooth
  /// 1 = full smooth
  FFI_PLUGIN_EXPORT void setFftSmoothing(float smooth, float attack)
  {
    if (!allFinite(smooth, attack))
      return;
    Analyzer::setSmoothing(smooth, attack);
  }

  /// Set the FFT decibel range, of the engine output and of every bus.
  FFI_PLUGIN_EXPORT void setFftDecibelRange(float minDecibels, float maxDecibels)
  {
    if (!allFinite(minDecibels, maxDecibels))
      return;
    Analyzer::setMinMaxDecibels(minDecibels, maxDecibels);
  }

  /// Get the sound length in seconds
  ///
  /// [soundHash] the sound hash
  /// Returns sound length in seconds
  FFI_PLUGIN_EXPORT double getLength(unsigned int soundHash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    auto f = pin.get()->getLength(soundHash);
    return f;
  }

  /// Seek playing in [time] seconds
  /// [time]
  /// [handle] the sound handle
  /// Returns [PlayerErrors.noError] if success
  ///
  /// NOTE: when seeking an mp3 file loaded using `loadIntoMem`=false
  /// the seek operation is not performed due to lags. This occurs because the
  /// mp3 codec must compute each frame length to gain a new position.
  /// The problem is explained in souloud_wavstream.cpp
  /// in `WavStreamInstance::seek` function.
  ///
  /// This mode is useful ie for background music, not for a music player
  /// where a seek slider for mp3s is a must.
  /// If you need seeking mp3, please, use `loadIntoMem`=true instead
  /// or other audio formats!
  ///
  FFI_PLUGIN_EXPORT enum PlayerErrors seek(unsigned int handle, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(time))
      return invalidParameter;
    // Before the start is the start.
    return (PlayerErrors)pin.get()->seek(handle, std::max(time, 0.0f));
  }

  /// The first half of a seek with a fade: the voices of [handle] that are
  /// being heard fade to silence over [fadeTime] seconds and play on there,
  /// so that the [seek] that follows cuts nothing that is heard. The caller
  /// waits until [getFadeOutTimeLeft] is 0, calls [seek] and then
  /// [seekFadeIn].
  ///
  /// A voice left silent comes back by itself about a second later if
  /// [seekFadeIn] is never called.
  /// With [fadeTime] 0, or while the audio device is not running, nothing
  /// fades: the checks are made all the same.
  /// Returns what [seek] would return for [handle] before seeking it:
  /// [PlayerErrors.noError] if it can be seeked,
  /// [PlayerErrors.backendNotInited], [PlayerErrors.invalidParameter] (also
  /// for a [fadeTime] that is negative or not finite),
  /// [PlayerErrors.bufferStreamWithReleasedBufferTypeCannotBeSeeked].
  FFI_PLUGIN_EXPORT enum PlayerErrors seekFadeOut(unsigned int handle,
                                                  double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->seekFadeOut(handle, fadeTime); });
  }

  /// The seconds of audio still to be mixed before the voices of [handle]
  /// that are fading to silence for a seek ([seekFadeOut]) or for a pause
  /// ([setPauseWithFade]) are silent. 0 when none is, also for a handle that
  /// is not valid.
  FFI_PLUGIN_EXPORT double getFadeOutTimeLeft(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    try
    {
      const double left = pin.get()->getFadeOutTimeLeft(handle);
      return left > 0 ? left : 0;
    }
    catch (...)
    {
      return 0;
    }
  }

  /// The second half of a seek with a fade: the voices of [handle] that
  /// [seekFadeOut] silenced go back to full gain over [fadeTime] seconds. A
  /// paused voice (also one waiting for the data of its stream) starts from
  /// silence when it resumes.
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.invalidParameter] if
  /// [fadeTime] is negative or not finite.
  FFI_PLUGIN_EXPORT enum PlayerErrors seekFadeIn(unsigned int handle,
                                                 double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->seekFadeIn(handle, fadeTime); });
  }

  /// Get current sound position  in seconds
  ///
  /// [handle] the sound handle
  /// Returns time in seconds
  FFI_PLUGIN_EXPORT double getPosition(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 0.0;
    return pin.get()->getPosition(handle);
  }

  /// Get current Global volume
  ///
  /// Returns the volume
  FFI_PLUGIN_EXPORT double getGlobalVolume()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0;
    return pin.get()->getGlobalVolume();
  }

  /// Set current Global volume
  ///
  /// Returns the volume
  FFI_PLUGIN_EXPORT enum PlayerErrors setGlobalVolume(float volume)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(volume))
      return invalidParameter;
    pin.get()->setGlobalVolume(volume);
    return noError;
  }

  /// Get current [handle] volume
  ///
  /// Returns the volume
  FFI_PLUGIN_EXPORT double getVolume(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return 0.0;
    return pin.get()->getVolume(handle);
  }

  /// Set current [handle] volume
  ///
  FFI_PLUGIN_EXPORT enum PlayerErrors setVolume(unsigned int handle,
                                                float volume)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(volume))
      return invalidParameter;
    pin.get()->setVolume(handle, volume);
    return noError;
  }

  /// Get a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// Returns the range of the pan values is -1 to 1, where -1 is left, 0 is
  /// middle and and 1 is right.
  FFI_PLUGIN_EXPORT double getPan(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0f;

    return pin.get()->getPan(handle);
  }

  /// Set a sound's current pan setting.
  ///
  /// [handle] the sound handle.
  /// [pan] the range of the pan values is -1 to 1, where -1 is left, 0 is middle
  /// and and 1 is right.
  FFI_PLUGIN_EXPORT void setPan(unsigned int handle, double pan)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    // Rounding to 6 decimal to work around the float to double precision.
    if (!allFinite(pan))
      return;
    pin.get()->setPan(handle, static_cast<float>(pan));
  }

  /// Set the left/right volumes directly.
  /// Note that this does not affect the value returned by getPan.
  ///
  /// [handle] the sound handle.
  /// [panLeft] value for the left pan.
  /// [panRight] value for the right pan.
  FFI_PLUGIN_EXPORT void setPanAbsolute(unsigned int handle, double panLeft,
                                        double panRight)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(panLeft, panRight))
      return;
    pin.get()->setPanAbsolute(handle, static_cast<float>(panLeft), static_cast<float>(panRight));
  }

  /// Check if a handle is still valid.
  ///
  /// [handle] handle to check
  /// Return true if it still exists
  FFI_PLUGIN_EXPORT int getIsValidVoiceHandle(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    // No check on the loaded sounds: a bus voice plays with none loaded.
    if (pin.get() == nullptr || !pin.get()->isInited())
      return false;
    return pin.get()->isValidHandle(handle) ? 1 : 0;
  }

  /// Returns the number of concurrent sounds that are playing at the moment.
  FFI_PLUGIN_EXPORT unsigned int getActiveVoiceCount()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    return pin.get()->getActiveVoiceCount_internal();
  }

  /// Returns the number of concurrent sounds that are playing a specific audio
  /// source.
  FFI_PLUGIN_EXPORT int countAudioSource(unsigned int soundHash)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    return pin.get()->countAudioSource(soundHash);
  }

  /// Returns the number of voices the application has told SoLoud to play.
  FFI_PLUGIN_EXPORT unsigned int getVoiceCount()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    return pin.get()->getVoiceCount();
  }

  /// Get a sound's protection state.
  FFI_PLUGIN_EXPORT bool getProtectVoice(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return false;
    return pin.get()->getProtectVoice(handle);
  }

  /// Set a sound's protection state.
  ///
  /// Normally, if you try to play more sounds than there are voices,
  /// SoLoud will kill off the oldest playing sound to make room.
  /// This will most likely be your background music. This can be worked
  /// around by protecting the sound.
  /// If all voices are protected, the result will be undefined.
  ///
  /// [handle]  handle to check.
  /// [protect] whether to protect or not.
  FFI_PLUGIN_EXPORT void setProtectVoice(unsigned int handle, bool protect)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return;
    pin.get()->setProtectVoice(handle, protect);
  }

  /// Set the inaudible behavior of a live sound. By default,
  /// if a sound is inaudible, it's paused, and will resume when it
  /// becomes audible again. With this function you can tell SoLoud
  /// to either kill the sound if it becomes inaudible, or to keep
  /// ticking the sound even if it's inaudible.
  ///
  /// [handle]  handle to check.
  /// [mustTick] whether to keep ticking or not when the sound becomes inaudible.
  /// [kill] whether to kill the sound or not when the sound becomes inaudible.
  FFI_PLUGIN_EXPORT void setInaudibleBehavior(unsigned int handle, bool mustTick,
                                              bool kill)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        !pin.get()->isValidHandle(handle))
      return;
    pin.get()->setInaudibleBehavior(handle, mustTick, kill);
  }

  /// Get the current maximum active voice count.
  FFI_PLUGIN_EXPORT unsigned int getMaxActiveVoiceCount()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    return pin.get()->getMaxActiveVoiceCount();
  }

  /// Set the current maximum active voice count.
  /// If voice count is higher than the maximum active voice count,
  /// SoLoud will pick the ones with the highest volume to actually play.
  /// [maxVoiceCount] the max concurrent sounds that can be played.
  ///
  /// NOTE: The number of concurrent voices is limited, as having unlimited
  /// voices would cause performance issues, as well as lead to unnecessary
  /// clipping. The default number of concurrent voices is 16, but this can be
  /// adjusted at runtime. The hard maximum number is 4095, but if more are
  /// required, SoLoud can be modified to support more. But seriously, if you need
  /// more than 4095 sounds at once, you're probably going to make some serious
  /// changes in any case.
  FFI_PLUGIN_EXPORT void setMaxActiveVoiceCount(unsigned int maxVoiceCount)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->setMaxActiveVoiceCount(maxVoiceCount);
  }

  /////////////////////////////////////////
  /// voice groups
  /////////////////////////////////////////

  /// Used to create a new voice group. Returns 0 if not successful.
  FFI_PLUGIN_EXPORT unsigned int createVoiceGroup()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    // 0 is SoLoud's "no group" value; -1 would wrap to a valid-looking
    // 0xffffffff handle in this unsigned return.
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    auto ret = pin.get()->createVoiceGroup();
    return ret;
  }

  /// Deallocates the voice group. Does not stop the voices attached to the
  /// voice group.
  ///
  /// [handle] the group handle to destroy.
  FFI_PLUGIN_EXPORT void destroyVoiceGroup(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->destroyVoiceGroup(handle);
  }

  /// Adds voice handle to the voice group. The voice handles can still be
  /// used separate from the group.
  /// [voiceGroupHandle] the group handle to add the new [voiceHandle].
  /// [voiceHandle] voice handle to add to the [voiceGroupHandle].
  FFI_PLUGIN_EXPORT void addVoiceToGroup(unsigned int voiceGroupHandle,
                                         unsigned int voiceHandle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->addVoiceToGroup(voiceGroupHandle, voiceHandle);
  }

  /// Checks if the handle is a valid voice group. Does not care if the
  /// voice group is empty.
  ///
  /// [handle] the group handle to check.
  /// Return true if [handle] is a group handle.
  FFI_PLUGIN_EXPORT int isVoiceGroup(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return false;
    return pin.get()->isVoiceGroup(handle);
  }

  /// Checks whether a voice group is empty. SoLoud automatically trims
  /// the voice groups of voices that have ended, so the group may be
  /// empty even though you've added valid voice handles to it.
  ///
  /// [handle] group handle to check.
  /// Return true if the group handle doesn't have any voices.
  FFI_PLUGIN_EXPORT int isVoiceGroupEmpty(unsigned int handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return false;
    return pin.get()->isVoiceGroupEmpty(handle);
  }

  /////////////////////////////////////////
  /// faders & oscillators
  /////////////////////////////////////////

  /// Smoothly change the global volume over specified time.
  FFI_PLUGIN_EXPORT enum PlayerErrors fadeGlobalVolume(float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(to, time))
      return invalidParameter;
    pin.get()->fadeGlobalVolume(to, time);
    return noError;
  }

  /// Smoothly change a channel's volume over specified time.
  FFI_PLUGIN_EXPORT enum PlayerErrors fadeVolume(unsigned int handle, float to,
                                                 float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(to, time))
      return invalidParameter;
    pin.get()->fadeVolume(handle, to, time);
    return noError;
  }

  /// Smoothly change a channel's pan setting over specified time.
  FFI_PLUGIN_EXPORT enum PlayerErrors fadePan(unsigned int handle, float to,
                                              float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(to, time))
      return invalidParameter;
    pin.get()->fadePan(handle, to, time);
    return noError;
  }

  /// Smoothly change a channel's relative play speed over specified time.
  /// The speeds, and what it returns, are those of setRelativePlaySpeed. A
  /// fade between the two directions slows the sound down to 0.05, turns it
  /// and speeds it up again.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  fadeRelativePlaySpeed(unsigned int handle, float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(to, time))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->fadeRelativePlaySpeed(handle, to, time); });
  }

  /// After specified time, pause the channel.
  FFI_PLUGIN_EXPORT enum PlayerErrors schedulePause(unsigned int handle,
                                                    float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(time))
      return invalidParameter;
    pin.get()->schedulePause(handle, time);
    return noError;
  }

  /// After specified time, stop the channel.
  FFI_PLUGIN_EXPORT enum PlayerErrors scheduleStop(unsigned int handle,
                                                   float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(time))
      return invalidParameter;
    pin.get()->scheduleStop(handle, time);
    return noError;
  }

  /// [scheduleStop] with a fade: the sound fades to silence over the
  /// [fadeTime] seconds before the stop, which comes [time] seconds from
  /// now, on that sample. When [time] is shorter than [fadeTime] the fade
  /// starts now and takes the time there is. 0 is [scheduleStop].
  ///
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.soundHandleNotFound] if
  /// [handle] is not valid, [PlayerErrors.invalidParameter] if [time] or
  /// [fadeTime] is not finite or [fadeTime] is negative.
  FFI_PLUGIN_EXPORT enum PlayerErrors scheduleStopWithFade(
      unsigned int handle, double time, double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(time, fadeTime) || fadeTime < 0)
      return invalidParameter;
    return noThrow([&]
                   {
                     pin.get()->scheduleStop(handle, time, fadeTime);
                     return noError;
                   });
  }

  /// Set fader to oscillate the volume at specified frequency.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  oscillateVolume(unsigned int handle, float from, float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(from, to, time))
      return invalidParameter;
    pin.get()->oscillateVolume(handle, from, to, time);
    return noError;
  }

  /// Set fader to oscillate the panning at specified frequency.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  oscillatePan(unsigned int handle, float from, float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(from, to, time))
      return invalidParameter;
    pin.get()->oscillatePan(handle, from, to, time);
    return noError;
  }

  /// Set fader to oscillate the relative play speed at specified frequency.
  /// The speeds, and what it returns, are those of setRelativePlaySpeed; an
  /// end at 0 is 0.05 in the direction of the other one. Between the two
  /// directions the sound turns at 0.05, as in fadeRelativePlaySpeed.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  oscillateRelativePlaySpeed(unsigned int handle, float from, float to,
                             float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!pin.get()->isValidHandle(handle))
      return soundHandleNotFound;
    if (!allFinite(from, to, time))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->oscillateRelativePlaySpeed(handle, from,
                                                                  to, time); });
  }

  /// Set fader to oscillate the global volume at specified frequency.
  FFI_PLUGIN_EXPORT enum PlayerErrors oscillateGlobalVolume(float from, float to,
                                                            float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!allFinite(from, to, time))
      return invalidParameter;
    pin.get()->oscillateGlobalVolume(from, to, time);
    return noError;
  }

  /////////////////////////////////////////
  /// Filters
  /////////////////////////////////////////

  /// Dart passes the filter type as a plain integer.
  static bool isValidFilterType(FilterType filterType)
  {
    return filterType >= BiquadResonantFilter && filterType <= CustomFilter;
  }

  /// The filters a parameter operation on [handle] / [busId] addresses, and
  /// the voice handle to give them. Both 0 address the global filters. A bus
  /// that has not been played has no live filter instance to reach (see
  /// BusData::handle). [p] is the caller's pinned, initialized Player.
  /// [sound] pins the sound the filters belong to, if any, for as long as
  /// the caller uses them.
  static PlayerErrors filterParamTarget(Player *p, unsigned int handle,
                                        unsigned int busId, Filters *&filters,
                                        unsigned int &target,
                                        Player::SoundUse &sound)
  {
    filters = nullptr;
    target = 0;
    if (handle == 0 && busId == 0)
    {
      filters = &p->mFilters;
      return noError;
    }
    if (busId > 0)
    {
      auto *busFilters = p->findBusData(busId);
      if (busFilters == nullptr)
        return busIdNotFound;
      if (busFilters->handle == 0)
        return soundHandleNotFound;
      filters = &busFilters->filters;
      target = handle > 0 ? handle : busFilters->handle;
      return noError;
    }
    sound = p->useSoundByHandle(handle);
    if (sound == nullptr)
      return soundHandleNotFound;
    filters = sound->filters.get();
    target = handle;
    return noError;
  }

  /// Check if the given filter is active or not.
  ///
  /// [soundHash] the sound to check the filter. If this is =0 this function searches in the global filters.
  /// [busId] the bus to check the filter.
  /// If both [soundHash] and [busId] are =0 this function searches in the global filters.
  /// [filterType] filter to check.
  /// Returns [PlayerErrors.noError] if no errors and the index of
  /// the given filter (-1 if the filter is not active).
  FFI_PLUGIN_EXPORT enum PlayerErrors
  isFilterActive(unsigned int soundHash, unsigned int busId, enum FilterType filterType, int *index)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (index != nullptr)
      *index = -1;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (index == nullptr)
      return nullPointer;
    if (!isValidFilterType(filterType))
      return invalidParameter;

    if (soundHash == 0 && busId == 0)
      *index = pin.get()->mFilters.isFilterActive(filterType);
    else
    {
      if (soundHash != 0)
      {
        auto const s = pin.get()->useSoundByHash(soundHash);
        if (s == nullptr)
          return soundHashNotFound;
        *index = s->filters->isFilterActive(filterType);
      }
      else
      {
        auto *busData = pin.get()->findBusData(busId);
        if (busData == nullptr)
          return busIdNotFound;
        *index = busData->filters.isFilterActive(filterType);
      }
    }

    return noError;
  }

  /// Get parameters names of the given filter.
  ///
  /// [filterType] filter to get param names.
  /// Returns [PlayerErrors.noError] if no errors and the list of param names.
  ///
  /// [names] must have room for one pointer per parameter, and the filter
  /// does not say how many it has beforehand (the parametric EQ has 195):
  /// prefer [getFilterParamNamesBounded].
  FFI_PLUGIN_EXPORT enum PlayerErrors
  getFilterParamNames(enum FilterType filterType, int *paramsCount,
                      char **names)
  {
    return getFilterParamNamesBounded(filterType, paramsCount, names, INT_MAX);
  }

  /// Get parameters names of the given filter.
  ///
  /// [filterType] filter to get param names.
  /// [paramsCount] receives the number of parameters of the filter, which can
  /// be more than [capacity].
  /// [names] receives the first [capacity] names at most. Each one is
  /// allocated with malloc(): free it with nativeFree(). [names] can be null
  /// when [capacity] is 0, to get the count only.
  /// Returns [PlayerErrors.noError] if no errors.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  getFilterParamNamesBounded(enum FilterType filterType, int *paramsCount,
                             char **names, int capacity)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (paramsCount != nullptr)
      *paramsCount = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (paramsCount == nullptr)
      return nullPointer;
    if (capacity < 0 || (capacity > 0 && names == nullptr))
      return invalidParameter;
    std::vector<std::string> pNames =
        pin.get()->mFilters.getFilterParamNames(filterType);
    *paramsCount = static_cast<int>(pNames.size());
    const int n = std::min(*paramsCount, capacity);
    for (int i = 0; i < n; i++)
    {
      names[i] = soloud_strdup(pNames[i].c_str());
    }
    return noError;
  }

  /// Add the filter [filterType] to [soundHash]. If [soundHash]==0 the
  /// filter is added to global filters.
  ///
  /// [soundHash] the sound to add the filter to.
  /// [busId] the bus to check the filter.
  /// If both [soundHash] and [busId] are =0 this function searches in the global filters.
  /// [filterType] filter to add.
  /// [position] where to add it in the stack, `0` first: the filters from
  /// there move up by one. `-1` adds it last.
  /// Returns [PlayerErrors.noError] if no errors.
  FFI_PLUGIN_EXPORT enum PlayerErrors addFilter(unsigned int soundHash,
                                                unsigned int busId,
                                                enum FilterType filterType,
                                                int position)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    if (soundHash == 0 && busId == 0)
      return noThrow([&]
                   { return pin.get()->mFilters.addFilter(filterType, -1, position); });

    if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      return noThrow([&]
                   { auto lk = pin.get()->lockSounds(); return s->filters->addFilter(filterType, -1, position); });
    }
    else
    {
      auto *busFilters = pin.get()->findBusData(busId);
      if (busFilters == nullptr)
        return busIdNotFound;
      return noThrow([&]
                   { return busFilters->filters.addFilter(filterType, -1, position); });
    }
    return PlayerErrors::noError;
  }

  /// Move the active filter [filterType] (with [customFilterId] for a custom
  /// filter) of [soundHash], [busId] or the global filters to [position] in
  /// the stack, `0` first. The filters between move by one, and every
  /// filter keeps its parameter values, fades and oscillations.
  /// Returns [PlayerErrors.filterNotFound] when the filter is not active and
  /// [PlayerErrors.invalidParameter] when [position] is not the index of an
  /// active filter.
  FFI_PLUGIN_EXPORT enum PlayerErrors moveFilter(unsigned int soundHash,
                                                 unsigned int busId,
                                                 enum FilterType filterType,
                                                 int customFilterId,
                                                 int position)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    if (filterType == FilterType::CustomFilter &&
        (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM))
      return invalidParameter;
    if (soundHash == 0 && busId == 0)
      return noThrow([&]
                   { return pin.get()->mFilters.moveFilter(filterType, customFilterId, position); });

    if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      return noThrow([&]
                   { auto lk = pin.get()->lockSounds(); return s->filters->moveFilter(filterType, customFilterId, position); });
    }
    auto *busFilters = pin.get()->findBusData(busId);
    if (busFilters == nullptr)
      return busIdNotFound;
    return noThrow([&]
                 { return busFilters->filters.moveFilter(filterType, customFilterId, position); });
  }

  /// Remove the filter [filterType] from [soundHash]. If [soundHash]==0 the
  /// filter is removed from the global filters.
  ///
  /// [soundHash] the sound to add the filter to.
  /// [busId] the bus to check the filter.
  /// If both [soundHash] and [busId] are =0 this function searches in the global filters.
  /// [filterType] filter to remove.
  /// Returns [PlayerErrors.noError] if no errors.
  FFI_PLUGIN_EXPORT enum PlayerErrors removeFilter(unsigned int soundHash,
                                                   unsigned int busId,
                                                   enum FilterType filterType)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    if (soundHash == 0 && busId == 0)
    {
      if (!pin.get()->mFilters.removeFilter(filterType))
        return filterNotFound;
    }
    else
    {
      if (soundHash != 0)
      {
        auto const s = pin.get()->useSoundByHash(soundHash);
        if (s == nullptr)
          return soundHashNotFound;
        if (auto lk = pin.get()->lockSounds(); !s->filters->removeFilter(filterType))
          return filterNotFound;
      }
      else
      {
        auto *busFilters = pin.get()->findBusData(busId);
        if (busFilters == nullptr)
          return busIdNotFound;
        if (!busFilters->filters.removeFilter(filterType))
          return filterNotFound;
      }
    }

    return PlayerErrors::noError;
  }

  /// The checks the filter fade exports share, on the caller's pinned Player
  /// [p]. [customFilterId] is read only for the custom filter.
  static PlayerErrors checkFilterFadeArgs(Player *p, enum FilterType filterType,
                                          int customFilterId)
  {
    if (p == nullptr || !p->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    if (filterType == FilterType::CustomFilter &&
        (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM))
      return invalidParameter;
    return noError;
  }

  /// [addFilter], or [addCustomFilter] when [filterType] is the custom
  /// filter, with a fade in of [fadeTime] seconds. A filter that is fading
  /// out ([fadeOutFilter]) fades back in instead.
  FFI_PLUGIN_EXPORT enum PlayerErrors addFilterWithFade(
      unsigned int soundHash, unsigned int busId, enum FilterType filterType,
      int customFilterId, int position, double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    const PlayerErrors check = checkFilterFadeArgs(pin.get(), filterType, customFilterId);
    if (check != noError)
      return check;
    if (!std::isfinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    const int id = filterType == FilterType::CustomFilter ? customFilterId : -1;
    if (soundHash == 0 && busId == 0)
      return noThrow([&]
                   { return pin.get()->mFilters.addFilter(filterType, id, position, fadeTime); });

    if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      return noThrow([&]
                   { auto lk = pin.get()->lockSounds(); return s->filters->addFilter(filterType, id, position, fadeTime); });
    }
    auto *busFilters = pin.get()->findBusData(busId);
    if (busFilters == nullptr)
      return busIdNotFound;
    return noThrow([&]
                 { return busFilters->filters.addFilter(filterType, id, position, fadeTime); });
  }

  /// Start the fade out of an active filter over [fadeTime] seconds, before
  /// it is removed (see [getFilterFadeOutState]).
  FFI_PLUGIN_EXPORT enum PlayerErrors fadeOutFilter(
      unsigned int soundHash, unsigned int busId, enum FilterType filterType,
      int customFilterId, double fadeTime)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    const PlayerErrors check = checkFilterFadeArgs(pin.get(), filterType, customFilterId);
    if (check != noError)
      return check;
    if (!std::isfinite(fadeTime) || fadeTime < 0)
      return invalidParameter;
    // A fade is the work of the mixer: while the audio device is not running
    // it would not advance. Nothing is heard then, so the filter is silenced
    // at once.
    if (pin.get()->getAudioDeviceState() != audioDeviceStarted)
      fadeTime = 0;
    if (soundHash == 0 && busId == 0)
      return noThrow([&]
                   { return pin.get()->mFilters.fadeOutFilter(filterType, customFilterId, fadeTime); });

    if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      return noThrow([&]
                   { auto lk = pin.get()->lockSounds(); return s->filters->fadeOutFilter(filterType, customFilterId, fadeTime); });
    }
    auto *busFilters = pin.get()->findBusData(busId);
    if (busFilters == nullptr)
      return busIdNotFound;
    return noThrow([&]
                 { return busFilters->filters.fadeOutFilter(filterType, customFilterId, fadeTime); });
  }

  /// Where the fade out of a filter is: [state] receives 0 (not fading out),
  /// 1 (fading out) or 2 (faded out).
  FFI_PLUGIN_EXPORT enum PlayerErrors getFilterFadeOutState(
      unsigned int soundHash, unsigned int busId, enum FilterType filterType,
      int customFilterId, int *state)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (state != nullptr)
      *state = 0;
    const PlayerErrors check = checkFilterFadeArgs(pin.get(), filterType, customFilterId);
    if (check != noError)
      return check;
    if (state == nullptr)
      return nullPointer;
    if (soundHash == 0 && busId == 0)
      return noThrow([&]
                   { *state = pin.get()->mFilters.getFilterFadeOutState(filterType, customFilterId); return noError; });

    if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      return noThrow([&]
                   { auto lk = pin.get()->lockSounds(); *state = s->filters->getFilterFadeOutState(filterType, customFilterId); return noError; });
    }
    auto *busFilters = pin.get()->findBusData(busId);
    if (busFilters == nullptr)
      return busIdNotFound;
    return noThrow([&]
                 { *state = busFilters->filters.getFilterFadeOutState(filterType, customFilterId); return noError; });
  }

  /// Set the effect parameter with id [attributeId]
  /// of [filterType] with [value] value.
  ///
  /// [handle] the handle to set the filter to. If equal to 0, the filter is applyed globally.
  /// [busId] the bus to set the filter to.
  /// If both [handle] and [busId] are =0 this function sets the global filters.
  /// [filterType] filter to modify a param.
  /// [attributeId] the attribute id of the filter to modify.
  /// [value] the value to set the attribute to.
  ///
  /// Returns [PlayerErrors.noError] if no errors.
  FFI_PLUGIN_EXPORT enum PlayerErrors setFilterParams(unsigned int handle,
                                                      unsigned int busId,
                                                      enum FilterType filterType,
                                                      int attributeId,
                                                      float value)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    const PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    if (!allFinite(value))
      return invalidParameter;
    return filters->setFilterParams(target, filterType, attributeId, value);
  }

  /// Get the effect parameter with id [attributeId] of [filterType].
  ///
  /// [handle] the handle to get the filter to. If equal to 0, it gets the global
  /// filter.
  /// [busId] the bus to check the filter.
  /// If both [handle] and [busId] are =0 this function searches in the global filters.
  /// [filterType] filter to modify a param. The value of the param is stored
  /// in [filterValue]. Returns [PlayerErrors.filterNotFound] if the filter
  /// is not active, and [PlayerErrors.filterParameterGetError] if the value
  /// is NaN or infinite.
  FFI_PLUGIN_EXPORT enum PlayerErrors getFilterParams(unsigned int handle,
                                                      unsigned int busId,
                                                      enum FilterType filterType,
                                                      int attributeId,
                                                      float *filterValue)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (filterValue != nullptr)
      *filterValue = 9999.0f;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (filterValue == nullptr)
      return nullPointer;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    e = filters->getFilterParams(target, filterType, attributeId, filterValue);
    if (e != noError)
      return e;
    // Zero is a valid parameter value (a completely dry filter, say); only a
    // NaN or infinite one is an error.
    if (!isfinite(*filterValue))
      return filterParameterGetError;
    return noError;
  }

  /// Fades a parameter of a filter.
  ///
  /// [handle] the handle of the voice to apply the fade. If equal to 0, it fades
  /// the global filter.
  /// [busId] the bus to check the filter.
  /// If both [handle] and [busId] are =0 this function searches in the global filters.
  /// [filterType] filter to modify a param.
  /// [attributeId] the attribute index to fade.
  /// [to] value the attribute should go in [time] duration. Outside the range
  /// of the attribute it is brought to its nearest limit.
  /// [time] the fade slope duration. Returns [PlayerErrors.noError] if
  /// no errors.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  fadeFilterParameter(unsigned int handle, unsigned int busId, enum FilterType filterType,
                      int attributeId, float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    const PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    if (!allFinite(to, time))
      return invalidParameter;
    return filters->fadeFilterParameter(target, filterType, attributeId, to,
                                        time);
  }

  /// Oscillate a parameter of a filter.
  ///
  /// [handle] the handle of the voice to apply the fade. If equal to 0, it fades
  /// the global filter.
  /// [busId] the bus to check the filter.
  /// If both [handle] and [busId] are =0 this function searches in the global filters.
  /// [filterType] filter to modify a param.
  /// [attributeId] the attribute index to fade.
  /// [from] the starting value the attribute sould start to oscillate.
  /// [to] the ending value the attribute sould end to oscillate.
  /// Outside the range of the attribute they are brought to its nearest limit.
  /// [time] the fade slope duration.
  /// Returns [PlayerErrors.noError] if no errors.
  FFI_PLUGIN_EXPORT enum PlayerErrors
  oscillateFilterParameter(unsigned int handle, unsigned int busId, enum FilterType filterType,
                           int attributeId, float from, float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (!isValidFilterType(filterType))
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    const PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    if (!allFinite(from, to, time))
      return invalidParameter;
    return filters->oscillateFilterParameter(target, filterType, attributeId,
                                             from, to, time);
  }

  /////////////////////////////////////////
  /// Real-time PCM streaming & Custom DSP
  /////////////////////////////////////////

  // The realtime stream exports are called from feeder isolates, so each one
  // pins the Player for its whole call (see PlayerLease).

  FFI_PLUGIN_EXPORT enum PlayerErrors
  setRealtimeStream(unsigned int *hash, unsigned int sampleRate,
                    unsigned int channels, int format,
                    unsigned int bufferCapacityFrames,
                    unsigned int historyFrames)
  {
    if (hash != nullptr)
      *hash = 0;
    PlayerLease p;
    if (!p)
      return backendNotInited;
    if (hash == nullptr)
      return nullPointer;
    // The format travels as a plain integer.
    if (format < BufferType::PCM_F32LE || format > BufferType::PCM_F32LE_PLANAR)
      return invalidParameter;
    return noThrow([&]
                   { return p->setRealtimeStream(
                         *hash, sampleRate, channels,
                         static_cast<BufferType>(format),
                         bufferCapacityFrames, historyFrames); });
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors resetRealtimeStream(unsigned int hash)
  {
    PlayerLease p;
    if (!p)
      return backendNotInited;
    return noThrow([&]
                   { return p->resetRealtimeStream(hash); });
  }

  FFI_PLUGIN_EXPORT unsigned int
  pushRealtimeFloat32(unsigned int hash, const float *data,
                      unsigned int numFrames, unsigned int numSamples)
  {
    PlayerLease p;
    return p ? p->pushRealtimeFloat32(hash, data, numFrames, numSamples) : 0;
  }

  FFI_PLUGIN_EXPORT unsigned int
  pushRealtimeInt16(unsigned int hash, const int16_t *data,
                    unsigned int numFrames, unsigned int numSamples)
  {
    PlayerLease p;
    return p ? p->pushRealtimeInt16(hash, data, numFrames, numSamples) : 0;
  }

  FFI_PLUGIN_EXPORT unsigned int
  pushRealtimeClockedFloat32(unsigned int hash, double soundTime,
                             const float *data, unsigned int numFrames,
                             unsigned int numSamples)
  {
    PlayerLease p;
    return p ? p->pushRealtimeClockedFloat32(hash, soundTime, data, numFrames,
                                             numSamples)
             : 0;
  }

  FFI_PLUGIN_EXPORT unsigned int
  pushRealtimeScheduledFloat32(unsigned int hash, double engineTime,
                               const float *data, unsigned int numFrames,
                               unsigned int numSamples)
  {
    PlayerLease p;
    return p ? p->pushRealtimeScheduledFloat32(hash, engineTime, data,
                                               numFrames, numSamples)
             : 0;
  }

  FFI_PLUGIN_EXPORT unsigned int getRealtimeAvailableToRead(unsigned int hash)
  {
    PlayerLease p;
    return p ? p->getRealtimeAvailableToRead(hash) : 0;
  }

  FFI_PLUGIN_EXPORT unsigned int getRealtimeAvailableToWrite(unsigned int hash)
  {
    PlayerLease p;
    return p ? p->getRealtimeAvailableToWrite(hash) : 0;
  }

  FFI_PLUGIN_EXPORT unsigned int getRealtimeUnderrunCount(unsigned int hash)
  {
    PlayerLease p;
    return p ? p->getRealtimeUnderrunCount(hash) : 0;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors createCustomAudioSource(
      unsigned int *hash, unsigned int sampleRate, unsigned int channels,
      SoLoudSourceDspCallback_t callback, void *userData,
      SoLoudSourceInstanceLifecycleCallback_t lifecycleCallback,
      bool singleInstance, const char *webJsCallbackName,
      bool mustTickWhenInaudible, bool killWhenInaudible)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (hash != nullptr)
      *hash = 0;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (hash == nullptr)
      return nullPointer;
    return noThrow([&]
                   { return pin.get()->createCustomAudioSource(
        *hash, sampleRate, channels, callback, userData, lifecycleCallback,
        singleInstance, webJsCallbackName, mustTickWhenInaudible,
        killWhenInaudible); });
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  addCustomFilter(unsigned int soundHash, unsigned int busId,
                  int customFilterId, int position)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    if (soundHash == 0 && busId == 0)
      return noThrow([&]
                   { return pin.get()->mFilters.addFilter(FilterType::CustomFilter,
                                              customFilterId, position); });

    if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      return noThrow([&]
                   { auto lk = pin.get()->lockSounds(); return s->filters->addFilter(FilterType::CustomFilter, customFilterId, position); });
    }
    else
    {
      auto *busFilters = pin.get()->findBusData(busId);
      if (busFilters == nullptr)
        return busIdNotFound;
      return noThrow([&]
                   { return busFilters->filters.addFilter(FilterType::CustomFilter,
                                           customFilterId, position); });
    }
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  removeCustomFilter(unsigned int soundHash, unsigned int busId,
                     int customFilterId)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    if (soundHash == 0 && busId == 0)
    {
      if (!pin.get()->mFilters.removeFilter(FilterType::CustomFilter,
                                               customFilterId))
        return filterNotFound;
    }
    else if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      if (auto lk = pin.get()->lockSounds(); !s->filters->removeFilter(FilterType::CustomFilter, customFilterId))
        return filterNotFound;
    }
    else
    {
      auto *busFilters = pin.get()->findBusData(busId);
      if (busFilters == nullptr)
        return busIdNotFound;
      if (!busFilters->filters.removeFilter(FilterType::CustomFilter,
                                            customFilterId))
        return filterNotFound;
    }
    return PlayerErrors::noError;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  isCustomFilterActive(unsigned int soundHash, unsigned int busId,
                       int customFilterId, int *index)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (index != nullptr)
      *index = -1;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (index == nullptr)
      return nullPointer;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;

    if (soundHash == 0 && busId == 0)
    {
      *index = pin.get()->mFilters.isFilterActive(FilterType::CustomFilter,
                                                  customFilterId);
    }
    else if (soundHash != 0)
    {
      auto const s = pin.get()->useSoundByHash(soundHash);
      if (s == nullptr)
        return soundHashNotFound;
      *index =
          s->filters->isFilterActive(FilterType::CustomFilter, customFilterId);
    }
    else
    {
      auto *busData = pin.get()->findBusData(busId);
      if (busData == nullptr)
        return busIdNotFound;
      *index = busData->filters.isFilterActive(FilterType::CustomFilter,
                                               customFilterId);
    }
    return noError;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors setCustomFilterCallback(
      unsigned int soundHash, unsigned int busId, int customFilterId,
      SoLoudFilterDspCallback_t callback, void *userData,
      unsigned int numParams, const char *webJsCallbackName)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;

    Filters *targetFilters = nullptr;
    // Pins the sound while its filters are used (see Player::SoundUse).
    Player::SoundUse sound;
    if (soundHash == 0 && busId == 0)
    {
      targetFilters = &pin.get()->mFilters;
    }
    else if (soundHash != 0)
    {
      sound = pin.get()->useSoundByHash(soundHash);
      if (sound == nullptr)
        return soundHashNotFound;
      targetFilters = sound->filters.get();
    }
    else
    {
      auto *busData = pin.get()->findBusData(busId);
      if (busData == nullptr)
        return busIdNotFound;
      targetFilters = &busData->filters;
    }

    SoLoud::CustomFilter *cf =
        targetFilters->getOrCreateCustomFilter(customFilterId);
    if (cf == nullptr)
      return filterNotFound;

    // A global custom filter runs in the device callback under the global
    // filter lock, a voice or bus one under the audio mutex: hold both.
    if (pin.get() != nullptr && pin.get()->isInited())
    {
      pin.get()->soloud.lockAudioMutex_internal();
      pin.get()->soloud.lockGlobalFilters_internal();
    }
    cf->setCallback(callback, userData, numParams);
    cf->setWebJsCallbackName(webJsCallbackName);
    if (pin.get() != nullptr && pin.get()->isInited())
    {
      pin.get()->soloud.unlockGlobalFilters_internal();
      pin.get()->soloud.unlockAudioMutex_internal();
    }
    return noError;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors setCustomFilterParamDefinition(
      unsigned int soundHash, unsigned int busId, int customFilterId,
      unsigned int paramIndex, const char *name, float minVal, float maxVal,
      float defaultVal)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    if (paramIndex >= SoLoud::CustomFilter::kMaxParams)
      return invalidParameter;

    Filters *targetFilters = nullptr;
    // Pins the sound while its filters are used (see Player::SoundUse).
    Player::SoundUse sound;
    if (soundHash == 0 && busId == 0)
    {
      targetFilters = &pin.get()->mFilters;
    }
    else if (soundHash != 0)
    {
      sound = pin.get()->useSoundByHash(soundHash);
      if (sound == nullptr)
        return soundHashNotFound;
      targetFilters = sound->filters.get();
    }
    else
    {
      auto *busData = pin.get()->findBusData(busId);
      if (busData == nullptr)
        return busIdNotFound;
      targetFilters = &busData->filters;
    }

    SoLoud::CustomFilter *cf =
        targetFilters->getOrCreateCustomFilter(customFilterId);
    if (cf == nullptr)
      return filterNotFound;

    cf->setParamDefinition(paramIndex, defaultVal, minVal, maxVal, name);
    if (soundHash == 0 &&
        targetFilters->isFilterActive(FilterType::CustomFilter,
                                      customFilterId) >= 0)
    {
      targetFilters->setFilterParams(0, FilterType::CustomFilter,
                                     static_cast<int>(paramIndex), defaultVal,
                                     customFilterId);
    }
    return noError;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  setCustomFilterParams(unsigned int handle, unsigned int busId,
                        int customFilterId, int attributeId, float value)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    const PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    if (!allFinite(value))
      return invalidParameter;
    return filters->setFilterParams(target, FilterType::CustomFilter,
                                    attributeId, value, customFilterId);
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  getCustomFilterParams(unsigned int handle, unsigned int busId,
                        int customFilterId, int attributeId,
                        float *filterValue)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (filterValue != nullptr)
      *filterValue = 9999.0f;
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (filterValue == nullptr)
      return nullPointer;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    e = filters->getFilterParams(target, FilterType::CustomFilter, attributeId,
                                 filterValue, customFilterId);
    if (e != noError)
      return e;
    if (!isfinite(*filterValue))
      return filterParameterGetError;
    return noError;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  fadeCustomFilterParameter(unsigned int handle, unsigned int busId,
                            int customFilterId, int attributeId, float to,
                            float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    const PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    if (!allFinite(to, time))
      return invalidParameter;
    return filters->fadeFilterParameter(target, FilterType::CustomFilter,
                                        attributeId, to, time,
                                        customFilterId);
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors
  oscillateCustomFilterParameter(unsigned int handle, unsigned int busId,
                                 int customFilterId, int attributeId,
                                 float from, float to, float time)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM)
      return invalidParameter;
    Filters *filters = nullptr;
    unsigned int target = 0;
    Player::SoundUse sound;
    const PlayerErrors e =
        filterParamTarget(pin.get(), handle, busId, filters, target, sound);
    if (e != noError)
      return e;
    if (!allFinite(from, to, time))
      return invalidParameter;
    return filters->oscillateFilterParameter(target, FilterType::CustomFilter,
                                             attributeId, from, to, time,
                                             customFilterId);
  }

  /////////////////////////////////////////
  /// 3D audio methods
  /////////////////////////////////////////

  /// play3d() is the 3d version of the play() call
  ///
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [looping] whether to start the sound in looping state.
  /// [loopingStartAt] If looping is enabled, the loop point is, by default,
  /// the start of the stream. The loop start point can be set with this
  /// parameter.
  /// [handle] pointer to the handle for this new sound
  /// Return the error if any
  FFI_PLUGIN_EXPORT PlayerErrors play3d(unsigned int soundHash, unsigned int busId,
                                        float posX, float posY, float posZ,
                                        float velX, float velY, float velZ,
                                        float volume, bool paused,
                                        bool looping, double loopingStartAt,
                                        unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(posX, posY, posZ, velX, velY, velZ, volume,
                   loopingStartAt))
      return invalidParameter;

    return noThrow([&]
                   { return pin.get()->play3d(
                         soundHash, *handle, busId, posX, posY, posZ, velX,
                         velY, velZ, volume, paused, looping, loopingStartAt,
                         0, -1, -1, 1.0f); });
  }

  /// Play a 3D sound with an optional bounded loop region.
  ///
  /// This additive entry point preserves the ABI of [play3d].
  /// [loopingEndAt] If greater than zero, loop before this time. Zero uses the
  /// natural end of the stream.
  FFI_PLUGIN_EXPORT PlayerErrors play3dWithLoopPoints(
      unsigned int soundHash, unsigned int busId,
      float posX, float posY, float posZ,
      float velX, float velY, float velZ,
      float volume, bool paused, bool looping, double loopingStartAt,
      double loopingEndAt, int loopingStartOffsetAt, int loopingEndOffsetAt, float scale, unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(posX, posY, posZ, velX, velY, velZ, volume,
                   loopingStartAt, loopingEndAt, scale))
      return invalidParameter;

    return noThrow([&]
                   { return pin.get()->play3d(
                         soundHash, *handle, busId, posX, posY, posZ, velX,
                         velY, velZ, volume, paused, looping, loopingStartAt,
                         loopingEndAt, loopingStartOffsetAt,
                         loopingEndOffsetAt, scale); });
  }

  /// [play3dWithLoopPoints] with a fade in, see [playWithFadeIn].
  ///
  /// This additive entry point preserves the ABI of [play3dWithLoopPoints].
  FFI_PLUGIN_EXPORT PlayerErrors play3dWithFadeIn(
      unsigned int soundHash, unsigned int busId,
      float posX, float posY, float posZ,
      float velX, float velY, float velZ,
      float volume, bool paused, bool looping, double loopingStartAt,
      double loopingEndAt, int loopingStartOffsetAt, int loopingEndOffsetAt,
      float scale, double fadeIn, unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(posX, posY, posZ, velX, velY, velZ, volume,
                   loopingStartAt, loopingEndAt, scale, fadeIn) ||
        fadeIn < 0)
      return invalidParameter;

    return noThrow([&]
                   { return pin.get()->play3d(
                         soundHash, *handle, busId, posX, posY, posZ, velX,
                         velY, velZ, volume, paused, looping, loopingStartAt,
                         loopingEndAt, loopingStartOffsetAt,
                         loopingEndOffsetAt, scale, fadeIn); });
  }

  /// play3dClocked() is the 3d version of the playClocked() call.
  ///
  /// Instead of panning like with the "2d" version of the call, the 3d
  /// version requires 3d position and optionally velocity vector. Like its
  /// 2d version, this one delays the start of the sound based on the
  /// [soundTime] parameter, so that firing off sounds rapidly won't cause
  /// the sounds to "clump" together at the start of the next sound buffer.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [soundTime] your app's "physics time", in seconds.
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [volume] 1.0f full volume
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [handle] pointer to the handle for this new sound
  /// Return the error if any and a new [handle] of this sound
  FFI_PLUGIN_EXPORT PlayerErrors play3dClocked(
      unsigned int soundHash, double soundTime, unsigned int busId,
      float posX, float posY, float posZ,
      float velX, float velY, float velZ,
      float volume, float scale, bool looping,
      double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(soundTime, posX, posY, posZ, velX, velY, velZ, volume,
                   scale, loopingStartAt, loopingEndAt))
      return invalidParameter;

    return noThrow([&]
                   { return pin.get()->play3dClocked(
                         soundHash, *handle, soundTime, busId, posX, posY,
                         posZ, velX, velY, velZ, volume, scale, looping,
                         loopingStartAt, loopingEndAt, loopingStartOffsetAt,
                         loopingEndOffsetAt); });
  }

  /// play3dScheduled() is the 3d version of the playScheduled() call.
  ///
  /// Instead of panning like with the "2d" version of the call, the 3d
  /// version requires 3d position and optionally velocity vector. Like its
  /// 2d version, this one starts playing a sound at an absolute engine time
  /// (see [getEngineTime]), with sample accuracy.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [atTime] the absolute engine time, in seconds, at which the sound should start.
  /// [duration] if greater than zero, the sound is automatically stopped at [atTime] + [duration].
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [volume] 1.0f full volume
  /// [scale] relative playback speed multiplier (1.0f = normal speed)
  /// [looping] whether the sound loops upon reaching the end
  /// [loopingStartAt] time position in seconds to restart playback when looping
  /// [loopingEndAt] optional exclusive end point for looping
  /// [loopingStartOffsetAt] Optional exact frame offset to restart looping from (-1 = inactive).
  /// [loopingEndOffsetAt] Optional exact frame offset to loop before (-1 = inactive).
  /// [handle] pointer to the handle for this new sound
  /// Return the error if any and a new [handle] of this sound
  FFI_PLUGIN_EXPORT PlayerErrors play3dScheduled(
      unsigned int soundHash, double atTime, double duration,
      unsigned int busId,
      float posX, float posY, float posZ,
      float velX, float velY, float velZ,
      float volume, float scale, bool looping,
      double loopingStartAt, double loopingEndAt,
      int loopingStartOffsetAt, int loopingEndOffsetAt,
      unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(atTime, duration, posX, posY, posZ, velX, velY, velZ,
                   volume, scale, loopingStartAt, loopingEndAt))
      return invalidParameter;

    return noThrow([&]
                   { return pin.get()->play3dScheduled(
                         soundHash, *handle, atTime, duration, busId, posX,
                         posY, posZ, velX, velY, velZ, volume, scale, looping,
                         loopingStartAt, loopingEndAt, loopingStartOffsetAt,
                         loopingEndOffsetAt); });
  }

  /// play3dRepeating() is the 3d version of the playRepeating() call.
  ///
  /// This additive entry point preserves the ABI of [play3dClocked] and
  /// [play3dScheduled], whose parameters it takes except the looping ones.
  /// Every pass sounds from the position of the voice.
  ///
  /// [soundHash] the unique sound hash of a sound
  /// [clocked] whether [startTime] is on the caller's clock, as the `soundTime`
  /// of [play3dClocked], or on the engine clock, as the `atTime` of
  /// [play3dScheduled].
  /// [startTime] when the first pass starts, in seconds.
  /// [duration] with [clocked] false and greater than zero, the voice is
  /// stopped at [startTime] + [duration].
  /// [repeatEvery] the time from the start of a pass to the start of the
  /// next, in seconds.
  /// [busId] the bus ID to play the sound on. 0 means the main engine.
  /// [posX], [posY], [posZ] are the audio source position coordinates.
  /// [velX], [velY], [velZ] are the audio source velocity.
  /// [volume] 1.0f full volume
  /// [scale] relative playback speed multiplier (1.0f = normal speed)
  /// [handle] pointer to the handle for this new sound
  /// Return the errors of [playRepeating] and a new [handle] of this sound.
  FFI_PLUGIN_EXPORT enum PlayerErrors play3dRepeating(
      unsigned int soundHash, bool clocked, double startTime, double duration,
      double repeatEvery, unsigned int busId, float posX, float posY,
      float posZ, float velX, float velY, float velZ, float volume,
      float scale, unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(startTime, duration, repeatEvery, posX, posY, posZ, velX, velY,
                   velZ, volume, scale) ||
        !(repeatEvery > 0))
      return invalidParameter;
    return noThrow([&]
                   { return clocked
                                ? pin.get()->play3dClocked(
                                      soundHash, *handle, startTime, busId, posX,
                                      posY, posZ, velX, velY, velZ, volume,
                                      scale, false, 0.0, 0.0, -1, -1,
                                      repeatEvery)
                                : pin.get()->play3dScheduled(
                                      soundHash, *handle, startTime, duration,
                                      busId, posX, posY, posZ, velX, velY,
                                      velZ, volume, scale, false, 0.0, 0.0,
                                      -1, -1, repeatEvery); });
  }

  /// [play3dWithFadeIn] for a voice that keeps its pitch when its speed
  /// changes, from its first sample, as with [setPreservePitch] right before
  /// it: see [playWithPreservePitch].
  ///
  /// This additive entry point preserves the ABI of [play3d],
  /// [play3dWithLoopPoints] and [play3dWithFadeIn].
  FFI_PLUGIN_EXPORT PlayerErrors play3dWithPreservePitch(
      unsigned int soundHash, unsigned int busId,
      float posX, float posY, float posZ,
      float velX, float velY, float velZ,
      float volume, bool paused, bool looping, double loopingStartAt,
      double loopingEndAt, int loopingStartOffsetAt, int loopingEndOffsetAt,
      float scale, double fadeIn, int preservePitch, unsigned int *handle,
      unsigned int *preservesPitch)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (preservesPitch != nullptr)
      *preservesPitch = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr || preservesPitch == nullptr)
      return nullPointer;
    if (!allFinite(posX, posY, posZ, velX, velY, velZ, volume,
                   loopingStartAt, loopingEndAt, scale, fadeIn) ||
        fadeIn < 0 ||
        (preservePitch != PRESERVE_PITCH_SPEECH &&
         preservePitch != PRESERVE_PITCH_MUSIC))
      return invalidParameter;

    return noThrow([&]
                   {
                     bool preserves = false;
                     const PlayerErrors e = pin.get()->play3d(
                         soundHash, *handle, busId, posX, posY, posZ, velX,
                         velY, velZ, volume, paused, looping, loopingStartAt,
                         loopingEndAt, loopingStartOffsetAt,
                         loopingEndOffsetAt, scale, fadeIn, preservePitch,
                         &preserves);
                     *preservesPitch = preserves ? 1 : 0;
                     return e; });
  }

  /// [play3dClocked], [play3dScheduled] or [play3dRepeating] for a voice that
  /// keeps its pitch when its speed changes, from its first sample: the 3d
  /// version of [playTimedWithPreservePitch], whose parameters it takes.
  ///
  /// This additive entry point preserves the ABI of those three.
  FFI_PLUGIN_EXPORT PlayerErrors play3dTimedWithPreservePitch(
      unsigned int soundHash, bool clocked, double startTime, double duration,
      unsigned int busId, float posX, float posY, float posZ, float velX,
      float velY, float velZ, float volume, float scale, bool looping,
      double loopingStartAt, double loopingEndAt, int loopingStartOffsetAt,
      int loopingEndOffsetAt, double repeatEvery, int preservePitch,
      unsigned int *handle, unsigned int *preservesPitch)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (handle != nullptr)
      *handle = 0;
    if (preservesPitch != nullptr)
      *preservesPitch = 0;
    if (pin.get() == nullptr || !pin.get()->isInited() ||
        pin.get()->getSoundsCount() == 0)
      return backendNotInited;
    if (handle == nullptr || preservesPitch == nullptr)
      return nullPointer;
    if (!allFinite(startTime, duration, posX, posY, posZ, velX, velY, velZ,
                   volume, scale, loopingStartAt, loopingEndAt, repeatEvery) ||
        repeatEvery < 0 ||
        (preservePitch != PRESERVE_PITCH_SPEECH &&
         preservePitch != PRESERVE_PITCH_MUSIC))
      return invalidParameter;

    return noThrow([&]
                   {
                     bool preserves = false;
                     const PlayerErrors e = clocked
                         ? pin.get()->play3dClocked(
                               soundHash, *handle, startTime, busId, posX,
                               posY, posZ, velX, velY, velZ, volume, scale,
                               looping, loopingStartAt, loopingEndAt,
                               loopingStartOffsetAt, loopingEndOffsetAt,
                               repeatEvery, preservePitch, &preserves)
                         : pin.get()->play3dScheduled(
                               soundHash, *handle, startTime, duration, busId,
                               posX, posY, posZ, velX, velY, velZ, volume,
                               scale, looping, loopingStartAt, loopingEndAt,
                               loopingStartOffsetAt, loopingEndOffsetAt,
                               repeatEvery, 0.0, preservePitch, &preserves);
                     *preservesPitch = preserves ? 1 : 0;
                     return e; });
  }

  /// You can set and get the current value of the speed of
  /// sound width the get3dSoundSpeed() and set3dSoundSpeed() functions.
  /// The speed of sound is used to calculate doppler effects in
  /// addition to the distance delay.

  /// Since SoLoud has no knowledge of the scale of your coordinates,
  /// you may need to adjust the speed of sound for these effects
  /// to work correctly. The default value is 343, which assumes
  /// that your world coordinates are in meters (where 1 unit is 1 meter),
  /// and that the environment is dry air at around 20 degrees Celsius.
  FFI_PLUGIN_EXPORT void set3dSoundSpeed(float speed)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(speed))
      return;
    pin.get()->set3dSoundSpeed(speed);
    pin.get()->autoUpdate3dAudio();
  }

  /// Get the sound speed
  FFI_PLUGIN_EXPORT float get3dSoundSpeed()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0.0f;
    return pin.get()->get3dSoundSpeed();
  }

  /// You can set the position, at-vector, up-vector and velocity
  /// parameters of the 3d audio listener with one call
  FFI_PLUGIN_EXPORT void
  set3dListenerParameters(float posX, float posY, float posZ, float atX,
                          float atY, float atZ, float upX, float upY, float upZ,
                          float velocityX, float velocityY, float velocityZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(posX, posY, posZ, atX, atY, atZ, upX, upY, upZ, velocityX,
                   velocityY, velocityZ))
      return;
    pin.get()->set3dListenerParameters(posX, posY, posZ, atX, atY, atZ, upX,
                                          upY, upZ, velocityX, velocityY,
                                          velocityZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the position parameter of the 3d audio listener
  FFI_PLUGIN_EXPORT void set3dListenerPosition(float posX, float posY,
                                               float posZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(posX, posY, posZ))
      return;
    pin.get()->set3dListenerPosition(posX, posY, posZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the "at" vector parameter of the 3d audio listener
  FFI_PLUGIN_EXPORT void set3dListenerAt(float atX, float atY, float atZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(atX, atY, atZ))
      return;
    pin.get()->set3dListenerAt(atX, atY, atZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the "up" vector parameter of the 3d audio listener
  FFI_PLUGIN_EXPORT void set3dListenerUp(float upX, float upY, float upZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(upX, upY, upZ))
      return;
    pin.get()->set3dListenerUp(upX, upY, upZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the listener's velocity vector parameter
  FFI_PLUGIN_EXPORT void set3dListenerVelocity(float velocityX, float velocityY,
                                               float velocityZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(velocityX, velocityY, velocityZ))
      return;
    pin.get()->set3dListenerVelocity(velocityX, velocityY, velocityZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the position and velocity parameters of a live
  /// 3d audio source with one call
  FFI_PLUGIN_EXPORT void set3dSourceParameters(unsigned int handle, float posX,
                                               float posY, float posZ,
                                               float velocityX, float velocityY,
                                               float velocityZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(posX, posY, posZ, velocityX, velocityY, velocityZ))
      return;
    pin.get()->set3dSourceParameters(handle, posX, posY, posZ, velocityX,
                                        velocityY, velocityZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the position parameters of a live 3d audio source
  FFI_PLUGIN_EXPORT void set3dSourcePosition(unsigned int handle, float posX,
                                             float posY, float posZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(posX, posY, posZ))
      return;
    pin.get()->set3dSourcePosition(handle, posX, posY, posZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the velocity parameters of a live 3d audio source
  FFI_PLUGIN_EXPORT void set3dSourceVelocity(unsigned int handle, float velocityX,
                                             float velocityY, float velocityZ)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(velocityX, velocityY, velocityZ))
      return;
    pin.get()->set3dSourceVelocity(handle, velocityX, velocityY, velocityZ);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can set the minimum and maximum distance parameters
  /// of a live 3d audio source
  FFI_PLUGIN_EXPORT void set3dSourceMinMaxDistance(unsigned int handle,
                                                   float minDistance,
                                                   float maxDistance)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(minDistance, maxDistance))
      return;
    pin.get()->set3dSourceMinMaxDistance(handle, minDistance, maxDistance);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can change the attenuation model and rolloff factor parameters of
  /// a live 3d audio source.
  /// The default values are NO_ATTENUATION and 1.
  ///
  /// NO_ATTENUATION 	        No attenuation
  /// INVERSE_DISTANCE 	    Inverse distance attenuation model
  /// LINEAR_DISTANCE 	    Linear distance attenuation model
  /// EXPONENTIAL_DISTANCE 	Exponential distance attenuation model
  FFI_PLUGIN_EXPORT void set3dSourceAttenuation(unsigned int handle,
                                                unsigned int attenuationModel,
                                                float attenuationRolloffFactor)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(attenuationRolloffFactor))
      return;
    pin.get()->set3dSourceAttenuation(handle, attenuationModel,
                                         attenuationRolloffFactor);
    pin.get()->autoUpdate3dAudio();
  }

  /// You can change the doppler factor of a live 3d audio source
  FFI_PLUGIN_EXPORT void set3dSourceDopplerFactor(unsigned int handle,
                                                  float dopplerFactor)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(dopplerFactor))
      return;
    pin.get()->set3dSourceDopplerFactor(handle, dopplerFactor);
    pin.get()->autoUpdate3dAudio();
  }

  /// Set the minimum and maximum distance that every voice started later
  /// from the sound [soundHash] begins with. Voices already playing keep
  /// theirs (see [set3dSourceMinMaxDistance]).
  /// The default values are 1 and 1000000.
  FFI_PLUGIN_EXPORT void set3dDefaultMinMaxDistance(unsigned int soundHash,
                                                    float minDistance,
                                                    float maxDistance)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(minDistance, maxDistance))
      return;
    pin.get()->set3dDefaultMinMaxDistance(soundHash, minDistance,
                                             maxDistance);
  }

  /// Set the attenuation model and rolloff factor that every voice started
  /// later from the sound [soundHash] begins with. Voices already playing
  /// keep theirs (see [set3dSourceAttenuation]).
  /// The default values are NO_ATTENUATION and 1.
  FFI_PLUGIN_EXPORT void set3dDefaultAttenuation(
      unsigned int soundHash, unsigned int attenuationModel,
      float attenuationRolloffFactor)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(attenuationRolloffFactor))
      return;
    pin.get()->set3dDefaultAttenuation(soundHash, attenuationModel,
                                          attenuationRolloffFactor);
  }

  /// Set the doppler factor that every voice started later from the sound
  /// [soundHash] begins with. Voices already playing keep theirs (see
  /// [set3dSourceDopplerFactor]). The default value is 1.
  FFI_PLUGIN_EXPORT void set3dDefaultDopplerFactor(unsigned int soundHash,
                                                   float dopplerFactor)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    if (!allFinite(dopplerFactor))
      return;
    pin.get()->set3dDefaultDopplerFactor(soundHash, dopplerFactor);
  }

  /// Enable or disable the automatic 3D update. By default every 3D setter
  /// (listener, source, sound speed) recomputes the 3D state of all the 3D
  /// voices before it returns. With many moving sources that is one full
  /// pass per call. When disabled the setters only store their values and
  /// [update3dAudio] applies all of them in one pass.
  ///
  /// Enabling it again applies the values stored in the meantime.
  /// init() restores the default (enabled).
  FFI_PLUGIN_EXPORT void set3dAutoUpdate(bool enabled)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->set3dAutoUpdate(enabled);
  }

  /// Whether every 3D setter applies its change at once (the default).
  FFI_PLUGIN_EXPORT bool get3dAutoUpdate()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return true;
    return pin.get()->get3dAutoUpdate();
  }

  /// Recompute the 3D state (panning, attenuation, doppler) of all the 3D
  /// voices from the values stored by the 3D setters. Needed only while the
  /// automatic 3D update is disabled with [set3dAutoUpdate].
  FFI_PLUGIN_EXPORT void update3dAudio()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return;
    pin.get()->update3dAudio();
  }

  /////////////////////////////////////////
  /// waveform audio data
  /////////////////////////////////////////

  FFI_PLUGIN_EXPORT enum ReadSamplesErrors
  readSamplesFromFile(const char *filePath, float startTime, float endTime,
                      unsigned long numSamplesNeeded, bool average,
                      float *pSamples)
  {
    return Waveform::readSamples(filePath, nullptr, 0, startTime, endTime,
                                 numSamplesNeeded, average, pSamples);
  }

  FFI_PLUGIN_EXPORT enum ReadSamplesErrors
  readSamplesFromMem(const unsigned char *buffer, unsigned long dataSize,
                     float startTime, float endTime,
                     unsigned long numSamplesNeeded, bool average,
                     float *pSamples)
  {
    return Waveform::readSamples(nullptr, buffer, dataSize, startTime, endTime,
                                 numSamplesNeeded, average, pSamples);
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
  FFI_PLUGIN_EXPORT unsigned int createBus()
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return 0;
    unsigned int busId = 0;
    noThrow([&]
            {
              busId = pin.get()->createBus();
              return noError; });
    return busId;
  }

  /// Destroy a mixing bus by its ID.
  /// Does not stop voices that were playing through the bus.
  FFI_PLUGIN_EXPORT void destroyBus(unsigned int busId)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return;
    pin.get()->destroyBus(busId);
  }

  /// Play the bus itself on the main SoLoud engine so it becomes audible.
  /// You must call this before sounds routed through the bus can be heard.
  ///
  /// [busId] the bus ID returned by createBus.
  /// [volume] playback volume (1.0 = full).
  /// [paused] whether to start paused.
  /// [handle] set to the voice handle of the bus, or 0 on error.
  /// Returns [PlayerErrors.noError] if success, [PlayerErrors.backendNotInited]
  /// if the engine is not initialized, [PlayerErrors.busIdNotFound] if [busId]
  /// is unknown, [PlayerErrors.failedToStartPlayback] if no voice could be
  /// created for the bus. When [paused] is false the output device is started
  /// asynchronously after the bus voice exists, so this never reports
  /// [PlayerErrors.audioDeviceFailedToStart].
  ///
  /// Note: to play a sound through a bus, the play() function is used with the
  /// bus ID as an argument. See play() for more information.
  FFI_PLUGIN_EXPORT enum PlayerErrors busPlayOnEngine(unsigned int busId,
                                                      float volume, bool paused,
                                                      unsigned int *handle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    // Zero it before the guard below: `Player::busPlayOnEngine()` always sets
    // it, but this early return would otherwise leave the caller's buffer
    // untouched. On the web that buffer comes from `_malloc()`, which does not
    // zero, so Dart would read uninitialized memory as a handle.
    if (handle != nullptr)
      *handle = 0;
    if (pin.get() == nullptr)
      return backendNotInited;
    if (handle == nullptr)
      return nullPointer;
    if (!allFinite(volume))
      return invalidParameter;
    return noThrow([&]
                   { return pin.get()->busPlayOnEngine(busId, volume,
                                                          paused, *handle); });
  }

  /// Set the number of output channels for the bus (default is 2 = stereo).
  /// A running visualization of the bus restarts for the new count, or is
  /// disabled if the channel it was set to no longer exists.
  ///
  /// [busId] the bus ID.
  /// [channels] number of channels (1 = mono, 2 = stereo, etc.).
  FFI_PLUGIN_EXPORT int busSetChannels(unsigned int busId,
                                       unsigned int channels)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return -1;
    return pin.get()->busSetChannels(busId, channels);
  }

  /// Enable or disable visualization for this bus. Its packets go to the
  /// visualization callback with the bus ID as source.
  ///
  /// The data is what is mixed into the bus, before the bus's own filters,
  /// volume and pan. Nothing is sent while nothing is mixed through the bus.
  ///
  /// [busId] the bus ID.
  /// [enabled] enable or disable it
  /// [windowSize] power of two from 128 to 8192 (default 256)
  /// [kind] 0: wave, 1: FFT, 2: wave and FFT
  /// [channel] -1: merged mono, -2: all channels, >= 0: specific channel
  /// index, below the bus's channel count
  FFI_PLUGIN_EXPORT enum PlayerErrors busSetVisualizationEnabled(
      unsigned int busId, bool enabled, int windowSize, int kind, int channel)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !pin.get()->isInited())
      return backendNotInited;
    // The kind travels as a plain integer.
    if (kind < VISUALIZATION_WAVE || kind > VISUALIZATION_WAVE_AND_FFT)
      return invalidParameter;
    Analyzer::setDataCallback(dispatchVisualizationToDart);
    return noThrow([&]
                   { return pin.get()->busSetVisualizationEnabled(
        busId, enabled, windowSize, static_cast<VisualizationKind>(kind),
        channel); });
  }

  /// Get the visualization state of this bus.
  ///
  /// [busId] the bus ID.
  /// Return 1 if enabled.
  FFI_PLUGIN_EXPORT int busGetVisualizationEnabled(unsigned int busId)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return 0;
    return pin.get()->busIsVisualizationEnabled(busId) ? 1 : 0;
  }

  /// Smooth the FFT data of this bus with factors of its own, in place of
  /// the ones of [setFftSmoothing], which the bus no longer follows. They
  /// are kept while the bus exists, with its visualization enabled or not.
  ///
  /// [busId] the bus ID. An unknown one is ignored.
  /// [smooth] is the factor for a bin that falls (the decay), [attack] the
  /// factor for a bin that rises. Both must be in the [0.0 ~ 1.0] range.
  /// 0 = no smooth
  /// 1 = full smooth
  FFI_PLUGIN_EXPORT void busSetFftSmoothing(unsigned int busId, float smooth,
                                            float attack)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr || !allFinite(smooth, attack))
      return;
    pin.get()->busSetFftSmoothing(busId, smooth, attack);
  }

  /// Make the FFT data of this bus follow [setFftSmoothing] again.
  ///
  /// [busId] the bus ID. An unknown one is ignored.
  FFI_PLUGIN_EXPORT void busResetFftSmoothing(unsigned int busId)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return;
    pin.get()->busResetFftSmoothing(busId);
  }

  /// Get the approximate output volume for a specific channel of this bus.
  /// Useful for VU meters or level indicators.
  /// Bus visualization must be enabled first: this is the peak of the channel
  /// over the latest analyzed window.
  ///
  /// [busId] the bus ID.
  /// [channel] the output channel index (0 = left, 1 = right, etc.).
  /// Returns the approximate volume, or 0 if the bus is not found.
  FFI_PLUGIN_EXPORT float busGetApproximateVolume(unsigned int busId,
                                                  unsigned int channel)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return 0.0f;
    return pin.get()->busGetApproximateVolume(busId, channel);
  }

  /// Move a live voice (identified by its handle) into this bus.
  /// The voice will be reparented so it plays through the bus.
  /// Useful for dynamically routing sounds in/out of filtered busses.
  /// Does nothing while the bus is not playing.
  ///
  /// [busId] the bus ID.
  /// [voiceHandle] handle of the voice to annex.
  FFI_PLUGIN_EXPORT void busAnnexSound(unsigned int busId,
                                       unsigned int voiceHandle)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return;
    pin.get()->busAnnexSound(busId, voiceHandle);
  }

  /// Get the number of voices currently playing through this bus.
  ///
  /// [busId] the bus ID.
  /// Returns the active voice count, or 0 if the bus is not found.
  FFI_PLUGIN_EXPORT unsigned int busGetActiveVoiceCount(unsigned int busId)
  {
    const PlayerPin pin(PlayerPinKind::operation);
    if (pin.get() == nullptr)
      return 0;
    return pin.get()->busGetActiveVoiceCount(busId);
  }

  /////////////////////////////////////////
  /// VST3 Plugin Hosting API
  /////////////////////////////////////////

#ifdef SOLOUD_ENABLE_VST3

  static char *duplicateCString(const std::string &str)
  {
    char *buf = static_cast<char *>(malloc(str.size() + 1));
    if (buf != nullptr)
    {
      memcpy(buf, str.c_str(), str.size() + 1);
    }
    return buf;
  }

  static void copyToFixedBuffer(const std::string &src, char *dst, int dstLen)
  {
    if (dst == nullptr || dstLen <= 0)
      return;
    const size_t copyLen =
        std::min<size_t>(src.size(), static_cast<size_t>(dstLen - 1));
    memcpy(dst, src.data(), copyLen);
    dst[copyLen] = '\0';
  }

  FFI_PLUGIN_EXPORT int soloud_vst3IsSupported(void) { return 1; }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3ScanBundle(
      const char *bundlePath, int *outClassCount, char ***outClassUids,
      char ***outClassNames, char ***outSubCategories)
  {
    if (outClassCount != nullptr)
      *outClassCount = 0;
    if (outClassUids != nullptr)
      *outClassUids = nullptr;
    if (outClassNames != nullptr)
      *outClassNames = nullptr;
    if (outSubCategories != nullptr)
      *outSubCategories = nullptr;

    if (bundlePath == nullptr || outClassCount == nullptr ||
        outClassUids == nullptr || outClassNames == nullptr ||
        outSubCategories == nullptr)
    {
      return invalidParameter;
    }

    std::vector<SoLoud::Vst3DiscoveredClass> classes;
    PlayerErrors err =
        SoLoud::Vst3HostManager::instance().scanBundle(bundlePath, classes);
    if (err != noError)
      return err;

    const int count = static_cast<int>(classes.size());
    *outClassCount = count;
    if (count == 0)
      return noError;

    char **uids =
        static_cast<char **>(calloc(static_cast<size_t>(count), sizeof(char *)));
    char **names =
        static_cast<char **>(calloc(static_cast<size_t>(count), sizeof(char *)));
    char **subCats =
        static_cast<char **>(calloc(static_cast<size_t>(count), sizeof(char *)));
    if (uids == nullptr || names == nullptr || subCats == nullptr)
    {
      free(uids);
      free(names);
      free(subCats);
      *outClassCount = 0;
      return outOfMemory;
    }

    for (int i = 0; i < count; ++i)
    {
      uids[i] = duplicateCString(classes[static_cast<size_t>(i)].classUid);
      names[i] = duplicateCString(classes[static_cast<size_t>(i)].name);
      subCats[i] =
          duplicateCString(classes[static_cast<size_t>(i)].subCategories);
    }

    *outClassUids = uids;
    *outClassNames = names;
    *outSubCategories = subCats;
    return noError;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3FreeScanResults(int classCount,
                                                    char **classUids,
                                                    char **classNames,
                                                    char **subCategories)
  {
    for (int i = 0; i < classCount; ++i)
    {
      if (classUids != nullptr)
        free(classUids[i]);
      if (classNames != nullptr)
        free(classNames[i]);
      if (subCategories != nullptr)
        free(subCategories[i]);
    }
    free(classUids);
    free(classNames);
    free(subCategories);
  }

  static void vst3AudioThreadBarrier(void *userData);

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3LoadPlugin(
      const char *bundlePath, const char *classUidHex, unsigned int sampleRate,
      unsigned int maxBlockSize, unsigned int channels, int *outPluginHandle)
  {
    // For the unload at process exit, which may come while the engine mixes.
    SoLoud::Vst3HostManager::instance().setAudioThreadBarrier(
        &vst3AudioThreadBarrier, nullptr);
    return SoLoud::Vst3HostManager::instance().loadPlugin(
        bundlePath, classUidHex, sampleRate, maxBlockSize, channels,
        outPluginHandle);
  }

  /// Audio-thread barrier for VST3 unloading: returns once no mix that may
  /// have loaded a plugin pointer from the lookup table is still running.
  /// Pins the Player only for the barrier itself, never across plugin
  /// shutdown (which can close editor windows).
  ///
  /// Deliberately not a PlayerLease: a lease gives up while a teardown is
  /// in progress, and a barrier must never give up -- the device may still be
  /// mixing until the teardown actually stops it. Waiting for the pin
  /// guarantees one of two outcomes: either this runs before the teardown
  /// and synchronizes with the live mixer, or it waits for the teardown to
  /// finish, by which point the device is stopped and the new Player is not
  /// initialized, so nothing is mixing.
  static void vst3AudioThreadBarrier(void * /*userData*/)
  {
    const PlayerPin pin(PlayerPinKind::operation,
                        PlayerPin::WaitForTeardown::tag);
    Player *p = pin.get();
    if (p != nullptr && p->isInited())
    {
      // Mixing (render worker or device callback) and the post-ring global
      // filters (device callback) each run under their own lock.
      p->soloud.audioThreadBarrier_internal();
    }
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3UnloadPlugin(int pluginHandle)
  {
    return SoLoud::Vst3HostManager::instance().unloadPlugin(
        pluginHandle, &vst3AudioThreadBarrier, nullptr);
  }

  FFI_PLUGIN_EXPORT void *soloud_vst3GetFilterCallbackPtr(void)
  {
    return reinterpret_cast<void *>(&vst3FilterDspCallback);
  }

  FFI_PLUGIN_EXPORT void *soloud_vst3GetSourceCallbackPtr(void)
  {
    return reinterpret_cast<void *>(&vst3SourceDspCallback);
  }

  FFI_PLUGIN_EXPORT void *soloud_vst3GetPluginUserData(int pluginHandle)
  {
    return reinterpret_cast<void *>(static_cast<uintptr_t>(pluginHandle));
  }

  FFI_PLUGIN_EXPORT unsigned int soloud_vst3GetLatencySamples(int pluginHandle)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    return plugin != nullptr ? plugin->getLatencySamples() : 0;
  }

  FFI_PLUGIN_EXPORT int soloud_vst3GetParameterCount(int pluginHandle)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    return plugin != nullptr ? plugin->getParameterCount() : 0;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3GetParameterInfo(
      int pluginHandle, int paramIndex, unsigned int *outParamId,
      char *outTitle, int titleBufferLen, char *outUnits, int unitsBufferLen,
      double *outDefaultNormalized, int *outStepCount, unsigned int *outFlags)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
      return invalidParameter;

    SoLoud::Vst3ParameterMetadata info{};
    if (!plugin->getParameterInfo(paramIndex, info))
      return invalidParameter;

    if (outParamId != nullptr)
      *outParamId = info.paramId;
    copyToFixedBuffer(info.title, outTitle, titleBufferLen);
    copyToFixedBuffer(info.units, outUnits, unitsBufferLen);
    if (outDefaultNormalized != nullptr)
      *outDefaultNormalized = info.defaultNormalized;
    if (outStepCount != nullptr)
      *outStepCount = info.stepCount;
    if (outFlags != nullptr)
      *outFlags = info.flags;
    return noError;
  }

  FFI_PLUGIN_EXPORT double soloud_vst3GetParameterNormalized(
      int pluginHandle, unsigned int paramId, char *outDisplayText,
      int displayBufferLen)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
    {
      copyToFixedBuffer("", outDisplayText, displayBufferLen);
      return 0.0;
    }
    std::string display;
    const double val = plugin->getParameterNormalized(
        paramId,
        (outDisplayText != nullptr && displayBufferLen > 0) ? &display
                                                            : nullptr);
    copyToFixedBuffer(display, outDisplayText, displayBufferLen);
    return val;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3SetParameterNormalized(
      int pluginHandle, unsigned int paramId, double normalizedValue)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
      return invalidParameter;
    return plugin->setParameterNormalized(paramId, normalizedValue)
               ? noError
               : invalidParameter;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3MapSlotParameter(
      int pluginHandle, int customFilterParamIndex, unsigned int vst3ParamId)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
      return invalidParameter;
    return plugin->mapSlotParameter(customFilterParamIndex, vst3ParamId)
               ? noError
               : invalidParameter;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3SetTransport(int pluginHandle, double bpm,
                                                 int timeSigNumerator,
                                                 int timeSigDenominator,
                                                 int isPlaying)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin != nullptr)
    {
      plugin->setTransport(bpm, timeSigNumerator, timeSigDenominator,
                           isPlaying != 0);
    }
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3SendMidiNote(
      int pluginHandle, int isNoteOn, int channel, int pitch, float velocity,
      int sampleOffset)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
      return invalidParameter;
    return plugin->sendMidiNote(isNoteOn != 0, channel, pitch, velocity,
                                sampleOffset)
               ? noError
               : outOfMemory;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3GetState(
      int pluginHandle, unsigned char **outData, unsigned int *outSize)
  {
    if (outData != nullptr)
      *outData = nullptr;
    if (outSize != nullptr)
      *outSize = 0;
    if (outData == nullptr || outSize == nullptr)
      return invalidParameter;

    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
      return invalidParameter;

    std::vector<uint8_t> bytes;
    if (!plugin->getState(bytes))
      return unknownError;

    if (bytes.empty())
      return noError;

    unsigned char *buf = static_cast<unsigned char *>(malloc(bytes.size()));
    if (buf == nullptr)
      return outOfMemory;
    memcpy(buf, bytes.data(), bytes.size());
    *outData = buf;
    *outSize = static_cast<unsigned int>(bytes.size());
    return noError;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3SetState(
      int pluginHandle, const unsigned char *data, unsigned int size)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr || data == nullptr || size == 0)
      return invalidParameter;
    return plugin->setState(data, size) ? noError : unknownError;
  }

  FFI_PLUGIN_EXPORT int soloud_vst3HasEditor(int pluginHandle)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    return (plugin != nullptr && plugin->hasEditor()) ? 1 : 0;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3OpenEditor(
      int pluginHandle, const char *windowTitle)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin == nullptr)
      return invalidParameter;
    return plugin->openEditor(windowTitle) ? noError : unknownError;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3CloseEditor(int pluginHandle)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    if (plugin != nullptr)
      plugin->closeEditor();
  }

  FFI_PLUGIN_EXPORT int soloud_vst3IsEditorOpen(int pluginHandle)
  {
    auto plugin = SoLoud::Vst3HostManager::instance().getPlugin(pluginHandle);
    return (plugin != nullptr && plugin->isEditorOpen()) ? 1 : 0;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3SetParameterEditCallback(
      dartVst3ParameterEditCallback_t callback)
  {
    SoLoud::Vst3HostManager::instance().setParameterEditCallback(callback);
  }

  FFI_PLUGIN_EXPORT void soloud_vst3SetRestartComponentCallback(
      dartVst3RestartComponentCallback_t callback)
  {
    SoLoud::Vst3HostManager::instance().setRestartComponentCallback(callback);
  }

  FFI_PLUGIN_EXPORT void soloud_vst3HostUnloadAll(void)
  {
    SoLoud::Vst3HostManager::instance().setParameterEditCallback(nullptr);
    SoLoud::Vst3HostManager::instance().setRestartComponentCallback(nullptr);
    // Vst3HostUnloadAll() can be called from Dart while audio is playing:
    // the mixer calls into plugins through raw pointers loaded from the
    // lock-free lookup table, so wait for in-flight mixes after the table is
    // cleared and before any plugin is shut down.
    SoLoud::Vst3HostManager::instance().unloadAll(&vst3AudioThreadBarrier,
                                                  nullptr);
  }

#else // !SOLOUD_ENABLE_VST3

  // These functions could be safely removed because the Dart layer already
  // checks isSupported before calling any VST3 function.
  // Leaving them here for now.
  // TODO: remove them in the future.
  FFI_PLUGIN_EXPORT int soloud_vst3IsSupported(void) { return 0; }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3ScanBundle(
      const char * /*bundlePath*/, int *outClassCount, char ***outClassUids,
      char ***outClassNames, char ***outSubCategories)
  {
    if (outClassCount != nullptr)
      *outClassCount = 0;
    if (outClassUids != nullptr)
      *outClassUids = nullptr;
    if (outClassNames != nullptr)
      *outClassNames = nullptr;
    if (outSubCategories != nullptr)
      *outSubCategories = nullptr;
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3FreeScanResults(int /*classCount*/,
                                                    char ** /*classUids*/,
                                                    char ** /*classNames*/,
                                                    char ** /*subCategories*/)
  {
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3LoadPlugin(
      const char * /*bundlePath*/, const char * /*classUidHex*/,
      unsigned int /*sampleRate*/, unsigned int /*maxBlockSize*/,
      unsigned int /*channels*/, int *outPluginHandle)
  {
    if (outPluginHandle != nullptr)
      *outPluginHandle = 0;
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3UnloadPlugin(
      int /*pluginHandle*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT void *soloud_vst3GetFilterCallbackPtr(void)
  {
    return nullptr;
  }

  FFI_PLUGIN_EXPORT void *soloud_vst3GetSourceCallbackPtr(void)
  {
    return nullptr;
  }

  FFI_PLUGIN_EXPORT void *soloud_vst3GetPluginUserData(int /*pluginHandle*/)
  {
    return nullptr;
  }

  FFI_PLUGIN_EXPORT unsigned int soloud_vst3GetLatencySamples(
      int /*pluginHandle*/)
  {
    return 0;
  }

  FFI_PLUGIN_EXPORT int soloud_vst3GetParameterCount(int /*pluginHandle*/)
  {
    return 0;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3GetParameterInfo(
      int /*pluginHandle*/, int /*paramIndex*/, unsigned int * /*outParamId*/,
      char * /*outTitle*/, int /*titleBufferLen*/, char * /*outUnits*/,
      int /*unitsBufferLen*/, double * /*outDefaultNormalized*/,
      int * /*outStepCount*/, unsigned int * /*outFlags*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT double soloud_vst3GetParameterNormalized(
      int /*pluginHandle*/, unsigned int /*paramId*/, char *outDisplayText,
      int displayBufferLen)
  {
    if (outDisplayText != nullptr && displayBufferLen > 0)
      outDisplayText[0] = '\0';
    return 0.0;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3SetParameterNormalized(
      int /*pluginHandle*/, unsigned int /*paramId*/,
      double /*normalizedValue*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3MapSlotParameter(
      int /*pluginHandle*/, int /*customFilterParamIndex*/,
      unsigned int /*vst3ParamId*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3SetTransport(int /*pluginHandle*/,
                                                 double /*bpm*/,
                                                 int /*timeSigNumerator*/,
                                                 int /*timeSigDenominator*/,
                                                 int /*isPlaying*/)
  {
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3SendMidiNote(
      int /*pluginHandle*/, int /*isNoteOn*/, int /*channel*/, int /*pitch*/,
      float /*velocity*/, int /*sampleOffset*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3GetState(
      int /*pluginHandle*/, unsigned char **outData, unsigned int *outSize)
  {
    if (outData != nullptr)
      *outData = nullptr;
    if (outSize != nullptr)
      *outSize = 0;
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3SetState(
      int /*pluginHandle*/, const unsigned char * /*data*/,
      unsigned int /*size*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT int soloud_vst3HasEditor(int /*pluginHandle*/) { return 0; }

  FFI_PLUGIN_EXPORT enum PlayerErrors soloud_vst3OpenEditor(
      int /*pluginHandle*/, const char * /*windowTitle*/)
  {
    return invalidParameter;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3CloseEditor(int /*pluginHandle*/) {}

  FFI_PLUGIN_EXPORT int soloud_vst3IsEditorOpen(int /*pluginHandle*/)
  {
    return 0;
  }

  FFI_PLUGIN_EXPORT void soloud_vst3SetParameterEditCallback(
      dartVst3ParameterEditCallback_t /*callback*/)
  {
  }

  FFI_PLUGIN_EXPORT void soloud_vst3SetRestartComponentCallback(
      dartVst3RestartComponentCallback_t /*callback*/)
  {
  }

  FFI_PLUGIN_EXPORT void soloud_vst3HostUnloadAll(void) {}

#endif // SOLOUD_ENABLE_VST3

#ifdef __cplusplus
}
#endif
