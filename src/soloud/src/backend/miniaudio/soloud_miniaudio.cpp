/*
SoLoud audio engine
Copyright (c) 2013-2020 Jari Komppa

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

1. The origin of this software must not be misrepresented; you must not
claim that you wrote the original software. If you use this software
in a product, an acknowledgment in the product documentation would be
appreciated but is not required.

2. Altered source versions must be plainly marked as such, and must not be
misrepresented as being the original software.

3. This notice may not be removed or altered from any source
distribution.
*/
#include <stdlib.h>

#include "soloud.h"
#include "soloud_internal.h"

#if !defined(_WIN32) && !defined(_WIN64)
#include <unistd.h>
#endif

#ifdef __EMSCRIPTEN__
#include <cstring>
#include <pthread.h>
#include "soloud_thread.h"
#endif

#if !defined(WITH_MINIAUDIO)

namespace SoLoud
{
    result miniaudio_init(SoLoud::Soloud *aSoloud, unsigned int aFlags, unsigned int aSamplerate, unsigned int aBuffer)
    {
        return NOT_IMPLEMENTED;
    }
}

#else

#define MINIAUDIO_IMPLEMENTATION
// // #define MA_NO_NULL
// #define MA_NO_DECODING
// #define MA_NO_WAV
// #define MA_NO_FLAC
// #define MA_NO_MP3
// #define MA_NO_AUTOINITIALIZATION
// #define MA_NO_VORBIS
// #define MA_NO_OPUS
#define MA_NO_MIDI

// Seems that on miniaudio there is still an issue when uninitializing the device
// addressed by this issue: https://github.com/mackron/miniaudio/issues/466
// For me this happens using AAudio on android <= 10 (but not on Samsung Galaxy S9+).
// Disablig AAudio in favor of OpenSL is a workaround to prevent the crash.
// #if defined(__ANDROID__) && (__ANDROID_API__ <= 29)
// #define MA_NO_AAUDIO
// #endif
// #define MA_DEBUG_OUTPUT
#include "miniaudio.h"
// The device's rate converter, a windowed sinc in place of miniaudio's linear
// interpolation, which folds the top of the band into hearing.
#include "soloud_miniaudio_resampler.h"
// Starts and stops of the device that survive a stop it made by itself
// (https://github.com/mackron/miniaudio/issues/1223).
#include "soloud_miniaudio_device_stop.h"
// How the clock of the device stands against the time, for the clocked plays.
#include "soloud_miniaudio_device_clock.h"
#ifdef __ANDROID__
#include <android/api-level.h>
#include "aaudio_timestamp_latency.h"
#include <dlfcn.h>
#include <time.h>
#endif
#if defined(__APPLE__)
#include <TargetConditionals.h>
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE == 1
#import <AVFoundation/AVFoundation.h>
#endif
#endif
#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#endif
#include <math.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <thread>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <atomic>
#include <vector>
#include "soloud_common.h"
#include "../../../../analyzer.h"
#include "../../../../mixeroutput/mixer_output.h"
#include "../../../../device_lifecycle_test_hooks.h"
#if defined(_WIN32) || defined(_WIN64)
#  include <windows.h>
#else
#  include <pthread.h>
#  include <sys/resource.h>
#endif

namespace SoLoud
{
    ma_device gDevice;
    std::atomic<SoLoud::Soloud *> gSoloud{nullptr};
    ma_context context;
    std::atomic<bool> gDeviceStopped{true};

    // Every operation that can initialize, start, stop, uninitialize, or
    // replace gDevice passes through this mutex. It is recursive because some
    // miniaudio backends can deliver notifications inline from an operation.
    static std::recursive_mutex gDeviceOperationMutex;

    // Invocation gate for device notifications.
    //
    // Storing nullptr into gSoloud stops a notification that has not started
    // yet; it does nothing for one that already loaded the pointer and was
    // then preempted. That notification goes on to dereference the Soloud --
    // and, on the interruption branch, the raw Player* held as the callback
    // context -- after teardown has freed both. miniaudio's own uninit does not
    // close the window either, because the load can happen before it.
    //
    // So notifications are admitted, and teardown retires admission and then
    // waits for admitted ones to finish before anything may be destroyed.
    //
    // The same boundary is drawn around a *device* replacement, not only around
    // engine teardown: replacing gDevice retires admission, drains, swaps, and
    // republishes. That is what orders every notification belonging to the old
    // device strictly before the replacement becomes current -- otherwise an
    // interruption admitted against device A could resume after device B had
    // taken its place and stop B because of an event belonging to a device that
    // no longer exists.
    //
    // What this does NOT do is identify the *origin* of a backend event. The
    // generation is assigned when on_notification() runs, not when the backend
    // produced the event, so it cannot recognize an A-event that first enters
    // this function after B is published. Safety there rests on a miniaudio
    // property instead: ma_device_uninit() stops the device and joins the
    // threads its notifications are delivered from, so once the swap above has
    // uninitialized A, A can no longer deliver. Admission is closed for the
    // whole window between uninit(A) and publish(B), so anything arriving in
    // between is refused. If a backend is ever added that can deliver a
    // notification after uninit returns, that assumption breaks and the event
    // needs an identity established at its origin -- a per-device callback
    // context rather than a generation read at dispatch time.
    //
    // Deliberately NOT gDeviceOperationMutex: notifications can be delivered
    // inline from device operations, so blocking on that lock here would need
    // a per-backend deadlock proof. This gate is only ever held for a handful
    // of instructions and never across the dispatch itself.
    static std::mutex gNotificationGateMutex;
    static std::condition_variable gNotificationGateCv;
    static int gNotificationsInFlight = 0;
    // gSoloud is the retirement state: it is written only by
    // publishNotificationTarget() and retireNotificationsAndDrain(), both under
    // gNotificationGateMutex, so "published" and "admitting" are the same
    // condition and cannot drift apart.

    struct NotificationPass
    {
        SoLoud::Soloud *soloud = nullptr;
        bool admitted = false;
    };

    /// Admit a notification and pin the engine it belongs to. A false return
    /// means notifications are retired (teardown owns the engine now) and the
    /// caller must touch nothing.
    static bool admitNotification(NotificationPass *pass)
    {
        std::lock_guard<std::mutex> lock(gNotificationGateMutex);
        SoLoud::Soloud *currentSoloud = gSoloud.load(std::memory_order_acquire);
        if (currentSoloud == nullptr)
            return false;

        ++gNotificationsInFlight;
        pass->soloud = currentSoloud;
        pass->admitted = true;
        return true;
    }

    static void releaseNotification(NotificationPass *pass)
    {
        if (!pass->admitted)
            return;
        pass->admitted = false;
        {
            std::lock_guard<std::mutex> lock(gNotificationGateMutex);
            --gNotificationsInFlight;
        }
        gNotificationGateCv.notify_all();
    }

    /// RAII wrapper, so no dispatch path can return without releasing.
    struct ScopedNotificationPass
    {
        NotificationPass pass;
        ScopedNotificationPass() { admitNotification(&pass); }
        ~ScopedNotificationPass() { releaseNotification(&pass); }
        ScopedNotificationPass(const ScopedNotificationPass &) = delete;
        ScopedNotificationPass &operator=(const ScopedNotificationPass &) = delete;
        explicit operator bool() const { return pass.admitted; }
        SoLoud::Soloud *operator->() const { return pass.soloud; }
    };

    /// Publish [aSoloud] as the engine notifications belong to, and open
    /// admission. Called once the engine is ready to receive them.
    static void publishNotificationTarget(SoLoud::Soloud *aSoloud)
    {
        std::lock_guard<std::mutex> lock(gNotificationGateMutex);
        gSoloud.store(aSoloud, std::memory_order_release);
    }

    /// Publishes the notification target for the duration of an
    /// initialization and retires it again unless that initialization
    /// commits. miniaudio_init() has several failure returns after the
    /// engine is published but before mBackendCleanupFunc is installed;
    /// without this, those paths would leave admission open on an engine that
    /// has no teardown hook left to close it.
    struct NotificationPublishGuard
    {
        bool committed = false;
        explicit NotificationPublishGuard(SoLoud::Soloud *aSoloud)
        {
            publishNotificationTarget(aSoloud);
        }
        ~NotificationPublishGuard();
        void commit() { committed = true; }
        NotificationPublishGuard(const NotificationPublishGuard &) = delete;
        NotificationPublishGuard &operator=(const NotificationPublishGuard &) = delete;
    };

    /// Close admission and wait for admitted notifications to finish. After
    /// this returns, no notification holds a pointer into the engine, so it
    /// may be torn down and destroyed.
    static void retireNotificationsAndDrain()
    {
        std::unique_lock<std::mutex> lock(gNotificationGateMutex);
        gSoloud.store(nullptr, std::memory_order_release);
        gNotificationGateCv.wait(lock, []
                                 { return gNotificationsInFlight == 0; });
    }

    NotificationPublishGuard::~NotificationPublishGuard()
    {
        if (!committed)
            retireNotificationsAndDrain();
    }

    /// Draws a notification-session boundary around a device replacement.
    ///
    /// Constructing it retires admission and waits out every notification
    /// already inside the old device; destroying it republishes for the
    /// replacement. Nothing belonging to the old device can therefore still be
    /// running once the new one is current -- which is the ordering a bare
    /// generation comparison could never establish, because rejecting a stale
    /// notification after the fact still lets it run concurrently with the
    /// swap.
    ///
    /// Republishes on every exit path, including failed swaps: the engine
    /// object is still alive and must keep receiving notifications, and the
    /// eventual teardown retires it again.
    struct DeviceSessionBoundary
    {
        SoLoud::Soloud *soloud;
        explicit DeviceSessionBoundary(SoLoud::Soloud *aSoloud) : soloud(aSoloud)
        {
            retireNotificationsAndDrain();
        }
        ~DeviceSessionBoundary() { publishNotificationTarget(soloud); }
        DeviceSessionBoundary(const DeviceSessionBoundary &) = delete;
        DeviceSessionBoundary &operator=(const DeviceSessionBoundary &) = delete;
    };
    
    // Selects the miniaudio performance profile used when (re)initializing the
    // device. Low-latency (the historical default) maps to AAudio's
    // PERFORMANCE_MODE_LOW_LATENCY / MMAP path on Android; that path can't be
    // captured by system screen recorders and leaves little callback headroom
    // for CPU-heavy filters. When this is false, the conservative (legacy
    // mixer) profile is used instead. Defined outside the WITH_MINIAUDIO guard
    // so the setter symbol always exists for the C bindings to call.
    static std::atomic<bool> gMiniaudioLowLatency{true};

    // Android (AAudio) stream attributes applied when low-latency is disabled.
    // Default to media/music (sensible for a media app, and capturable). When
    // the app wants to own AudioAttributes externally (e.g. via the
    // audio_session plugin) we leave usage/contentType unset (`_default`) and
    // let AAudio pick its defaults; for voice chat they are voice
    // communication/speech. Stored in globals so the SAME choice is re-applied
    // on device changes (see both call sites) rather than reverting. Defined
    // outside the WITH_MINIAUDIO guard so the setter symbol always exists for
    // the C bindings to call.
    static ma_aaudio_usage gMiniaudioAAudioUsage = ma_aaudio_usage_media;
    static ma_aaudio_content_type gMiniaudioAAudioContentType = ma_aaudio_content_type_music;

    // Forward declarations for functions used in on_notification
    result soloud_miniaudio_pause(SoLoud::Soloud *aSoloud);
    result soloud_miniaudio_resume(SoLoud::Soloud *aSoloud);
    result miniaudio_ensure_thread_device_started();
    static std::atomic<bool> gDeviceStartDeferred{false};
    static std::atomic<bool> gDeviceInitDeferred{false};
    static std::atomic<bool> gDeviceInitialized{false};
    static std::thread* gInitThread = nullptr; // Background thread for device init
    static std::mutex gInitMutex; // Protect device init state
    
    // Configuration to store for deferred initialization
    struct DeferredDeviceConfig {
        ma_device_config config;
        ma_context_config contextConfig;
        bool useContext;
        bool useContextConfig;
    };
    static DeferredDeviceConfig gDeferredConfig;

    // Serialization against miniaudio's AAudio reroute jobs.
    //
    // miniaudio does not reroute an AAudio stream inline. When the stream
    // reports an error (a disconnect, a route change), its error callback posts
    // a job to the context's job thread, and that job later closes gDevice's
    // stream and opens a replacement -- on the job thread, while this file
    // starts, stops, uninitializes and reinitializes the same gDevice from its
    // own. The job's only lock is gDevice.aaudio.rerouteLock, and its only
    // guard against a device going away is gDevice.aaudio.isTearingDown. Both
    // live inside gDevice: ma_device_uninit() destroys the lock and zeroes the
    // flag, and ma_device_init() zeroes both again before recreating the lock.
    // So a reroute that runs across a device replacement is serialized against
    // nothing. It opens a stream on a device that is half torn down or half
    // built, and the stream it replaces, or the one it opens, is left running
    // with nothing tracking it. Two streams then deliver data callbacks into
    // the one ma_device, whose fixed-size callback buffer is not thread safe,
    // or one outlives the buffers it reads, and the process dies in memcpy on
    // an AudioTrack thread.
    //
    // The job thread runs jobs one at a time, in the order they were posted.
    // So a job of our own that blocks keeps every reroute off gDevice until it
    // returns, and each operation on gDevice below holds the job thread that
    // way for its whole duration: a reroute queued before it finishes first,
    // and one queued while it runs (by the stream of a device being
    // initialized, say) runs after it, against a whole device. Which reroutes
    // get queued at all is the other half of this; see gateAAudioStreamError().
    //
    // True while the context has an AAudio job thread to hold. The context
    // outlives ma_context_uninit() with its backend still set, so this is what
    // stops a hold from being posted to a thread that no longer exists. By the
    // time it goes false, no stream is left for the gate to let an error
    // through for (see closeOrphanedDeviceStreams()). Guarded by
    // gDeviceOperationMutex.
    static bool gAAudioJobThreadLive = false;

#if defined(MA_HAS_AAUDIO)
    struct RerouteHoldState
    {
        std::mutex mutex;
        std::condition_variable cv;
        bool holding = false;
        bool released = false;
    };

    static ma_result holdRerouteJobs(ma_job *pJob)
    {
        // Shared with the ScopedRerouteHold that posted this, so whichever of
        // the two is last to touch it frees it.
        auto *posted = reinterpret_cast<std::shared_ptr<RerouteHoldState> *>(
            pJob->data.custom.data0);
        const std::shared_ptr<RerouteHoldState> state = std::move(*posted);
        delete posted;

        std::unique_lock<std::mutex> lock(state->mutex);
        state->holding = true;
        state->cv.notify_all();
        state->cv.wait(lock, [&state] { return state->released; });
        return MA_SUCCESS;
    }
#endif

    /// While alive, no AAudio reroute job runs. Construct it with
    /// gDeviceOperationMutex held, before touching gDevice. A no-op on every
    /// other backend.
    class ScopedRerouteHold
    {
    public:
        ScopedRerouteHold()
        {
#if defined(MA_HAS_AAUDIO)
            if (!gAAudioJobThreadLive)
                return;
            // Reroute jobs dispatch their notifications on the job thread.
            // Nothing reached from there may operate the device (see
            // Soloud::_stateChangedCallback). Should something do so anyway,
            // don't make it hold the thread from itself, which would wait
            // forever.
            if (pthread_equal(pthread_self(), context.aaudio.jobThread.thread))
                return;

            auto state = std::make_shared<RerouteHoldState>();
            ma_job job = ma_job_init(MA_JOB_TYPE_CUSTOM);
            job.data.custom.proc = holdRerouteJobs;
            auto *posted = new std::shared_ptr<RerouteHoldState>(state);
            job.data.custom.data0 = (ma_uintptr)posted;

            // Posting fails only while the queue is full, and the queue drains
            // as the job thread works through it: wait for room, as below for
            // the thread itself. Never go ahead without the hold. Operating on
            // gDevice while a reroute can run is what this exists to prevent,
            // and a queue that full is when one is likeliest to.
            for (int attempts = 1;
                 ma_device_job_thread_post(&context.aaudio.jobThread, &job) !=
                 MA_SUCCESS;
                 attempts++)
            {
                if (attempts == 1000)
                    soloud_platform_log("miniaudio: still waiting for room in "
                                        "the AAudio job queue to hold "
                                        "reroutes\n");
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }

            std::unique_lock<std::mutex> lock(state->mutex);
            state->cv.wait(lock, [&state] { return state->holding; });
            mState = std::move(state);
#endif
        }

        ~ScopedRerouteHold()
        {
#if defined(MA_HAS_AAUDIO)
            if (!mState)
                return;
            // Notified under the lock: the job thread must not see `released`
            // and return, dropping its reference, while this is still using
            // the condition variable.
            std::lock_guard<std::mutex> lock(mState->mutex);
            mState->released = true;
            mState->cv.notify_all();
#endif
        }

        ScopedRerouteHold(const ScopedRerouteHold &) = delete;
        ScopedRerouteHold &operator=(const ScopedRerouteHold &) = delete;

    private:
#if defined(MA_HAS_AAUDIO)
        std::shared_ptr<RerouteHoldState> mState;
#endif
    };

    // The performance profile gDevice was last initialized with. Set before
    // each ma_device_init() of it; a reroute reopens its stream with it.
    static std::atomic<int> gDevicePerformanceProfile{
        ma_performance_profile_low_latency};

#if defined(MA_HAS_AAUDIO)
    // Admission for reroutes.
    //
    // Holding the job thread orders reroutes against our operations, but it
    // cannot stop one being queued for a device that is gone by the time it
    // runs. miniaudio's error callback checks gDevice.aaudio.isTearingDown and
    // then queues a reroute of gDevice, and nothing ties either step to the
    // stream that reported the error:
    //
    // - The check can pass just before an operation marks the device tearing
    //   down and holds the job thread, so the reroute lands behind the hold and
    //   runs after the device has been replaced or removed.
    // - AAudio can report an error after the stream is closed: an idle legacy
    //   stream reports a route change from a binder thread that closing the
    //   stream does not wait for. By then gDevice has either been zeroed,
    //   and miniaudio's callback dereferences its null pContext, or become
    //   the replacement, whose fresh isTearingDown lets the reroute through.
    //
    // Either way a reroute meant for a stream that no longer exists reopens
    // the replacement device, with miniaudio's defaults, or runs against the
    // zeroed one, whose reroute lock was destroyed with it. So these streams'
    // error callbacks go through gateAAudioStreamError(), which only lets an
    // error through for a device stream this context has opened and not
    // closed, and does so under the same lock that closes streams and marks
    // the device tearing down.
    //
    // The AAudio entry points involved are interposed in `context`'s function
    // table, which miniaudio calls through, so miniaudio itself is unchanged.
    static MA_PFN_AAudioStreamBuilder_openStream gOpenAAudioStream;
    static MA_PFN_AAudioStream_close gCloseAAudioStream;
    static MA_PFN_AAudioStreamBuilder_setErrorCallback gSetAAudioErrorCallback;

    static std::mutex gAAudioStreamGate;
    // Guarded by gAAudioStreamGate, as is setting gDevice's isTearingDown:
    // the builders miniaudio has given an error callback, which are the ones
    // building gDevice's streams (the bare streams it opens to probe the
    // default device get none), and the streams those have opened that are
    // not yet closed.
    static std::vector<ma_AAudioStreamBuilder *> gDeviceStreamBuilders;
    static std::vector<ma_AAudioStream *> gOpenDeviceStreams;
    static ma_AAudioStream_errorCallback gMiniaudioErrorCallback = nullptr;

    /// The error callback AAudio calls for this context's streams, in place of
    /// miniaudio's. Not static: the AAudio reroute race test calls it the way
    /// AAudio does.
    void gateAAudioStreamError(ma_AAudioStream *pStream, void *pUserData,
                               ma_aaudio_result_t error)
    {
        // Held across miniaudio's callback, which checks isTearingDown and
        // queues the reroute without blocking: either it has queued it by the
        // time an operation marks the device tearing down -- ahead of that
        // operation's hold, to run first and find the flag set -- or it finds
        // the flag set itself.
        std::lock_guard<std::mutex> lock(gAAudioStreamGate);
        if (std::find(gOpenDeviceStreams.begin(), gOpenDeviceStreams.end(),
                      pStream) == gOpenDeviceStreams.end())
        {
            soloud_platform_log("miniaudio: ignoring AAudio error %d from a "
                                "closed stream\n",
                                error);
            return;
        }
        gMiniaudioErrorCallback(pStream, pUserData, error);
    }

    // Not among the entry points that miniaudio loads.
    typedef int32_t (*GetAAudioBufferSize)(ma_AAudioStream *);
    static GetAAudioBufferSize gGetAAudioBufferSize = nullptr;

    // How much audio fills the buffer of the last device stream opened, in
    // microseconds. 0 if AAudio does not tell. See expect_device_fill().
    static std::atomic<unsigned int> gAAudioBufferUs{0};

    static unsigned int aaudioBufferUs(ma_AAudioStream *pStream)
    {
        const int64_t frames = gGetAAudioBufferSize != nullptr ? gGetAAudioBufferSize(pStream) : 0;
        const int64_t sampleRate =
            ((MA_PFN_AAudioStream_getSampleRate)
                 context.aaudio.AAudioStream_getSampleRate)(pStream);
        return frames > 0 && sampleRate > 0 ? (unsigned int)(frames * 1000000 / sampleRate) : 0;
    }

    static ma_aaudio_result_t openAAudioStream(ma_AAudioStreamBuilder *pBuilder,
                                               ma_AAudioStream **ppStream)
    {
        const ma_aaudio_result_t result = gOpenAAudioStream(pBuilder, ppStream);
        // Not under the lock: a callback of the stream may be waiting for it.
        const unsigned int bufferUs = result == MA_AAUDIO_OK ? aaudioBufferUs(*ppStream) : 0;
        std::lock_guard<std::mutex> lock(gAAudioStreamGate);
        const auto builder = std::find(gDeviceStreamBuilders.begin(),
                                       gDeviceStreamBuilders.end(), pBuilder);
        if (builder == gDeviceStreamBuilders.end())
            return result; // A probe: it has no error callback to gate.
        gDeviceStreamBuilders.erase(builder);
        // An error the stream reports before it is registered here is
        // ignored. The stream is then disconnected from the start, and AAudio
        // refuses to start it, as it would one that disconnected before it
        // was opened.
        if (result == MA_AAUDIO_OK)
        {
            gOpenDeviceStreams.push_back(*ppStream);
            gAAudioBufferUs.store(bufferUs, std::memory_order_relaxed);
        }
        return result;
    }

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
    // For the AAudio close race test: the probe streams a temporary
    // enumeration context closed, the ones of those it waited for, and the
    // backend that context last used.
    static std::atomic<unsigned int> gEnumerationProbeCloses{0};
    static std::atomic<unsigned int> gEnumerationProbeWaits{0};
    static std::atomic<int> gEnumerationBackend{-1};
    unsigned int miniaudio_testEnumerationProbeCloses() { return gEnumerationProbeCloses.load(); }
    unsigned int miniaudio_testEnumerationProbeWaits() { return gEnumerationProbeWaits.load(); }
    int miniaudio_testEnumerationBackend() { return gEnumerationBackend.load(); }
#endif

    // Oboe's bounds on the wait before a close (kMinDelayBeforeCloseMillis,
    // kMaxDelayBeforeCloseMillis).
    constexpr ma_int64 kMinDelayBeforeCloseMs = 10;
    constexpr ma_int64 kMaxDelayBeforeCloseMs = 100;

    /// Stop [pStream] and wait about one burst, before it is closed. Ported
    /// from Oboe's close workaround (google/oboe 8c13e5e2:
    /// AudioStreamAAudio::close() and requestStop_l(), and
    /// AudioStream::calculateDefaultDelayBeforeCloseMillis()).
    ///
    /// On Android 11 and earlier a legacy (non-MMAP) stream is an AudioTrack
    /// whose callbacks hold a raw pointer to the stream: its audio data, and
    /// the route changes it registers for when it is opened, started or not.
    /// AAudioStream_close() deletes the stream at once, so a callback already
    /// being delivered then runs on a freed stream and crashes the process,
    /// in AudioStreamLegacy_callback() or AudioStreamLegacy::
    /// onAudioDeviceUpdate(). From Android 12 the stream is reference counted
    /// and closing it only drops a reference. Stopping it and waiting lets the
    /// callbacks in flight finish first.
    ///
    /// miniaudio closes AAudio streams directly on every path: a device's
    /// uninit, the reroute job after a disconnect, and the streams it opens to
    /// probe a device. Each goes through its context's AAudioStream_close, so
    /// the wait is added there, in closeAAudioStream() for the engine and a
    /// scoped close hook for temporary enumeration contexts. miniaudio is
    /// unchanged.
    ///
    /// As in Oboe, a device stream gets it on every SDK. A probe, which is
    /// never started, gets it only on SDK <= 30, where the raw-pointer
    /// callback exists: enumeration runs on the caller's thread, for
    /// flutter_soloud the UI thread, and on an API 36 emulator the wait added
    /// about 65 ms to each.
    ///
    /// Oboe also leaves a stream that is already stopping or stopped alone on
    /// SDK <= 27 (O_MR1). That case never arises here: init_platform_context(),
    /// which creates every context whose streams come through here, picks
    /// AAudio only from API 30.
    ///
    /// Never called on an AAudio callback thread, where AAudio refuses stop
    /// and close: miniaudio closes streams only on application threads and on
    /// its job thread.
    ///
    /// Calls through [aContext]'s function table, the one the stream was
    /// opened with: a temporary enumeration context can exist before the
    /// engine's, whose table is then still empty.
    static void stopAndWaitBeforeClose(ma_context *aContext, ma_AAudioStream *pStream)
    {
        // The result is ignored, as in Oboe's close().
        ((MA_PFN_AAudioStream_requestStop)
             aContext->aaudio.AAudioStream_requestStop)(pStream);

        const ma_int64 framesPerBurst =
            ((MA_PFN_AAudioStream_getFramesPerBurst)
                 aContext->aaudio.AAudioStream_getFramesPerBurst)(pStream);
        const ma_int64 sampleRate =
            ((MA_PFN_AAudioStream_getSampleRate)
                 aContext->aaudio.AAudioStream_getSampleRate)(pStream);
        ma_int64 delayMs = kMinDelayBeforeCloseMs;
        if (framesPerBurst > 0 && sampleRate > 0)
            delayMs = std::clamp<ma_int64>(1 + framesPerBurst * 1000 / sampleRate,
                                           kMinDelayBeforeCloseMs,
                                           kMaxDelayBeforeCloseMs);
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
    }

    static ma_aaudio_result_t closeAAudioStream(ma_AAudioStream *pStream)
    {
        bool deviceStream;
        {
            std::lock_guard<std::mutex> lock(gAAudioStreamGate);
            const auto closed = std::remove(gOpenDeviceStreams.begin(),
                                            gOpenDeviceStreams.end(), pStream);
            deviceStream = closed != gOpenDeviceStreams.end();
            gOpenDeviceStreams.erase(closed, gOpenDeviceStreams.end());
        }
        // Not under the lock: closing joins the stream's callback thread,
        // which may be waiting for it in gateAAudioStreamError(). Already out
        // of gOpenDeviceStreams, so an error the stream reports while it is
        // stopped and waited out queues no reroute.
        if (deviceStream || ma_android_sdk_version() <= 30)
            stopAndWaitBeforeClose(&context, pStream);
        return gCloseAAudioStream(pStream);
    }

    // Before engine init, enumeration uses a temporary context. Its streams
    // never pass through the global context's close hook, and the global
    // function table may still be empty. Keep a close-only hook scoped to
    // that context, using its own function pointers. Enumeration opens and
    // closes its probes synchronously on its caller, so thread-local state
    // carries the context through AAudio's context-free close signature. No
    // device or reroute hook is installed on this short-lived context.
    struct EnumerationCloseContext
    {
        ma_context *context = nullptr;
        MA_PFN_AAudioStream_close close = nullptr;
    };
    static thread_local EnumerationCloseContext tEnumerationClose;

    static ma_aaudio_result_t closeEnumerationAAudioStream(ma_AAudioStream *pStream)
    {
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
        gEnumerationProbeCloses.fetch_add(1);
#endif
        if (ma_android_sdk_version() <= 30)
        {
            stopAndWaitBeforeClose(tEnumerationClose.context, pStream);
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
            gEnumerationProbeWaits.fetch_add(1);
#endif
        }
        return tEnumerationClose.close(pStream);
    }

    class ScopedEnumerationAAudioClose
    {
    public:
        explicit ScopedEnumerationAAudioClose(ma_context &aContext)
            : mPrevious(tEnumerationClose)
        {
            if (aContext.backend != ma_backend_aaudio)
                return;
            mContext = &aContext;
            mClose = (MA_PFN_AAudioStream_close)aContext.aaudio.AAudioStream_close;
            tEnumerationClose = {mContext, mClose};
            aContext.aaudio.AAudioStream_close = (ma_proc)closeEnumerationAAudioStream;
        }
        ~ScopedEnumerationAAudioClose()
        {
            if (mContext == nullptr)
                return;
            mContext->aaudio.AAudioStream_close = (ma_proc)mClose;
            tEnumerationClose = mPrevious;
        }
        ScopedEnumerationAAudioClose(const ScopedEnumerationAAudioClose &) = delete;
        ScopedEnumerationAAudioClose &operator=(const ScopedEnumerationAAudioClose &) = delete;
    private:
        EnumerationCloseContext mPrevious;
        ma_context *mContext = nullptr;
        MA_PFN_AAudioStream_close mClose = nullptr;
    };

    static void setAAudioErrorCallback(ma_AAudioStreamBuilder *pBuilder,
                                       ma_AAudioStream_errorCallback callback,
                                       void *pUserData)
    {
        {
            std::lock_guard<std::mutex> lock(gAAudioStreamGate);
            gMiniaudioErrorCallback = callback;
            gDeviceStreamBuilders.push_back(pBuilder);
        }
        gSetAAudioErrorCallback(pBuilder, gateAAudioStreamError, pUserData);
    }

    /// Not static: the AAudio reroute race test records the modes that reach
    /// AAudio.
    MA_PFN_AAudioStreamBuilder_setPerformanceMode gSetAAudioPerformanceMode;

    /// miniaudio reopens a rerouted stream from a fresh ma_device_config,
    /// whose zeroed performanceProfile is ma_performance_profile_low_latency.
    /// So every reroute would ask AAudio for its low-latency (MMAP) path,
    /// whatever the device was opened with, and the first route change would
    /// quietly undo lowLatency: false. Reroutes are the only thing that builds
    /// streams on the job thread: ask for the profile gDevice was initialized
    /// with there, and leave every other request as miniaudio makes it -- the
    /// device's own, and the low-latency hint it gives the streams it opens to
    /// probe the default device.
    static void setAAudioPerformanceMode(ma_AAudioStreamBuilder *pBuilder,
                                         ma_aaudio_performance_mode_t mode)
    {
        if (pthread_equal(pthread_self(), context.aaudio.jobThread.thread) &&
            gDevicePerformanceProfile.load(std::memory_order_acquire) ==
                ma_performance_profile_conservative)
            mode = MA_AAUDIO_PERFORMANCE_MODE_NONE; // What miniaudio maps it to.
        gSetAAudioPerformanceMode(pBuilder, mode);
    }

    /// Route a freshly initialized AAudio context's streams through the
    /// functions above, before it opens any.
    static void interposeAAudioStreams()
    {
        gOpenAAudioStream = (MA_PFN_AAudioStreamBuilder_openStream)
                                context.aaudio.AAudioStreamBuilder_openStream;
        gCloseAAudioStream =
            (MA_PFN_AAudioStream_close)context.aaudio.AAudioStream_close;
        gSetAAudioErrorCallback = (MA_PFN_AAudioStreamBuilder_setErrorCallback)
                                      context.aaudio.AAudioStreamBuilder_setErrorCallback;
        gSetAAudioPerformanceMode =
            (MA_PFN_AAudioStreamBuilder_setPerformanceMode)
                context.aaudio.AAudioStreamBuilder_setPerformanceMode;
        gGetAAudioBufferSize = (GetAAudioBufferSize)dlsym(context.aaudio.hAAudio,
                                                          "AAudioStream_getBufferSizeInFrames");
        context.aaudio.AAudioStreamBuilder_openStream = (ma_proc)openAAudioStream;
        context.aaudio.AAudioStream_close = (ma_proc)closeAAudioStream;
        context.aaudio.AAudioStreamBuilder_setErrorCallback =
            (ma_proc)setAAudioErrorCallback;
        context.aaudio.AAudioStreamBuilder_setPerformanceMode =
            (ma_proc)setAAudioPerformanceMode;

        std::lock_guard<std::mutex> lock(gAAudioStreamGate);
        gDeviceStreamBuilders.clear();
        gOpenDeviceStreams.clear();
    }
#endif

    /// Tell reroute jobs to leave gDevice alone: its error callback stops
    /// posting them, and one already queued does nothing when it runs. For
    /// operations that are about to replace or remove the device, where a
    /// reroute is pointless; a queued one would otherwise run against the
    /// replacement, and reopen its stream with miniaudio's defaults rather
    /// than our configuration. Call before taking the ScopedRerouteHold, so
    /// that a reroute already on its way into the queue gets in ahead of the
    /// hold, and runs before the device goes.
    static void markDeviceTearingDown()
    {
#if defined(MA_HAS_AAUDIO)
        // gDevice.aaudio shares a union with the other backends.
        if (!gAAudioJobThreadLive)
            return;
        std::lock_guard<std::mutex> lock(gAAudioStreamGate);
        ma_atomic_bool32_set(&gDevice.aaudio.isTearingDown, MA_TRUE);
#endif
    }

    /// Close whatever device streams are still open once gDevice owns none:
    /// after it fails to initialize, and before the context goes away.
    ///
    /// ma_device_init() leaves the stream the backend opened open if a later
    /// step fails -- ma_device_post_init(), say, or allocating its buffers.
    /// The device is still "uninitialized" at that point, so the
    /// ma_device_uninit() it cleans up with returns without closing it, as
    /// would any later one. Nothing else would ever close that stream, and
    /// its errors would keep getting through the gate to miniaudio, after the
    /// context itself is gone.
    static void closeOrphanedDeviceStreams()
    {
#if defined(MA_HAS_AAUDIO)
        std::vector<ma_AAudioStream *> orphans;
        {
            std::lock_guard<std::mutex> lock(gAAudioStreamGate);
            orphans.swap(gOpenDeviceStreams);
        }
        for (ma_AAudioStream *pStream : orphans)
        {
            soloud_platform_log("miniaudio: closing an AAudio stream a failed "
                                "device initialization left open\n");
            stopAndWaitBeforeClose(&context, pStream);
            gCloseAAudioStream(pStream);
        }
#endif
    }

    /// ma_device_uninit(), leaving reroutes marked off the zeroed device.
    /// ma_device_uninit() ends by zeroing gDevice, isTearingDown included, so
    /// a reroute queued while it ran -- one the stream reported before
    /// ma_device_uninit() set isTearingDown itself -- would otherwise open a
    /// stream on an empty device, one nothing would ever close. When that
    /// reroute runs it takes the device's reroute lock, zeroed along with it,
    /// which bionic defines as a statically initialized mutex, before it sees
    /// isTearingDown and does nothing. Call with a ScopedRerouteHold.
    static void uninitDevice()
    {
        ma_device_uninit(&gDevice);
        gDeviceInitialized.store(false, std::memory_order_release);
        markDeviceTearingDown();
    }

#if defined(MA_APPLE_MOBILE)
    static std::atomic<bool> gIosInterruptionActive{false};
#endif

    // Set by stop_device_and_wait(), which counts its stop, until gDevice starts
    // again: the "stopped" that comes meanwhile is of that stop. It can come
    // after ma_device_stop() has returned: on Core Audio miniaudio waits for it
    // on an event that the report of the start has already signaled.
    static std::atomic<bool> gStopCounted{false};

    // How gDevice takes its audio, for the clocked plays
    // (Soloud::mBackendClockFunc).
    static soloud_device_clock::DeviceClock gDeviceClock;

    static int64_t steady_ns()
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    static void soloud_miniaudio_clock(SoLoud::Soloud *aSoloud, SoLoud::DeviceClockState &aState)
    {
        const int64_t now = steady_ns();
#if defined(__EMSCRIPTEN__) && defined(MA_SUPPORT_WEBAUDIO)
        const double seconds = EM_ASM_DOUBLE({
            var device = window.miniaudio && window.miniaudio.get_device_by_index($0);
            return device && device.webaudio ? device.webaudio.currentTime : 0;
        }, gDevice.webaudio.deviceIndex);
        gDeviceClock.look(seconds, (int64_t)std::llround(aSoloud->mStreamTime * aSoloud->mSamplerate),
                          aSoloud->mBufferSize, now);
#else
        (void)aSoloud;
#endif
        aState.mNow = (double)now * 1e-9;
        aState.mFill = gDeviceClock.fill(now);
        aState.mGained = gDeviceClock.gained();
        aState.mAtOnce = gDeviceClock.atOnce();
    }

    // Tells gDeviceClock what gDevice, that is open, should take at its starts.
    //
    // On Android they are not all the same, and the first one, in miniaudio_init(),
    // tells little of the others: a Galaxy S22 can take 67 ms of audio at once then,
    // and 86 to 103 ms later. That is about what fills the buffer of its stream, and
    // one request more.
    static void expect_device_fill()
    {
#if defined(MA_HAS_AAUDIO)
        const unsigned int bufferUs = gAAudioBufferUs.load(std::memory_order_relaxed);
        if (context.backend == ma_backend_aaudio && bufferUs > 0)
            gDeviceClock.expect((unsigned int)(bufferUs * 1e-6 * gDevice.sampleRate) +
                                    gDevice.playback.intermediaryBufferCap,
                                gDevice.sampleRate);
#endif
    }

    // gDevice is about to start.
    static void measure_device_clock()
    {
        expect_device_fill();
        gDeviceClock.start(steady_ns(), gDevice.sampleRate);
    }

    // Whether [type] tells that the device has mixed nothing for a while (see
    // Soloud::mClockJumps): it has stopped by itself, it has moved to another
    // output, the interruption that kept it silent has ended, or the browser
    // lets it play at last. stop_device_and_wait() counts its own stops.
    static bool tellsOfAStop(ma_device_notification_type type)
    {
        switch (type)
        {
            case ma_device_notification_type_stopped:
                return !gStopCounted.load(std::memory_order_acquire);
            case ma_device_notification_type_rerouted:
            case ma_device_notification_type_interruption_ended:
            case ma_device_notification_type_unlocked:
                return true;
            default:
                return false;
        }
    }

    // Added by Marco Bavagnoli
    void on_notification(const ma_device_notification* pNotification)
    {
        MA_ASSERT(pNotification != NULL);

        // Device-state notifications remain authoritative during teardown,
        // after the callback target has deliberately been cleared.
        if (pNotification->type == ma_device_notification_type_started)
            gDeviceStopped.store(false, std::memory_order_release);
        else if (pNotification->type == ma_device_notification_type_stopped)
            gDeviceStopped.store(true, std::memory_order_release);

        // Admit and pin the engine for the whole dispatch. A bare load of
        // gSoloud only rules out notifications that have not started; one that
        // already read the pointer would go on to dereference a destroyed
        // Soloud -- or, below, call through a freed Player* -- because teardown
        // has no way to know it is there.
        const ScopedNotificationPass pass;
        if (!pass)
            return;

        SOLOUD_TEST_BARRIER(deviceNotificationAdmitted);

        SoLoud::Soloud *currentSoloud = pass.pass.soloud;

        if (tellsOfAStop(pNotification->type))
        {
            currentSoloud->mClockJumps.fetch_add(1, std::memory_order_acq_rel);
            switch (pNotification->type)
            {
                case ma_device_notification_type_stopped:
                    gDeviceClock.stop();
                    break;
                case ma_device_notification_type_rerouted:
                    // Another output, that miniaudio starts by itself.
                    gDeviceClock.forget();
                    measure_device_clock();
                    break;
                case ma_device_notification_type_unlocked:
                    measure_device_clock();
                    break;
                default:
                    break;
            }
        }

        switch (pNotification->type)
        {
            case ma_device_notification_type_started:
            {
                currentSoloud->notifyStateChanged(0);
            } break;

            case ma_device_notification_type_stopped:
            {
                currentSoloud->notifyStateChanged(1);
            } break;

            case ma_device_notification_type_rerouted:
            {
                currentSoloud->notifyStateChanged(2);
            } break;

            case ma_device_notification_type_interruption_began:
            {
                auto interruptionCallback =
                    currentSoloud->_audioInterruptionCallback.load(
                        std::memory_order_acquire);
                void *interruptionContext =
                    currentSoloud->_audioInterruptionContext.load(
                        std::memory_order_acquire);
                if (interruptionCallback != nullptr &&
                    interruptionContext != nullptr)
                    interruptionCallback(interruptionContext, true);
                currentSoloud->notifyStateChanged(3);
            } break;

            case ma_device_notification_type_interruption_ended:
            {
#if defined(MA_APPLE_MOBILE)
                gIosInterruptionActive.store(false, std::memory_order_release);
#endif
                auto interruptionCallback =
                    currentSoloud->_audioInterruptionCallback.load(
                        std::memory_order_acquire);
                void *interruptionContext =
                    currentSoloud->_audioInterruptionContext.load(
                        std::memory_order_acquire);
                if (interruptionCallback != nullptr &&
                    interruptionContext != nullptr)
                    interruptionCallback(interruptionContext, false);
                currentSoloud->notifyStateChanged(4);
            } break;

            case ma_device_notification_type_unlocked:
            {
                currentSoloud->notifyStateChanged(5);
            } break;

            default: break;
        }
    }

    void miniaudio_debugTriggerAudioInterruption(bool aBegan)
    {
        if (!gDeviceInitialized.load(std::memory_order_acquire) ||
            gSoloud.load(std::memory_order_acquire) == nullptr)
            return;

        ma_device_notification notification = {};
        notification.pDevice = &gDevice;
        notification.type = aBegan
            ? ma_device_notification_type_interruption_began
            : ma_device_notification_type_interruption_ended;
        on_notification(&notification);
    }

#if defined(MA_APPLE_MOBILE)
    // On iOS, when an app is backgrounded or suspended by the system, iOS sends
    // AVAudioSessionInterruptionNotification with type Began:
    //   - On iOS 10.3–15, the reason is AVAudioSessionInterruptionReasonAppWasSuspended
    //     (or AVAudioSessionInterruptionWasSuspendedKey), delivered when the app
    //     unsuspends.
    //   - From iOS 16 onwards, Apple deprecated and removed the 'wasSuspended'
    //     reason, so background interruptions arrive with
    //     AVAudioSessionInterruptionReasonDefault (0).
    // In both cases, iOS does NOT reliably send a matching
    // AVAudioSessionInterruptionTypeEnded notification when the app returns to
    // the foreground. Without intervention, mInterruptionActive in Player
    // remains true forever, leaving all subsequent playback silent (#573).
    //
    // Furthermore, because suspension notifications are delayed until the app
    // process thaws, AVAudioSessionInterruptionTypeBegan can arrive either
    // before or shortly after UIApplicationDidBecomeActiveNotification /
    // UISceneDidActivateNotification. We track both the active interruption
    // state and the app foreground/background state so we can synthesize the
    // missing interruption_ended notification in either delivery order.
    //
    // Only an interruption that can stem from suspension is ever ended this
    // way. A suspension needs the app to have entered the background first,
    // whereas a phone/FaceTime call, Siri or Control Center only make it
    // inactive; such an interruption may still be in progress when the user
    // returns to the app, and iOS does send its Ended.
    //
    // gIosAppInBackground: between DidEnterBackground and WillEnterForeground.
    // gIosAppInactive: between WillResignActive and DidBecomeActive.
    static std::atomic<bool> gIosAppInBackground{false};
    static std::atomic<bool> gIosAppInactive{false};
    // When the app last came back from the background (not merely from
    // inactive); 0 if it has not since the observers were registered.
    static std::atomic<int64_t> gIosLastReturnFromBackgroundMs{0};
    // Whether the latched interruption can stem from suspension (see above).
    static std::atomic<bool> gIosInterruptionFromSuspension{false};
    static NSMutableArray<id> *gIosLifecycleObservers = nil;

    static int64_t iosSteadyNowMs()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
            .count();
    }

    static void synthesizeIosInterruptionEnded()
    {
        if (!gIosInterruptionFromSuspension.load(std::memory_order_acquire))
            return;
        if (!gIosInterruptionActive.exchange(false, std::memory_order_acq_rel))
            return;
        gIosInterruptionFromSuspension.store(false, std::memory_order_release);

        if (!gDeviceInitialized.load(std::memory_order_acquire) ||
            gSoloud.load(std::memory_order_acquire) == nullptr)
            return;

        soloud_platform_log("miniaudio: synthesizing interruption_ended after returning to foreground\n");
        ma_device_notification notification = {};
        notification.pDevice = &gDevice;
        notification.type = ma_device_notification_type_interruption_ended;
        on_notification(&notification);
    }

    // TODO(miniaudio#1210): remove detachMiniaudioRouteChangeHandler(),
    // observeIosRouteChanges() and their calls (registerIosLifecycleObservers()
    // and installDeviceLossHooks()) once the vendored miniaudio.h no longer
    // reads the session in -[ma_ios_notification_handler handle_route_change:]
    // (https://github.com/mackron/miniaudio/issues/1210).
    //
    // Why they are here: on every route change (headphones, Bluetooth, a
    // category change) that handler formats a debug log line with
    // AVAudioSession.inputNumberOfChannels and outputNumberOfChannels, whatever
    // the log level. Each read is a synchronous XPC call to the audio server,
    // which can take seconds to answer while the route is changing, and iOS
    // sometimes delivers the notification on the main thread: the app hangs
    // (flutter_soloud#645). Besides logging, the handler only reports
    // "rerouted". So after every ma_device_init() the engine takes the device's
    // handler off AVAudioSessionRouteChangeNotification (its interruption
    // observer stays) and reports "rerouted" from an observer of its own that
    // reads nothing from the session. miniaudio.h is not ours to change.

    /// Call after every successful ma_device_init() of gDevice.
    static void detachMiniaudioRouteChangeHandler()
    {
        if (gDevice.coreaudio.pNotificationHandler == NULL)
            return;
        id handler = (__bridge id)gDevice.coreaudio.pNotificationHandler;
        [[NSNotificationCenter defaultCenter] removeObserver:handler
                                                        name:AVAudioSessionRouteChangeNotification
                                                      object:nil];
    }

    /// Reports "rerouted" for the open device, as miniaudio's handler would,
    /// on the thread that posts the notification.
    static id observeIosRouteChanges(NSNotificationCenter *center)
    {
        return [center addObserverForName:AVAudioSessionRouteChangeNotification
                                   object:[AVAudioSession sharedInstance]
                                    queue:nil
                               usingBlock:^(NSNotification * _Nonnull note) {
                                   (void)note;
                                   if (!gDeviceInitialized.load(std::memory_order_acquire))
                                       return;
                                   ma_device_notification notification = {};
                                   notification.pDevice = &gDevice;
                                   notification.type = ma_device_notification_type_rerouted;
                                   on_notification(&notification);
                               }];
    }

    static void registerIosLifecycleObservers()
    {
        if (gIosLifecycleObservers != nil)
            return;

        gIosLifecycleObservers = [[NSMutableArray alloc] init];
        NSNotificationCenter *center = [NSNotificationCenter defaultCenter];

        // TODO(miniaudio#1210): remove with detachMiniaudioRouteChangeHandler().
        id routeChangeObs = observeIosRouteChanges(center);
        if (routeChangeObs != nil)
            [gIosLifecycleObservers addObject:routeChangeObs];

        // Observe with queue: nil so this runs synchronously during notification
        // posting alongside miniaudio's own ma_ios_notification_handler, then
        // hop to the main queue so any follow-up action is ordered strictly
        // after miniaudio has finished dispatching interruption_began.
        id interruptionObs = [center
            addObserverForName:AVAudioSessionInterruptionNotification
            object:[AVAudioSession sharedInstance]
            queue:nil
            usingBlock:^(NSNotification * _Nonnull note) {
                NSDictionary *userInfo = [note userInfo];
                NSNumber *typeNum = userInfo[AVAudioSessionInterruptionTypeKey];
                if (typeNum == nil)
                    return;

                const NSUInteger type = [typeNum unsignedIntegerValue];
                if (type == AVAudioSessionInterruptionTypeBegan)
                {
                    NSNumber *reasonNum = nil;
                    if (@available(iOS 14.5, *)) {
                        reasonNum = userInfo[AVAudioSessionInterruptionReasonKey];
                    }
                    if (reasonNum == nil) {
                        reasonNum = userInfo[@"AVAudioSessionInterruptionWasSuspendedKey"];
                    }
                    bool wasSuspended = false;
                    if (reasonNum != nil) {
                        if (@available(iOS 14.5, *)) {
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
                            wasSuspended = ([reasonNum unsignedIntegerValue] ==
                                            AVAudioSessionInterruptionReasonAppWasSuspended);
#pragma clang diagnostic pop
                        } else {
                            wasSuspended = [reasonNum boolValue];
                        }
                    }

                    // Delivered while backgrounded (i.e. on thaw), or
                    // explicitly flagged: this one can stem from suspension.
                    // Delivered while the app was active or merely inactive
                    // (a call, Siri), it is a genuine interruption.
                    const bool inBackground =
                        gIosAppInBackground.load(std::memory_order_acquire);
                    gIosInterruptionFromSuspension.store(
                        wasSuspended || inBackground, std::memory_order_release);
                    gIosInterruptionActive.store(true, std::memory_order_release);

                    dispatch_async(dispatch_get_main_queue(), ^{
                        const bool foregroundActive =
                            !gIosAppInBackground.load(std::memory_order_acquire) &&
                            !gIosAppInactive.load(std::memory_order_acquire);

                        // If the delayed suspension notification arrived after
                        // the app already became active in the foreground,
                        // clear the interruption latch once miniaudio has
                        // processed Began.
                        if (wasSuspended && foregroundActive)
                        {
                            synthesizeIosInterruptionEnded();
                            return;
                        }

                        // On iOS 16+ (where wasSuspended is no longer set), a
                        // delayed suspension Began can arrive from mediaserverd
                        // right as the app wakes up from the background,
                        // slightly after DidBecomeActive. Treat it as one only
                        // if the app really returned from the background just
                        // now (a suspension needs the background), and verify
                        // after a short settle window that the app is still
                        // active (did not resign for an incoming call/Siri).
                        const int64_t lastReturnMs =
                            gIosLastReturnFromBackgroundMs.load(std::memory_order_acquire);
                        const int64_t sinceReturnMs = iosSteadyNowMs() - lastReturnMs;
                        if (!wasSuspended && foregroundActive && lastReturnMs != 0 &&
                            sinceReturnMs >= 0 && sinceReturnMs <= 2000)
                        {
                            gIosInterruptionFromSuspension.store(true, std::memory_order_release);
                            dispatch_after(
                                dispatch_time(DISPATCH_TIME_NOW, 50 * NSEC_PER_MSEC),
                                dispatch_get_main_queue(), ^{
                                    if (!gIosAppInBackground.load(std::memory_order_acquire) &&
                                        !gIosAppInactive.load(std::memory_order_acquire))
                                    {
                                        synthesizeIosInterruptionEnded();
                                    }
                                });
                        }
                    });
                }
                else if (type == AVAudioSessionInterruptionTypeEnded)
                {
                    gIosInterruptionActive.store(false, std::memory_order_release);
                    gIosInterruptionFromSuspension.store(false, std::memory_order_release);
                }
            }];
        if (interruptionObs != nil)
            [gIosLifecycleObservers addObject:interruptionObs];

        // Each notification updates the lifecycle flags; returning to the
        // foreground also ends a latched suspension interruption.
        struct LifecycleEvent
        {
            const char *name;
            int inBackground; // 1 set, 0 clear, -1 leave
            int inactive;     // 1 set, 0 clear, -1 leave
            bool returnsFromBackground;
            bool foreground;
        };
        const LifecycleEvent events[] = {
            {"UIApplicationWillResignActiveNotification", -1, 1, false, false},
            {"UISceneWillDeactivateNotification", -1, 1, false, false},
            {"UIApplicationDidEnterBackgroundNotification", 1, 1, false, false},
            {"UISceneDidEnterBackgroundNotification", 1, 1, false, false},
            {"UIApplicationWillEnterForegroundNotification", 0, -1, true, true},
            {"UISceneWillEnterForegroundNotification", 0, -1, true, true},
            {"UIApplicationDidBecomeActiveNotification", 0, 0, false, true},
            {"UISceneDidActivateNotification", 0, 0, false, true},
        };
        for (const LifecycleEvent &event : events)
        {
            const int inBackground = event.inBackground;
            const int inactive = event.inactive;
            const bool returnsFromBackground = event.returnsFromBackground;
            const bool foreground = event.foreground;
            id obs = [center addObserverForName:[NSString stringWithUTF8String:event.name]
                                         object:nil
                                          queue:[NSOperationQueue mainQueue]
                                     usingBlock:^(NSNotification * _Nonnull note) {
                                         (void)note;
                                         if (returnsFromBackground &&
                                             gIosAppInBackground.load(std::memory_order_acquire))
                                         {
                                             gIosLastReturnFromBackgroundMs.store(
                                                 iosSteadyNowMs(), std::memory_order_release);
                                         }
                                         if (inBackground >= 0)
                                             gIosAppInBackground.store(inBackground != 0, std::memory_order_release);
                                         if (inactive >= 0)
                                             gIosAppInactive.store(inactive != 0, std::memory_order_release);
                                         if (!foreground)
                                             return;
                                         synthesizeIosInterruptionEnded();
                                         dispatch_async(dispatch_get_main_queue(), ^{
                                             if (!gIosAppInBackground.load(std::memory_order_acquire))
                                             {
                                                 synthesizeIosInterruptionEnded();
                                             }
                                         });
                                     }];
            if (obs != nil)
                [gIosLifecycleObservers addObject:obs];
        }
    }

    static void unregisterIosLifecycleObservers()
    {
        NSNotificationCenter *center = [NSNotificationCenter defaultCenter];
        if (gIosLifecycleObservers != nil)
        {
            for (id obs in gIosLifecycleObservers)
            {
                [center removeObserver:obs];
            }
#if defined(__has_feature) && !__has_feature(objc_arc)
            [gIosLifecycleObservers release];
#endif
            gIosLifecycleObservers = nil;
        }
        gIosInterruptionActive.store(false, std::memory_order_release);
        gIosInterruptionFromSuspension.store(false, std::memory_order_release);
        gIosAppInBackground.store(false, std::memory_order_release);
        gIosAppInactive.store(false, std::memory_order_release);
        gIosLastReturnFromBackgroundMs.store(0, std::memory_order_release);
    }
#endif

    void miniaudio_setLowLatency(bool aLowLatency)
    {
        std::lock_guard<std::recursive_mutex> lock(gDeviceOperationMutex);
        gMiniaudioLowLatency.store(aLowLatency, std::memory_order_release);
    }

    void miniaudio_setAndroidAAudioAttributes(unsigned int aAttributes)
    {
        std::lock_guard<std::recursive_mutex> lock(gDeviceOperationMutex);
        switch (aAttributes)
        {
        case 0: // unmanaged
            gMiniaudioAAudioUsage = ma_aaudio_usage_default;
            gMiniaudioAAudioContentType = ma_aaudio_content_type_default;
            break;
        case 2: // voice communication
            gMiniaudioAAudioUsage = ma_aaudio_usage_voice_communication;
            gMiniaudioAAudioContentType = ma_aaudio_content_type_speech;
            break;
        default: // media/music
            gMiniaudioAAudioUsage = ma_aaudio_usage_media;
            gMiniaudioAAudioContentType = ma_aaudio_content_type_music;
            break;
        }
    }

#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
    static std::atomic<int> gLinuxAudioBackend{0};
    // The gLinuxAudioBackend choice the open engine context was created with,
    // so a failed backend switch can go back to it. Guarded by
    // gDeviceOperationMutex.
    static int gLinuxContextBackend = 0;
#endif

    void miniaudio_setLinuxAudioBackend(int aBackend)
    {
#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
        std::lock_guard<std::recursive_mutex> lock(gDeviceOperationMutex);
        gLinuxAudioBackend.store(aBackend, std::memory_order_release);
        const char *backendName = "Auto (ALSA -> PulseAudio -> JACK)";
        if (aBackend == 1) backendName = "ALSA";
        else if (aBackend == 2) backendName = "PulseAudio";
        else if (aBackend == 3) backendName = "JACK";
        soloud_platform_log("miniaudio: Linux audio backend set to %s (%d)\n", backendName, aBackend);
#else
        soloud_platform_log("miniaudio: setLinuxAudioBackend ignored (not Linux)\n");
#endif
    }

    int miniaudio_getLinuxAudioBackend()
    {
#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
        return gLinuxAudioBackend.load(std::memory_order_acquire);
#else
        return 0;
#endif
    }

    // The single place that decides which backends, and which context
    // settings, a context gets on this platform. Both the engine's `context`
    // and the temporary one device enumeration falls back to are created here,
    // so they cannot drift apart: device IDs belong to the backend that
    // enumerated them, so a list built on another backend hands out IDs the
    // engine's context cannot open.
    static ma_result init_platform_context(ma_context *aContext)
    {
        ma_context_config contextConfig = ma_context_config_init();
#if defined(MA_HAS_COREAUDIO)
        // Leave the AVAudioSession to the app: a default context would set its
        // category and activate it, and then deactivate it on uninit.
        contextConfig.coreaudio.sessionCategory = ma_ios_session_category_none;
        contextConfig.coreaudio.noAudioSessionActivate = true;
        contextConfig.coreaudio.noAudioSessionDeactivate = true;
        return ma_context_init(NULL, 0, &contextConfig, aContext);
#elif defined(__ANDROID__)
        // OpenSL only on Android <= 10, where uninitializing an AAudio device
        // can crash (see the MA_NO_AAUDIO note at the top of this file).
        // miniaudio's default order would pick AAudio from API 27.
        ma_backend backends[] = { ma_backend_aaudio, ma_backend_opensl };
        ma_uint32 backendCount = 2;
        if (android_get_device_api_level() <= 29) {
            backends[0] = ma_backend_opensl;
            backendCount = 1;
        }
        return ma_context_init(backends, backendCount, &contextConfig, aContext);
#elif defined(__linux__) || defined(__LINUX__)
        ma_backend backends[3];
        ma_uint32 backendCount = 0;
        const int chosenBackend = gLinuxAudioBackend.load(std::memory_order_acquire);
        if (chosenBackend == 1) { // ALSA
            backends[0] = ma_backend_alsa;
            backendCount = 1;
        } else if (chosenBackend == 2) { // PulseAudio
            backends[0] = ma_backend_pulseaudio;
            backendCount = 1;
        } else if (chosenBackend == 3) { // JACK
            backends[0] = ma_backend_jack;
            backendCount = 1;
        } else { // Auto: ALSA first, then PulseAudio, then JACK
            backends[0] = ma_backend_alsa;
            backends[1] = ma_backend_pulseaudio;
            backends[2] = ma_backend_jack;
            backendCount = 3;
        }
#if defined(MA_ENABLE_ONLY_SPECIFIC_BACKENDS) && !defined(MA_ENABLE_ALSA) && \
    !defined(MA_ENABLE_PULSEAUDIO) && !defined(MA_ENABLE_JACK)
        // Built without any of the three (e.g. null backend only, as the
        // device-free native tests do): let miniaudio pick from what it has.
        (void)backends;
        (void)backendCount;
        return ma_context_init(NULL, 0, &contextConfig, aContext);
#else
        return ma_context_init(backends, backendCount, &contextConfig, aContext);
#endif
#else
        // Other platforms open the device without a context of their own, which
        // makes miniaudio create one with this same default configuration.
        return ma_context_init(NULL, 0, &contextConfig, aContext);
#endif
    }

#if defined(MA_HAS_PULSEAUDIO)
    // miniaudio's PulseAudio backend does not notice the server going away:
    // the device's pa_context and stream fail, but its data loop keeps
    // iterating a main loop that no longer has anything to do, the device
    // stays "started" and no notification is posted, so the clock freezes and
    // startAudioDevice() sees a running device and does nothing.
    //
    // Watch the device's own pa_context instead. When it fails, quit its main
    // loop: ma_device_data_loop__pulse() returns, the worker thread stops the
    // device (state "stopped"), and the next start fails on the dead stream,
    // which makes Player rebuild the device (performAudioDeviceStart()). The
    // backend's stop fails on the dead stream and so posts no "stopped"
    // notification itself; post it here.
    //
    // Runs on the thread iterating the device's main loop (the worker thread),
    // like every other pulse callback.
    static void on_pulse_device_context_state(ma_pa_context *pPulseContext, void *pUserData)
    {
        ma_device *pDevice = static_cast<ma_device *>(pUserData);
        ma_context *pContext = pDevice->pContext;
        const ma_pa_context_state_t state =
            ((ma_pa_context_get_state_proc)pContext->pulse.pa_context_get_state)(pPulseContext);
        if (state != MA_PA_CONTEXT_FAILED)
            return;
        soloud_platform_log("miniaudio: lost the connection to the PulseAudio server\n");
        ((ma_pa_mainloop_quit_proc)pContext->pulse.pa_mainloop_quit)(
            (ma_pa_mainloop *)pDevice->pulse.pMainLoop, -1);
        ma_device_notification notification = {};
        notification.pDevice = pDevice;
        notification.type = ma_device_notification_type_stopped;
        on_notification(&notification);
    }
#endif

#if defined(__EMSCRIPTEN__) && defined(MA_SUPPORT_WEBAUDIO)
    /// Works around two problems of the way miniaudio, which is not ours to
    /// change, starts and stops its device with the resume() and suspend() of
    /// an AudioContext. It wraps both, for the device's own context only.
    ///
    /// miniaudio drops the promise of resume(). When the device is closed
    /// while that resume is pending (a deinit a few milliseconds after the
    /// init), the browser rejects it and reports "Uncaught (in promise)
    /// InvalidStateError: AudioContext is closed." in the console: the
    /// rejection gets a handler. Callers still get the promise as it is.
    ///
    /// In Chrome, a suspend() that comes while the context is still starting
    /// stops it, but the news of the start gets there later and sets its state
    /// to "running" all the same. From then on resume() does nothing, since
    /// the context runs already as far as Chrome knows, and the device stays
    /// silent for good. A context that has been suspended and says that it
    /// runs is suspended again, which sets its state right, before it is
    /// resumed.
    ///
    /// Call after every successful ma_device_init() of gDevice, before it is
    /// started.
    static void wrapWebAudioContext()
    {
        EM_ASM({
            var device = window.miniaudio && window.miniaudio.get_device_by_index($0);
            var context = device && device.webaudio;
            if (!context || context.soloudWrapped) return;
            context.soloudWrapped = true;
            var resume = context.resume;
            var suspend = context.suspend;
            var suspended = false;
            context.suspend = function () {
                suspended = true;
                return suspend.apply(context, arguments);
            };
            context.resume = function () {
                if (suspended && context.state === 'running')
                    suspend.apply(context).catch(function () {});
                suspended = false;
                var promise = resume.apply(context, arguments);
                promise.catch(function () {});
                return promise;
            };
        }, gDevice.webaudio.deviceIndex);
    }
#endif

    /// Call after every successful ma_device_init() of gDevice, before it is
    /// started (nothing iterates its main loop yet).
    [[maybe_unused]] static void installDeviceLossHooks()
    {
#if defined(__EMSCRIPTEN__) && defined(MA_SUPPORT_WEBAUDIO)
        wrapWebAudioContext();
#endif
#if defined(MA_APPLE_MOBILE)
        // TODO(miniaudio#1210): remove with detachMiniaudioRouteChangeHandler().
        detachMiniaudioRouteChangeHandler();
#endif
#if defined(MA_HAS_PULSEAUDIO)
        if (gDevice.pContext == nullptr ||
            gDevice.pContext->backend != ma_backend_pulseaudio ||
            gDevice.pulse.pPulseContext == nullptr)
            return;
        ((ma_pa_context_set_state_callback_proc)gDevice.pContext->pulse.pa_context_set_state_callback)(
            (ma_pa_context *)gDevice.pulse.pPulseContext,
            on_pulse_device_context_state, &gDevice);
#endif
    }

    // Whether `context` is currently initialized. Only the platforms handled
    // by init_platform_context() above ever open it. Guarded by
    // gDeviceOperationMutex.
    static bool gEngineContextInitialized = false;

    // Unused where the device is opened without a context (Windows, web).
    [[maybe_unused]] static ma_result open_engine_context()
    {
        const ma_result result = init_platform_context(&context);
        gEngineContextInitialized = result == MA_SUCCESS;
#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
        if (gEngineContextInitialized)
            gLinuxContextBackend = gLinuxAudioBackend.load(std::memory_order_acquire);
#endif
        gAAudioJobThreadLive =
            gEngineContextInitialized && context.backend == ma_backend_aaudio;
#if defined(MA_HAS_AAUDIO)
        if (gAAudioJobThreadLive)
            interposeAAudioStreams();
#endif
        return result;
    }

    static void close_engine_context()
    {
        if (!gEngineContextInitialized)
            return;
#if defined(MA_APPLE_MOBILE)
        unregisterIosLifecycleObservers();
#endif
        closeOrphanedDeviceStreams();
        gAAudioJobThreadLive = false;
        ma_context_uninit(&context);
        gEngineContextInitialized = false;
    }

    // The playback devices of `aContext`, copied out: the array miniaudio
    // returns belongs to the context and is overwritten by the next
    // enumeration on it.
    static ma_result copy_playback_devices(ma_context *aContext,
                                           std::vector<ma_device_info> &aDevices)
    {
        ma_device_info *pPlaybackInfos;
        ma_uint32 playbackCount;
        ma_device_info *pCaptureInfos;
        ma_uint32 captureCount;
        const ma_result result = ma_context_get_devices(
            aContext, &pPlaybackInfos, &playbackCount, &pCaptureInfos, &captureCount);
        if (result != MA_SUCCESS)
            return result;
        aDevices.assign(pPlaybackInfos, pPlaybackInfos + playbackCount);
        return MA_SUCCESS;
    }

    ma_result miniaudio_listPlaybackDevices(std::vector<ma_device_info> &aDevices)
    {
        aDevices.clear();
        // Held throughout, including around the temporary context below.
        // Enumeration runs on the UI isolate while initEngine() runs on a
        // worker, and the engine context is only ever opened under this
        // mutex; so the two contexts never exist at once (miniaudio allows a
        // single OpenSL|ES context), and an enumeration that arrives during
        // init waits for it and then uses the engine's context.
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);

        // With the engine running, enumerate on its own context: that is the
        // backend the returned IDs will be opened on.
        if (gEngineContextInitialized)
            return copy_playback_devices(&context, aDevices);

        // No engine context yet, so build a temporary one the way the engine
        // will build its own.
        ma_context enumerationContext;
        ma_result result = init_platform_context(&enumerationContext);
        if (result != MA_SUCCESS)
            return result;
#if defined(MA_HAS_AAUDIO) && defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
        gEnumerationBackend.store(enumerationContext.backend);
#endif
        {
#if defined(MA_HAS_AAUDIO)
            const ScopedEnumerationAAudioClose closeHook(enumerationContext);
#endif
            result = copy_playback_devices(&enumerationContext, aDevices);
        }
        ma_context_uninit(&enumerationContext);
        return result;
    }

    // The sample rate the playback device `aDeviceID` of `aContext` works at
    // now, or 0 when the backend does not report a single one. A null ID is
    // the OS default device.
    static unsigned int playback_device_sample_rate(ma_context *aContext,
                                                    const ma_device_id *aDeviceID)
    {
#if defined(MA_HAS_COREAUDIO) && defined(MA_APPLE_DESKTOP)
        // On macOS miniaudio's device info lists every rate the device could
        // be switched to. The one it runs at, which is the one miniaudio
        // opens it with, is the nominal rate of the device object.
        if (aContext->backend == ma_backend_coreaudio)
        {
            AudioObjectID deviceObjectID;
            if (ma_find_AudioObjectID(aContext, ma_device_type_playback,
                                      aDeviceID, &deviceObjectID) != MA_SUCCESS)
                return 0;
            AudioObjectPropertyAddress propAddress;
            propAddress.mSelector = kAudioDevicePropertyNominalSampleRate;
            propAddress.mScope = kAudioObjectPropertyScopeGlobal;
            propAddress.mElement = AUDIO_OBJECT_PROPERTY_ELEMENT;
            Float64 nominalRate = 0;
            UInt32 dataSize = sizeof(nominalRate);
            const OSStatus status =
                ((ma_AudioObjectGetPropertyData_proc)
                     aContext->coreaudio.AudioObjectGetPropertyData)(
                    deviceObjectID, &propAddress, 0, NULL, &dataSize,
                    &nominalRate);
            if (status != noErr || !(nominalRate >= 1.0) ||
                nominalRate > 4294967295.0)
                return 0;
            return (unsigned int)(nominalRate + 0.5);
        }
#endif
        // Elsewhere the native formats tell: one rate where the system runs
        // the device at a rate of its own (WASAPI's shared mix format,
        // PulseAudio, JACK, AAudio, AVAudioSession, Web Audio), several where
        // the device takes whatever rate it is opened with (ALSA, OpenSL|ES),
        // and then there is no rate to report. Formats of WASAPI's exclusive
        // mode do not count: the engine opens the device in shared mode.
        ma_device_info info;
        if (ma_context_get_device_info(aContext, ma_device_type_playback,
                                       aDeviceID, &info) != MA_SUCCESS)
            return 0;
        unsigned int sampleRate = 0;
        for (ma_uint32 i = 0; i < info.nativeDataFormatCount; i++)
        {
            if ((info.nativeDataFormats[i].flags &
                 MA_DATA_FORMAT_FLAG_EXCLUSIVE_MODE) != 0)
                continue;
            const unsigned int formatRate = info.nativeDataFormats[i].sampleRate;
            if (formatRate == 0)
                return 0; // Any rate.
            if (sampleRate != 0 && sampleRate != formatRate)
                return 0;
            sampleRate = formatRate;
        }
        return sampleRate;
    }

    unsigned int miniaudio_getPlaybackDeviceSampleRate(const ma_device_id *aDeviceID)
    {
        // As in miniaudio_listPlaybackDevices(): on the engine's context while
        // it exists, else on a temporary one built the same way, and never
        // both at once.
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);

        if (gEngineContextInitialized)
            return playback_device_sample_rate(&context, aDeviceID);

        ma_context probeContext;
        if (init_platform_context(&probeContext) != MA_SUCCESS)
            return 0;
        unsigned int sampleRate;
        {
#if defined(MA_HAS_AAUDIO)
            // AAudio tells the rate of a stream it opens for the purpose,
            // which must be closed the way enumeration closes its own.
            const ScopedEnumerationAAudioClose closeHook(probeContext);
#endif
            sampleRate = playback_device_sample_rate(&probeContext, aDeviceID);
        }
        ma_context_uninit(&probeContext);
        return sampleRate;
    }

    void soloud_miniaudio_audiomixer(ma_device* pDevice, void* pOutput, const void* pInput, ma_uint32 frameCount)
    {
        // Per callback thread, not per process: a device re-opened after
        // deinit()/init() or a device change gets a new callback thread,
        // which needs the same elevation.
        static thread_local bool first_call = true;
        if (first_call) {
#ifdef __ANDROID__
            int policy;
            struct sched_param param;
            if (pthread_getschedparam(pthread_self(), &policy, &param) == 0) {
                // Attempt to elevate to Realtime FIFO
                param.sched_priority = 1;
                if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &param) != 0) {
                    if (pthread_setschedparam(pthread_self(), SCHED_RR, &param) != 0) {
                        // If denied Realtime, check if we are stuck in SCHED_BATCH (3)
                        // and try to escape to SCHED_OTHER (0)
                        if (policy == 3) {
                             param.sched_priority = 0;
                             pthread_setschedparam(pthread_self(), 0, &param);
                        }
                    }
                }
                // Plus set highest niceness
                setpriority(PRIO_PROCESS, 0, -20);
            }
#endif
        }
        first_call = false;
        SoLoud::Soloud *soloud = (SoLoud::Soloud *)pDevice->pUserData;
        const unsigned int outChannels = pDevice->playback.channels;
#ifdef __EMSCRIPTEN__
        // Stale-callback guard: on the web the miniaudio device is a global,
        // re-used across engine sessions, and a stale AudioWorklet (or a
        // ScriptProcessorNode callback) from a previous session can still
        // fire while the engine is being torn down or re-initialized.
        // pUserData then points at the new, not yet fully initialized engine
        // (or, while the backend global gSoloud is cleared, at nothing
        // valid), and mixing would touch half-initialized or freed engine
        // state. Emit silence instead.
        if (soloud == nullptr ||
            soloud != gSoloud.load(std::memory_order_acquire) ||
            soloud->mEngineReady.load(std::memory_order_acquire) == 0)
        {
            std::memset(pOutput, 0,
                        frameCount * (outChannels != 0 ? outChannels : 1) *
                            sizeof(float));
            return;
        }
        // On the multi-threaded (AudioWorklet) build this callback runs on
        // the AudioWorklet rendering thread, where blocking is forbidden:
        // a contended lock that lowers to a futex wait aborts the whole
        // module (futex waits are illegal on AudioWorklet threads). The main
        // browser thread takes the audio mutex for every engine API call
        // (play, pause, getters...), so contention is routine. Try to take
        // the mutex instead; on contention emit silence for this block and
        // retry on the next one. On the MT build Thread::createMutex returns
        // a custom recursive spin mutex (see soloud_thread.cpp): musl's
        // pthread mutexes are unusable on the AudioWorklet thread because
        // __pthread_self() is null there, so their owner bookkeeping both
        // fails to exclude other threads and misdetects recursive re-entry.
        // The custom mutex is recursive, so when the try-lock succeeds the
        // lock/unlock inside mix() simply re-enters it. On the main thread
        // (single-threaded build) the try-lock always succeeds because the
        // mutex can only be held by this same thread, so behavior there is
        // unchanged.
        if (SoLoud::Thread::tryLockMutex(soloud->mAudioThreadMutex) != 0)
        {
            std::memset(pOutput, 0,
                        frameCount * (outChannels != 0 ? outChannels : 1) *
                            sizeof(float));
            return;
        }
        soloud->mix((float *)pOutput, frameCount);
        MixerOutput::instance().onAudioData((float *)pOutput, frameCount);
        Analyzer::instance().onAudioData((float *)pOutput, frameCount, outChannels);
        // No render-ahead ring on the web: a bus is heard as it is mixed.
        Analyzer::publishPlayheadFrame(-1);
        // Use the SoLoud unlock (not raw pthread_mutex_unlock) so the
        // ended-voice queue is drained with correct bookkeeping.
        soloud->unlockAudioMutex_internal();
#else
        const int64_t askedNs = steady_ns();
        const bool current =
            soloud != nullptr && soloud == gSoloud.load(std::memory_order_acquire);
        if (!current || soloud->mEngineReady.load(std::memory_order_acquire) == 0)
        {
            std::memset(pOutput, 0,
                        (size_t)frameCount * (outChannels != 0 ? outChannels : 1) *
                            sizeof(float));
            // The device fills its buffers with this too when it starts.
            if (current)
                gDeviceClock.take(frameCount, askedNs);
            return;
        }
        if (soloud->isRenderAheadEnabled())
        {
            // Render-ahead ring path: the render worker keeps
            // renderAheadFrames mixed into the engine's ring, so this callback
            // only copies frames out (and runs the post-ring stage). The ring
            // read takes no lock and mixing happens on the worker, so a busy
            // API thread or an expensive mix never delays the device.
            unsigned int got =
                soloud->readRenderRingForDevice_internal((float *)pOutput, frameCount);
            gDeviceClock.take(got, askedNs);
            if (got < frameCount && soloud->mRenderRing.getReadPosition() > got)
            {
                // Underrun (silence was emitted for the gap). Recoverable on
                // the next callback -- the render worker keeps producing.
                // The very first callbacks can arrive before the first quantum
                // is mixed; those are expected and not counted. Log the 1st,
                // 2nd, 4th, 8th... occurrence so repeated underruns stay
                // visible without flooding the log from the audio thread.
                static std::atomic<unsigned int> underrunCount{0};
                const unsigned int n =
                    underrunCount.fetch_add(1, std::memory_order_relaxed) + 1;
                if ((n & (n - 1)) == 0)
                {
                    soloud_platform_log("soloud_miniaudio_audiomixer: render ring underrun #%u (%u/%u frames)\n", n, got, frameCount);
                }
            }
            // The capture tap sits after the ring read, so it always reflects
            // what was actually played, including any retroactive rewrite.
            MixerOutput::instance().onAudioData((float *)pOutput, frameCount);
            Analyzer::instance().onAudioData((float *)pOutput, frameCount, outChannels);
            // The bus analyzers, captured when the buses are mixed ahead,
            // analyze up to what the device has now read.
            Analyzer::publishPlayheadFrame(soloud->ringPlayheadFrame_internal());
        }
        else
        {
            soloud->mix((float *)pOutput, frameCount);
            gDeviceClock.take(frameCount, askedNs);
            MixerOutput::instance().onAudioData((float *)pOutput, frameCount);
            Analyzer::instance().onAudioData((float *)pOutput, frameCount, outChannels);
            Analyzer::publishPlayheadFrame(-1);
        }
#endif
    }

    // Waits, for at most 2 s, while gDevice is stopping: a stop that miniaudio
    // made by itself may not be over yet (see soloud_miniaudio_device_stop.h).
    // Returns false if it is still stopping then: a stop of miniaudio's own
    // can leave the state there for good (the second bug in that header).
    //
    // TODO(miniaudio#1223): remove, with its calls, once miniaudio's stops
    // return only when the device has stopped (see the top of
    // soloud_miniaudio_device_stop.h).
    static bool wait_while_device_stopping()
    {
        if (soloud_device_stop::waitWhileStopping(&gDevice))
            return true;
        soloud_platform_log("wait_while_device_stopping: the device is still stopping after 2 s\n");
        return false;
    }

    // ma_device_stop(&gDevice), returning only once the device has stopped,
    // also after a stop the device made by itself, which leaves miniaudio's
    // stop handshake one signal behind: see soloud_miniaudio_device_stop.h.
    // Before, dispose() after soloud.pause() aborted on miniaudio's assert in a
    // build without NDEBUG, and a stop could empty the device's intermediary
    // buffer under the audio thread, which then read past its end
    // (flutter_soloud#663).
    //
    // TODO(miniaudio#1223): ma_device_stop(&gDevice) alone, once the vendored
    // miniaudio.h is fixed (see the top of soloud_miniaudio_device_stop.h).
    //
    // Counts the stop in [aSoloud] (Soloud::mClockJumps) as it begins, and not
    // once the device has stopped: a clocked play that comes in between, which
    // starts the device again, sets the anchor that the next ones keep.
    static ma_result stop_device_and_wait(SoLoud::Soloud *aSoloud)
    {
        if (aSoloud != nullptr)
            aSoloud->mClockJumps.fetch_add(1, std::memory_order_acq_rel);
        gDeviceClock.stop();
        gStopCounted.store(true, std::memory_order_release);
        bool stillStopping = false;
        const ma_result result = soloud_device_stop::stopDevice(&gDevice, &stillStopping);
        if (stillStopping)
            soloud_platform_log("wait_while_device_stopping: the device is still stopping after 2 s\n");
        return result;
    }

    // Starts gDevice, that has stopped. Also takes off the signal that a stop
    // the device made by itself left (TODO(miniaudio#1223): ma_device_start()
    // alone, see soloud_miniaudio_device_stop.h).
    static ma_result start_device()
    {
        gStopCounted.store(false, std::memory_order_release);
        measure_device_clock();
        const ma_result result = soloud_device_stop::startDevice(&gDevice);
        if (result != MA_SUCCESS)
            gDeviceClock.stop();
        return result;
    }

    static void soloud_miniaudio_deinit(SoLoud::Soloud *aSoloud)
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);

        // Clean up initialization thread if it's still running
        if (gInitThread != nullptr)
        {
            if (gInitThread->joinable())
            {
                gInitThread->join();
            }
            delete gInitThread;
            gInitThread = nullptr;
        }

        // Close notification admission and wait for any notification already
        // inside the engine to finish, BEFORE uninitializing the device.
        // Clearing the pointer alone only stops notifications that have not
        // started yet; this also waits out the ones that already hold it, which
        // is what lets the caller destroy the Soloud and its owning Player
        // afterwards. Released before ma_device_uninit() below, so a "stopped"
        // notification delivered inline from it finds admission closed and
        // returns rather than deadlocking on the gate.
        retireNotificationsAndDrain();

        if (gDeviceInitialized.load(std::memory_order_acquire))
        {
            // Nothing will be left to reroute, and the job thread goes away
            // with the context below.
            markDeviceTearingDown();
            const ScopedRerouteHold rerouteHold;

            // Check if device is already stopped before calling ma_device_stop()
            // (which can cause an ANR on Android using OpenSSL #333).
            // This should prevent ANR on Android where ma_device_stop() can block indefinitely
            // if the device is in an unknown state
            if (ma_device_get_state(&gDevice) != ma_device_state_stopped)
            {
                stop_device_and_wait(aSoloud);

                // Wait for device to actually stop before uninitializing
                // Timeout after 500ms to prevent infinite blocking
                int timeoutMs = 0;
                int maxTimeoutMs = 500;
                while (!gDeviceStopped.load(std::memory_order_acquire) &&
                       timeoutMs < maxTimeoutMs)
                {
                    // Small sleep to avoid busy-waiting
#if defined(_WIN32) || defined(_WIN64)
                    Sleep(1);
#else
                    usleep(1000);  // 1ms sleep
#endif
                    timeoutMs += 1;
                }
            }
            
            // Set flag to stopped in case notification wasn't received
            gDeviceStopped.store(true, std::memory_order_release);
            
            // From miniaudio.h doc:
            // "This will explicitly stop the device. You do not need to call `ma_device_stop()` beforehand, but it's harmless if you do."
            uninitDevice();
        }
        // A no-op if it is already closed, e.g. after a failed Linux backend
        // switch, or on platforms that never open it.
        close_engine_context();
    }

    // Pause the audio device: stops the CoreAudio AudioUnit (or platform equivalent)
    // without uninitialising it. This is the correct way to "pause" on iOS/macOS —
    // it tells the OS the app has nothing to render, which preserves AVAudioSession
    // state and keeps MPRemoteCommandCenter routing intact.
    result soloud_miniaudio_pause(SoLoud::Soloud *aSoloud)
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        if (!gDeviceInitialized.load(std::memory_order_acquire))
            return 0; // No device to pause.
        const ScopedRerouteHold rerouteHold;

        // A device miniaudio itself is stopping (see stop_device_and_wait()):
        // return once it has stopped.
        wait_while_device_stopping();
        if (ma_device_get_state(&gDevice) == ma_device_state_started)
        {
#if defined(__EMSCRIPTEN__)
            /* On Web, don't suspend the audio device to avoid a bug where
               stale buffered audio data can fire after the device is stopped but before
               it takes effect. When stop() and play() are called in quick succession,
               those stale buffers get queued and play after resume(), causing audio
               glitches and lag. Keeping the device running is safe: soloud->mix()
               produces silence when no voices are active, which has negligible overhead.
               This solves #446 on Web. */
            (void)aSoloud;
            return 0;
#else
            ma_result res = stop_device_and_wait(aSoloud);
            if (res != MA_SUCCESS)
                return UNKNOWN_ERROR;
#endif
        }
        return 0;
    }

    // Resume the audio device after soloud_miniaudio_pause(). On iOS, the
    // AVAudioSession must already be active (the app is responsible for calling
    // [AVAudioSession setActive:YES]) before calling this.
    result soloud_miniaudio_resume(SoLoud::Soloud *aSoloud)
    {
        // Serialize against device teardown in soloud_miniaudio_deinit(), the
        // swap in miniaudio_changeDevice_impl(), and the explicit start/stop
        // entry points.
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);

        if (aSoloud == nullptr)
            return UNKNOWN_ERROR;

        if (!gDeviceInitialized.load(std::memory_order_acquire))
            return UNKNOWN_ERROR;

        // On Android, starting the device while an AAudio reroute is closing
        // the old stream crashes with SIGABRT (CFI) inside
        // AAudioStream_waitForStateChange.
        const ScopedRerouteHold rerouteHold;

        // Check if device is stopped and start it if needed
        ma_result result = MA_SUCCESS;
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
        // Lets a test drive the rebuild/retry path and the failure reporting
        // behind it without needing hardware that can actually fail.
        if (soloud_test::consumeForcedDeviceStartFailure())
            return UNKNOWN_ERROR;
#endif

        // As in miniaudio_startAudioDevice(). The failure makes
        // Player::performAudioDeviceStart() open the device again.
        if (!wait_while_device_stopping())
            return UNKNOWN_ERROR;
        if (ma_device_get_state(&gDevice) == ma_device_state_stopped)
        {
#if defined(MA_APPLE_MOBILE)
            // On iOS, after any audio interruption the AVAudioSession MUST be
            // explicitly re-activated before restarting the Audio Unit.
            //
            // Without this call, iOS does not restore remote command routing
            // (Lock Screen controls, AirPods) to this app after the device
            // restarts. This is because:
            //   1. miniaudio registers its own AVAudioSessionInterruptionNotification
            //      observer alongside audio_session (the Flutter package), so both
            //      handle interruptions concurrently.
            //   2. miniaudio can restart AudioOutputUnit before audio_session has
            //      had a chance to call setActive:YES, leaving the unit running
            //      against an inactive session — breaking remote command routing.
            //   3. Apple's audio interruption recovery guidelines explicitly require
            //      setActive:YES before restarting the Audio Unit.
            //
            // If the session cannot be activated (another app is holding an
            // exclusive session, the interruption is still ongoing, ...) then
            // starting the Audio Unit would leave it running against an
            // inactive session and produce no audio. Report the failure to the
            // caller instead of pretending the device was resumed.
            bool sessionActivated = true;
            @autoreleasepool
            {
                NSError *sessionError = nil;
                sessionActivated = [[AVAudioSession sharedInstance] setActive:YES
                                                                       error:&sessionError] == YES;
            }
            if (!sessionActivated)
            {
                result = MA_ERROR;
            }
            else
#endif
            {
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
                soloud_test::recordBackendDeviceStart();
#endif
                result = start_device();
            }
        }
        return result == MA_SUCCESS ? 0 : UNKNOWN_ERROR;
    }

    // Unconditionally stop the miniaudio output device, regardless of platform
    // idle-pause policy or whether voices are still active. Only the device is
    // touched: SoLoud is not deinitialised and its voices/sources are left
    // untouched, so miniaudio_startAudioDevice() can resume rendering exactly
    // where it left off. Idempotent: a no-op if the device is already stopped.
    result miniaudio_stopAudioDevice()
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        const ScopedRerouteHold rerouteHold;

        // As in soloud_miniaudio_pause().
        wait_while_device_stopping();
        if (ma_device_get_state(&gDevice) == ma_device_state_started)
        {
            ma_result res = stop_device_and_wait(gSoloud.load(std::memory_order_acquire));
            if (res != MA_SUCCESS)
                return UNKNOWN_ERROR;
        }
        return 0;
    }

    // Restart the miniaudio output device previously stopped by
    // miniaudio_stopAudioDevice(). Idempotent: a no-op if the device is already
    // started.
    result miniaudio_startAudioDevice()
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        const ScopedRerouteHold rerouteHold;

        // A device miniaudio itself is stopping (see stop_device_and_wait())
        // is not started yet: wait for it, or it would be left stopped. One
        // still stopping after the wait may never stop (the second bug in
        // soloud_miniaudio_device_stop.h; TODO(miniaudio#1223): remove the
        // failure with the wait): report the start as failed, so that the
        // device is opened again.
        if (!wait_while_device_stopping())
            return UNKNOWN_ERROR;
        if (ma_device_get_state(&gDevice) == ma_device_state_stopped)
        {
            ma_result res = start_device();
            if (res != MA_SUCCESS)
                return UNKNOWN_ERROR;
        }
        return 0;
    }

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
    // Leaves the stopped gDevice as the second bug in
    // soloud_miniaudio_device_stop.h does: its worker waiting for the next
    // start, and its state at stopping. Does nothing to a device not stopped.
    void miniaudio_testLeaveDeviceStopping()
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        if (gDeviceInitialized.load(std::memory_order_acquire) &&
            ma_device_get_state(&gDevice) == ma_device_state_stopped)
            ma_atomic_device_state_set(&gDevice.state, ma_device_state_stopping);
    }

    // Reports gDevice as stopped, as Core Audio can do once ma_device_stop()
    // has already returned, and any backend for a device that stops by itself.
    void miniaudio_testReportDeviceStopped()
    {
        ma_device_notification notification = {};
        notification.pDevice = &gDevice;
        notification.type = ma_device_notification_type_stopped;
        on_notification(&notification);
    }
#endif

    // Return the current state of the miniaudio output device as the raw
    // ma_device_state value. When the device has not been initialized there is
    // no valid device to query, so report ma_device_state_uninitialized.
    unsigned int miniaudio_getAudioDeviceState()
    {
        if (!gDeviceInitialized.load(std::memory_order_acquire))
            return ma_device_state_uninitialized;
        return (unsigned int)ma_device_get_state(&gDevice);
    }

    // Returns the estimated hardware presentation latency in seconds (external
    // DAC, OS buffers, driver queues, and route delays).
    double miniaudio_getHardwareOutputLatency()
    {
        if (!gDeviceInitialized.load(std::memory_order_acquire))
            return 0.0;
        if (ma_device_get_state(&gDevice) != ma_device_state_started)
            return 0.0;
        if (gDevice.sampleRate == 0)
            return 0.0;

#if defined(__EMSCRIPTEN__) && defined(MA_SUPPORT_WEBAUDIO)
        // Query the Web Audio AudioContext (outputLatency + baseLatency) via Emscripten EM_ASM
        double webLatency = EM_ASM_DOUBLE({
            try {
                var ctx = null;
                if (typeof window !== 'undefined' && window.miniaudio && window.miniaudio.get_device_by_index) {
                    var dev = window.miniaudio.get_device_by_index($0);
                    if (dev && dev.webaudio) {
                        ctx = dev.webaudio;
                    }
                }
                if (!ctx && typeof emscriptenGetAudioObject === 'function') {
                    var worklet = emscriptenGetAudioObject($1);
                    if (worklet && worklet.context) {
                        ctx = worklet.context;
                    }
                }
                if (ctx) {
                    var outLat = ctx.outputLatency || 0;
                    var baseLat = ctx.baseLatency || 0;
                    return outLat + baseLat;
                }
            } catch (e) {
            }
            return 0.0;
        }, gDevice.webaudio.deviceIndex, gDevice.webaudio.audioWorklet);

        if (webLatency > 0.0)
            return webLatency;
#endif

#if defined(__ANDROID__) && defined(MA_HAS_AAUDIO)
        if (context.backend == ma_backend_aaudio && gDevice.aaudio.pStreamPlayback != nullptr)
        {
            typedef int32_t (*pfn_AAudioStream_getTimestamp)(void*, clockid_t, int64_t*, int64_t*);
            typedef int64_t (*pfn_AAudioStream_getFramesWritten)(void*);
            static pfn_AAudioStream_getTimestamp s_getTimestamp = nullptr;
            static pfn_AAudioStream_getFramesWritten s_getFramesWritten = nullptr;
            static std::once_flag s_procsLoaded;

            std::call_once(s_procsLoaded, []() {
                if (context.aaudio.hAAudio != nullptr)
                {
                    s_getTimestamp = (pfn_AAudioStream_getTimestamp)dlsym(context.aaudio.hAAudio, "AAudioStream_getTimestamp");
                    s_getFramesWritten = (pfn_AAudioStream_getFramesWritten)dlsym(context.aaudio.hAAudio, "AAudioStream_getFramesWritten");
                }
                if (s_getTimestamp == nullptr)
                {
                    s_getTimestamp = (pfn_AAudioStream_getTimestamp)dlsym(RTLD_DEFAULT, "AAudioStream_getTimestamp");
                }
                if (s_getFramesWritten == nullptr)
                {
                    s_getFramesWritten = (pfn_AAudioStream_getFramesWritten)dlsym(RTLD_DEFAULT, "AAudioStream_getFramesWritten");
                }
            });

            // A reroute closes the stream before clearing pStreamPlayback;
            // a stream still in gOpenDeviceStreams stays open while we hold the gate.
            std::lock_guard<std::mutex> streamLock(gAAudioStreamGate);
            ma_AAudioStream *pStream = (ma_AAudioStream *)gDevice.aaudio.pStreamPlayback;
            const bool streamOpen = pStream != nullptr &&
                std::find(gOpenDeviceStreams.begin(), gOpenDeviceStreams.end(), pStream) != gOpenDeviceStreams.end();

            if (streamOpen && s_getTimestamp != nullptr && s_getFramesWritten != nullptr)
            {
                // framePosition does not advance at the stream rate on every
                // device, and the timestamp can stay unavailable after a
                // stop/start; see aaudio_timestamp_latency.h.
                static AAudioTimestampLatency s_timestampLatency;
                int64_t framePosition = 0;
                int64_t timeNanos = 0;
                int32_t res = s_getTimestamp(pStream, CLOCK_MONOTONIC, &framePosition, &timeNanos);
                int64_t framesWritten = s_getFramesWritten(pStream);
                if (res == 0 && framePosition > 0 && timeNanos > 0)
                {
                    struct timespec nowTs;
                    if (clock_gettime(CLOCK_MONOTONIC, &nowTs) == 0)
                    {
                        int64_t nowNanos = (int64_t)nowTs.tv_sec * 1000000000LL + nowTs.tv_nsec;
                        // Use internal stream sample rate since framePosition and framesWritten
                        // count frames of the native AAudio stream, not the engine client rate.
                        double streamSampleRate = (gDevice.playback.internalSampleRate > 0)
                            ? (double)gDevice.playback.internalSampleRate
                            : (double)gDevice.sampleRate;
                        double latencySec = s_timestampLatency.update(
                            pStream, framesWritten, framePosition,
                            timeNanos, nowNanos, streamSampleRate);
                        if (latencySec > 0.0)
                            return latencySec;
                    }
                }
                else
                {
                    // No timestamp (e.g. AAUDIO_ERROR_INVALID_STATE after a
                    // stop/start on the legacy path): the stream and its
                    // route are unchanged, so is the latency.
                    double lastSec = s_timestampLatency.lastKnown(
                        pStream, framesWritten);
                    if (lastSec > 0.0)
                        return lastSec;
                }
            }
        }
#endif

#if defined(__APPLE__)
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE == 1
        @try {
            AVAudioSession *session = [AVAudioSession sharedInstance];
            if (session != nil) {
                NSTimeInterval routeLatency = session.outputLatency + session.IOBufferDuration;
                if (routeLatency > 0.0) {
                    return (double)routeLatency;
                }
            }
        } @catch (id) {}
#elif defined(MA_HAS_COREAUDIO)
        if (context.backend == ma_backend_coreaudio)
        {
            Float64 unitLatency = 0.0;
            if (gDevice.coreaudio.audioUnitPlayback != nullptr &&
                context.coreaudio.AudioUnitGetProperty != nullptr)
            {
                UInt32 dataSize = sizeof(unitLatency);
                // kAudioUnitProperty_Latency = 12, kAudioUnitScope_Global = 0
                ((ma_AudioUnitGetProperty_proc)context.coreaudio.AudioUnitGetProperty)(
                    (AudioUnit)gDevice.coreaudio.audioUnitPlayback, 12, 0, 0, &unitLatency, &dataSize);
            }

            double deviceLatencySec = 0.0;
            if (gDevice.coreaudio.deviceObjectIDPlayback != 0 &&
                context.coreaudio.AudioObjectGetPropertyData != nullptr)
            {
                // Query device presentation latency and safety offset frames.
                // kAudioDevicePropertyLatency = 'ltnc' (0x6c746e63)
                // kAudioDevicePropertySafetyOffset = 'saft' (0x73616674)
                // kAudioObjectPropertyScopeOutput = 'outp' (0x6f757470)
                // kAudioObjectPropertyElementMain = 0
                AudioObjectPropertyAddress address = { 0x6c746e63, 0x6f757470, 0 };
                UInt32 latencyFrames = 0;
                UInt32 propSize = sizeof(latencyFrames);
                OSStatus err = ((ma_AudioObjectGetPropertyData_proc)context.coreaudio.AudioObjectGetPropertyData)(
                    (AudioObjectID)gDevice.coreaudio.deviceObjectIDPlayback, &address, 0, nullptr, &propSize, &latencyFrames);
                if (err == noErr && latencyFrames > 0 && gDevice.sampleRate > 0)
                {
                    deviceLatencySec += (double)latencyFrames / (double)gDevice.sampleRate;
                }

                address.mSelector = 0x73616674; // kAudioDevicePropertySafetyOffset
                UInt32 safetyFrames = 0;
                propSize = sizeof(safetyFrames);
                err = ((ma_AudioObjectGetPropertyData_proc)context.coreaudio.AudioObjectGetPropertyData)(
                    (AudioObjectID)gDevice.coreaudio.deviceObjectIDPlayback, &address, 0, nullptr, &propSize, &safetyFrames);
                if (err == noErr && safetyFrames > 0 && gDevice.sampleRate > 0)
                {
                    deviceLatencySec += (double)safetyFrames / (double)gDevice.sampleRate;
                }
            }

            double totalLatency = (double)unitLatency + deviceLatencySec;
            if (totalLatency > 0.0)
            {
                return totalLatency;
            }
        }
#endif
#endif

#if (defined(_WIN32) || defined(_WIN64)) && defined(MA_HAS_WASAPI)
        if (context.backend == ma_backend_wasapi && gDevice.wasapi.pAudioClientPlayback != nullptr)
        {
            ma_IAudioClient *pAudioClient = (ma_IAudioClient*)gDevice.wasapi.pAudioClientPlayback;
            MA_REFERENCE_TIME hnsLatency = 0;
            if (SUCCEEDED(ma_IAudioClient_GetStreamLatency(pAudioClient, &hnsLatency)) && hnsLatency > 0)
            {
                return (double)hnsLatency / 10000000.0;
            }
        }
#endif

        // Return 0.0 when hardware presentation latency is not reported by the
        // active backend or stream timestamps are not yet available during warm-up.
        return 0.0;
    }

    // Engine mix quantum to hand to postinit_internal. With the render-ahead
    // ring the device period is decoupled from the engine quantum, so the
    // engine must get the *configured* quantum (aBuffer), not the device
    // period miniaudio actually negotiated. Without the ring the historical
    // behavior (actual device period) is kept.
    static unsigned int postinit_buffer_size(SoLoud::Soloud *aSoloud,
                                             unsigned int aConfiguredBuffer,
                                             unsigned int aDeviceInternalPeriod)
    {
        return aSoloud->isRenderAheadEnabled() ? aConfiguredBuffer
                                               : aDeviceInternalPeriod;
    }

    result miniaudio_init(SoLoud::Soloud *aSoloud, unsigned int aFlags, unsigned int aSamplerate, unsigned int aBuffer, unsigned int aChannels, void *pPlaybackInfos_id)
    {
        std::unique_lock<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        // Opens notification admission as well as publishing the pointer.
        // Retired again by the guard on any failure return below.
        NotificationPublishGuard notificationGuard(aSoloud);
        gDeviceClock.forget();
#if !defined(__EMSCRIPTEN__)
        // A real device: with the render-ahead ring, Soloud::init() starts
        // the render worker once the engine is ready.
        aSoloud->mRenderWorkerWanted = true;
#endif
        ma_device_config deviceConfig = ma_device_config_init(ma_device_type_playback);
        use_device_resampler(deviceConfig);
        if (pPlaybackInfos_id != NULL)
        {
            deviceConfig.playback.pDeviceID = (ma_device_id*)pPlaybackInfos_id;
        }
        deviceConfig.periodSizeInFrames =
            aSoloud->isRenderAheadEnabled() ? aSoloud->mDevicePeriodFrames : aBuffer;
        deviceConfig.playback.format    = ma_format_f32;
        deviceConfig.playback.channels  = aChannels;
        deviceConfig.sampleRate         = aSamplerate;
        deviceConfig.dataCallback       = soloud_miniaudio_audiomixer;
        deviceConfig.pUserData          = (void *)aSoloud;
        deviceConfig.noPreSilencedOutputBuffer = MA_TRUE;
        deviceConfig.noClip             = MA_TRUE;

        // deviceConfig.aaudio.usage       = ma_aaudio_usage_default;
        // deviceConfig.aaudio.contentType = ma_aaudio_content_type_default;
        // deviceConfig.aaudio.inputPreset = ma_aaudio_input_preset_default;
        deviceConfig.notificationCallback = on_notification;

        // Honor the requested performance profile (see gMiniaudioLowLatency).
        // Conservative keeps Android off the un-capturable MMAP path and gives
        // heavy DSP more headroom; the trade-off is higher output latency.
        deviceConfig.performanceProfile = gMiniaudioLowLatency.load(std::memory_order_acquire)
            ? ma_performance_profile_low_latency
            : ma_performance_profile_conservative;

#ifdef _WIN32
        // On Windows, defer the entire device initialization to avoid interfering with
        // the main thread's message pump. This fixes compatibility with plugins like
        // desktop_drop that rely on COM windowed messages.
        gDeferredConfig.config = deviceConfig;
        gDeferredConfig.useContext = false;
        gDeferredConfig.useContextConfig = false;
        gDeviceInitDeferred = true;
        gDeviceStartDeferred = false;
        
        // On Windows, start the audio device initialization in background.
        // This ensures the device is ready by the time play() is called,
        // without blocking the main thread's message pump.
        aSoloud->postinit_internal(aSamplerate, aBuffer, aFlags, aChannels);

        // The initialization thread acquires the operation mutex itself. Drop
        // this thread's ownership while waiting for it so the actual device
        // initialization and start still pass through the serialization point.
        operationLock.unlock();
        miniaudio_ensure_thread_device_started();
        operationLock.lock();

#elif defined(MA_HAS_COREAUDIO)
        if (open_engine_context() != MA_SUCCESS) {
            return UNKNOWN_ERROR;
        }
        if (ma_device_init(&context, &deviceConfig, &gDevice) != MA_SUCCESS)
        {
            close_engine_context();
            return UNKNOWN_ERROR;
        }
        installDeviceLossHooks();
        gDeviceInitialized = true;
#if defined(MA_APPLE_MOBILE)
        registerIosLifecycleObservers();
#endif
        aSoloud->postinit_internal(gDevice.sampleRate, postinit_buffer_size(aSoloud, aBuffer, gDevice.playback.internalPeriodSizeInFrames), aFlags, gDevice.playback.channels);
        ma_result startResult = start_device();
        if (startResult != MA_SUCCESS) {
            soloud_platform_log("miniaudio_init: ma_device_start failed with error %d\n", startResult);
            ma_device_uninit(&gDevice);
            close_engine_context();
            gDeviceInitialized = false;
            return UNKNOWN_ERROR;
        }
        gDeviceInitDeferred = false;
        gDeviceStartDeferred = false;
        
#elif defined(__ANDROID__)
        // When low-latency is disabled the device runs on the legacy mixer path
        // (set above). Tag the AAudio stream with the configured usage/contentType
        // (media/music by default; left unset when the app opts to manage
        // AudioAttributes externally via audio_session — see
        // miniaudio_setAndroidAAudioAttributes) and explicitly allow capture so
        // system screen recorders pick up the audio. miniaudio skips the setter
        // for `_default`, so opting out truly leaves the attributes untouched.
        // The same globals are re-applied on device changes (changeDevice_impl).
        if (!gMiniaudioLowLatency.load(std::memory_order_acquire))
        {
            deviceConfig.aaudio.usage                = gMiniaudioAAudioUsage;
            deviceConfig.aaudio.contentType          = gMiniaudioAAudioContentType;
            deviceConfig.aaudio.allowedCapturePolicy = ma_aaudio_allow_capture_by_all;
        }

        if (open_engine_context() != MA_SUCCESS) {
            return UNKNOWN_ERROR;
        }
        ma_result startResult = MA_ERROR;
        {
            // The new stream can report an error, and so queue a reroute,
            // before ma_device_init() has finished building the device.
            const ScopedRerouteHold rerouteHold;
            gDevicePerformanceProfile.store(deviceConfig.performanceProfile,
                                            std::memory_order_release);
            if (ma_device_init(&context, &deviceConfig, &gDevice) != MA_SUCCESS) {
                markDeviceTearingDown();
                closeOrphanedDeviceStreams();
            } else {
                gDeviceInitialized = true;
                aSoloud->postinit_internal(gDevice.sampleRate, postinit_buffer_size(aSoloud, aBuffer, gDevice.playback.internalPeriodSizeInFrames), aFlags, gDevice.playback.channels);
                startResult = start_device();
                if (startResult != MA_SUCCESS) {
                    soloud_platform_log("miniaudio_init: ma_device_start failed with error %d\n", startResult);
                    uninitDevice();
                }
            }
        }
        if (startResult != MA_SUCCESS) {
            close_engine_context();
            return UNKNOWN_ERROR;
        }
        gDeviceInitDeferred = false;
        gDeviceStartDeferred = false;

#elif defined(__linux__) || defined(__LINUX__)
        ma_result result = open_engine_context();
        if (result != MA_SUCCESS) {
            soloud_platform_log("miniaudio_init: ma_context_init failed with error %d\n", result);
            return UNKNOWN_ERROR;
        }
        if (ma_device_init(&context, &deviceConfig, &gDevice) != MA_SUCCESS) {
            soloud_platform_log("miniaudio_init: ma_device_init failed\n");
            close_engine_context();
            return UNKNOWN_ERROR;
        }
        installDeviceLossHooks();
        gDeviceInitialized = true;
        aSoloud->postinit_internal(gDevice.sampleRate, postinit_buffer_size(aSoloud, aBuffer, gDevice.playback.internalPeriodSizeInFrames), aFlags, gDevice.playback.channels);
        ma_result startResult = start_device();
        if (startResult != MA_SUCCESS) {
            soloud_platform_log("miniaudio_init: ma_device_start failed with error %d\n", startResult);
            ma_device_uninit(&gDevice);
            close_engine_context();
            gDeviceInitialized = false;
            return UNKNOWN_ERROR;
        }
        gDeviceInitDeferred = false;
        gDeviceStartDeferred = false;
        const char *activeBackendName = ma_get_backend_name(context.backend);
        soloud_platform_log("miniaudio_init: audio device initialized using Linux backend: %s\n", activeBackendName ? activeBackendName : "unknown");

#else
        // Other platforms
        ma_result deviceInitResult = ma_device_init(NULL, &deviceConfig, &gDevice);
        if (deviceInitResult != MA_SUCCESS)
        {
            soloud_platform_log("miniaudio_init: ma_device_init failed with error %d\n", deviceInitResult);
            return UNKNOWN_ERROR;
        }
        gDeviceInitialized = true;
#ifdef __EMSCRIPTEN__
        installDeviceLossHooks();
        // On the web the engine buffer size must match what miniaudio's
        // fixed-size callback aggregation actually delivers to the data
        // callback, which is `periodSizeInFrames` from the device config
        // (aBuffer). With the AudioWorklet backend the async worklet startup
        // rewrites the descriptor and shrinks `internalPeriodSizeInFrames` to
        // the 128-frame render quantum; using that value would misreport the
        // engine buffer size (it drives scheduling, timing and buffer sizing
        // throughout the engine) while the data callback is invoked with
        // aBuffer frames. With the ScriptProcessorNode backend
        // aBuffer == internalPeriodSizeInFrames, so this is a no-op there.
        // When aBuffer is 0 (AUTO) both the aggregation and SoLoud fall back
        // to the internal period, so use it.
        const unsigned int postinitBufferSize =
            aBuffer != 0 ? aBuffer : gDevice.playback.internalPeriodSizeInFrames;
        aSoloud->postinit_internal(gDevice.sampleRate, postinitBufferSize, aFlags, gDevice.playback.channels);
#else
        aSoloud->postinit_internal(gDevice.sampleRate, postinit_buffer_size(aSoloud, aBuffer, gDevice.playback.internalPeriodSizeInFrames), aFlags, gDevice.playback.channels);
#endif
        ma_result startResult = start_device();
        if (startResult != MA_SUCCESS) {
            soloud_platform_log("miniaudio_init: ma_device_start failed with error %d\n", startResult);
            ma_device_uninit(&gDevice);
            gDeviceInitialized = false;
            return UNKNOWN_ERROR;
        }
        gDeviceInitDeferred = false;
        gDeviceStartDeferred = false;
#endif

        // The engine now owns a teardown hook that will retire notifications,
        // so the guard must not do it on the way out.
        notificationGuard.commit();
        aSoloud->mBackendCleanupFunc = soloud_miniaudio_deinit;
        aSoloud->mBackendPauseFunc   = soloud_miniaudio_pause;
        aSoloud->mBackendResumeFunc  = soloud_miniaudio_resume;
        aSoloud->mBackendClockFunc   = soloud_miniaudio_clock;
        aSoloud->mBackendString = "MiniAudio";
        return 0;
    }

    // Call on the thread of a successful ma_device_init(NULL, ...) of gDevice.
    //
    // miniaudio's context calls CoInitializeEx() on the thread that creates it
    // and CoUninitialize() on the thread that uninitializes it, and a device
    // opened without a context owns one. On Windows the device is opened on a
    // helper thread (miniaudio_init_thread_func) or on whatever thread
    // replaces it (miniaudio_changeDevice_impl), and closed on the caller of
    // deinit() or changeDevice(): that thread then lost a COM reference it
    // never gave, and the one opening the device kept one it never asked
    // for. On Flutter's platform thread, an OLE single-threaded apartment,
    // COM was torn down under the host.
    //
    // So the reference is given back right away on the thread that took it,
    // and the context is told it holds none: ma_device_uninit() then leaves
    // every thread's COM alone. The device's WASAPI objects live on: they are
    // free-threaded, and miniaudio's worker thread, in the MTA from before
    // ma_device_init() returns until ma_device_uninit() joins it, keeps the
    // MTA alive.
    static void release_device_com_reference()
    {
#if defined(MA_WIN32) && !defined(MA_XBOX) && (defined(MA_WIN32_DESKTOP) || defined(MA_WIN32_GDK))
        ma_context *deviceContext = gDevice.pContext;
        if (deviceContext == nullptr || !gDevice.isOwnerOfContext)
            return;
        // What ma_context_uninit() checks before its CoUninitialize().
        long &coInitializeResult = deviceContext->win32.CoInitializeResult;
        if (coInitializeResult == S_OK || coInitializeResult == S_FALSE)
        {
            ma_CoUninitialize(deviceContext);
            coInitializeResult = RPC_E_CHANGED_MODE;
        }
#endif
    }

    // Background thread function to initialize the audio device
    static void miniaudio_init_thread_func()
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        std::lock_guard<std::mutex> lock(gInitMutex);
        
        if (!gDeviceInitDeferred)
            return;

        if (ma_device_init(NULL, &gDeferredConfig.config, &gDevice) == MA_SUCCESS)
        {
            release_device_com_reference();
            gDeviceInitialized = true;
            // Start the device after initialization
            if (ma_device_get_state(&gDevice) != ma_device_state_started)
            {
                ma_result startResult = start_device();
                if (startResult != MA_SUCCESS) {
                    soloud_platform_log("miniaudio_init_thread_func: ma_device_start failed with error %d\n", startResult);
                    ma_device_uninit(&gDevice);
                    gDeviceInitialized = false;
                    return;
                }
            }
            gDeviceInitDeferred = false;
            gDeviceStartDeferred = false;
        }
    }

    // Ensure the device is started. Called on first audio operation on Windows.
    // On Windows, this runs device init on a background thread to avoid blocking the message pump.
    result miniaudio_ensure_thread_device_started()
    {
        if (!gDeviceInitDeferred.load(std::memory_order_acquire))
            return 0; // Already initialized and started

        // Create a background thread to initialize and start the device
        // This prevents the main thread's message pump from being blocked
        if (gInitThread == nullptr)
        {
            gInitThread = new std::thread(miniaudio_init_thread_func);
            
            // Wait for the thread to complete (with reasonable timeout)
            // The thread uses a mutex to protect device access
            if (gInitThread && gInitThread->joinable())
            {
                gInitThread->join();
                delete gInitThread;
                gInitThread = nullptr;
            }
        }

        // Verify the device is ready
        if (gDeviceInitDeferred.load(std::memory_order_acquire))
            return UNKNOWN_ERROR; // Init failed
            
        return 0;
    }

    result miniaudio_changeDevice_impl(void *pPlaybackInfos_id)
    {
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        SoLoud::Soloud *currentSoloud =
            gSoloud.load(std::memory_order_acquire);
        if (currentSoloud == nullptr)
            return UNKNOWN_ERROR;

        // The device is about to be replaced, so there is nothing for a
        // reroute to do; one queued now would only run against the
        // replacement. The hold outlives the session boundary below, so a
        // reroute the replacement's stream queues during its initialization
        // runs once notifications are open again, and its "rerouted" is not
        // dropped.
        markDeviceTearingDown();
        const ScopedRerouteHold rerouteHold;

        // Every caller that replaces gDevice comes through here -- the public
        // changeDevice() and the stale-device rebuild inside
        // performAudioDeviceStart() alike -- so this one boundary covers them
        // all.
        DeviceSessionBoundary sessionBoundary(currentSoloud);

        // Stop the device before uninitializing to ensure clean shutdown
        if (ma_device_get_state(&gDevice) != ma_device_state_stopped)
        {
            stop_device_and_wait(currentSoloud);
        }

        // SoLoud's audio-thread mutex is deliberately NOT held across the swap
        // below, even though it guards the mixer, because it does not protect
        // `gDevice`: the data callback reaches the engine through
        // `pDevice->pUserData` and takes that mutex itself inside
        // `Soloud::mix()`, and `ma_device_uninit()` already guarantees the
        // callback has stopped before it returns. Holding it here only starves
        // the audio thread, and on Android that is fatal: on AAudio's legacy
        // (non-MMAP) path a stream reports STARTED only once its first data
        // callback has run, so a held mutex makes that callback block,
        // `ma_device_start()` time out after 5s, and the cleanup
        // `ma_device_uninit()` then wait forever on the very callback the
        // caller is blocking. That deadlock is the Android ANR.
        uninitDevice();
        gDeviceClock.forget();
        // No device exists between the uninit and the init below, so don't
        // leave `deinit()` polling for a "stopped" notification that can no
        // longer arrive.
        gDeviceStopped.store(true, std::memory_order_release);

        ma_device_config deviceConfig = ma_device_config_init(ma_device_type_playback);
        use_device_resampler(deviceConfig);
        deviceConfig.playback.pDeviceID = (ma_device_id *)pPlaybackInfos_id;
        // With the render-ahead ring the device period is the small configured
        // one, decoupled from the engine mix quantum (mBufferSize).
        deviceConfig.periodSizeInFrames =
            currentSoloud->isRenderAheadEnabled()
                ? currentSoloud->mDevicePeriodFrames
                : currentSoloud->mBufferSize;
        deviceConfig.playback.format    = ma_format_f32;
        deviceConfig.playback.channels  = currentSoloud->mChannels;
        deviceConfig.sampleRate         = currentSoloud->mSamplerate;
        deviceConfig.dataCallback       = soloud_miniaudio_audiomixer;
        deviceConfig.pUserData          = (void *)currentSoloud;
        deviceConfig.notificationCallback = on_notification;
        deviceConfig.noPreSilencedOutputBuffer = MA_TRUE;
        deviceConfig.noClip             = MA_TRUE;

        // Preserve the performance profile chosen at init across device changes,
        // otherwise switching the output device would silently revert to the
        // default low-latency/MMAP path (see gMiniaudioLowLatency).
        deviceConfig.performanceProfile = gMiniaudioLowLatency.load(std::memory_order_acquire)
            ? ma_performance_profile_low_latency
            : ma_performance_profile_conservative;
#if defined(__ANDROID__)
        if (!gMiniaudioLowLatency.load(std::memory_order_acquire))
        {
            // Re-apply the SAME attributes chosen at init so a device change
            // doesn't silently revert them. If the app opted out
            // (miniaudio_setAndroidAAudioAttributes(0)), these are `_default`
            // and miniaudio leaves them unset — so an externally-managed
            // configuration (e.g. via audio_session) is preserved across device
            // changes rather than being forced back to media/music.
            deviceConfig.aaudio.usage                = gMiniaudioAAudioUsage;
            deviceConfig.aaudio.contentType          = gMiniaudioAAudioContentType;
            deviceConfig.aaudio.allowedCapturePolicy = ma_aaudio_allow_capture_by_all;
        }
#endif

        ma_result result;
        gDevicePerformanceProfile.store(deviceConfig.performanceProfile,
                                        std::memory_order_release);
#if defined(MA_HAS_COREAUDIO) || defined(__ANDROID__) || defined(__linux__) || defined(__LINUX__)
        // Use the existing context on CoreAudio (macOS/iOS), Android, and Linux
        // to preserve session/category/backend settings
        result = ma_device_init(&context, &deviceConfig, &gDevice);
#else
        // On other platforms, use NULL context (default behavior)
        result = ma_device_init(NULL, &deviceConfig, &gDevice);
        if (result == MA_SUCCESS)
            release_device_com_reference();
#endif
        if (result != MA_SUCCESS)
        {
            soloud_platform_log(
                "miniaudio_changeDevice_impl: ma_device_init failed with error %d\n",
                result);
            gDeviceInitialized.store(false, std::memory_order_release);
            markDeviceTearingDown();
            closeOrphanedDeviceStreams();
            return UNKNOWN_ERROR;
        }

        installDeviceLossHooks();
        gDeviceInitialized.store(true, std::memory_order_release);
        gDeviceStopped.store(true, std::memory_order_release);
        expect_device_fill();
        // Leave the replacement device stopped. Player's serialized lifecycle
        // coordinator decides whether active playback, an in-flight timeout,
        // or indefinite keep-alive policy requires it to be started.
        return 0;
    }

    result miniaudio_changeLinuxBackend_impl(int aBackend)
    {
#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
        std::lock_guard<std::recursive_mutex> operationLock(gDeviceOperationMutex);
        SoLoud::Soloud *currentSoloud =
            gSoloud.load(std::memory_order_acquire);
        if (currentSoloud == nullptr)
            return UNKNOWN_ERROR;

        // The backend the running device uses, to go back to if the new one
        // cannot be opened.
        const bool hadContext = gEngineContextInitialized;
        const int previousBackend = gLinuxContextBackend;

        gLinuxAudioBackend.store(aBackend, std::memory_order_release);

        DeviceSessionBoundary sessionBoundary(currentSoloud);

        if (ma_device_get_state(&gDevice) != ma_device_state_stopped)
        {
            stop_device_and_wait(currentSoloud);
        }

        ma_device_uninit(&gDevice);
        gDeviceClock.forget();
        gDeviceInitialized.store(false, std::memory_order_release);
        gDeviceStopped.store(true, std::memory_order_release);

        close_engine_context();

        ma_device_config deviceConfig = ma_device_config_init(ma_device_type_playback);
        use_device_resampler(deviceConfig);
        deviceConfig.playback.pDeviceID = nullptr;
        deviceConfig.periodSizeInFrames =
            currentSoloud->isRenderAheadEnabled()
                ? currentSoloud->mDevicePeriodFrames
                : currentSoloud->mBufferSize;
        deviceConfig.playback.format    = ma_format_f32;
        deviceConfig.playback.channels  = currentSoloud->mChannels;
        deviceConfig.sampleRate         = currentSoloud->mSamplerate;
        deviceConfig.dataCallback       = soloud_miniaudio_audiomixer;
        deviceConfig.pUserData          = (void *)currentSoloud;
        deviceConfig.notificationCallback = on_notification;
        deviceConfig.noPreSilencedOutputBuffer = MA_TRUE;
        deviceConfig.noClip             = MA_TRUE;

        deviceConfig.performanceProfile = gMiniaudioLowLatency.load(std::memory_order_acquire)
            ? ma_performance_profile_low_latency
            : ma_performance_profile_conservative;

        // Opens the context and the default device on the backend currently
        // stored in gLinuxAudioBackend.
        auto openOnStoredBackend = [&](const char *what) -> bool {
            ma_result ctxRes = open_engine_context();
            if (ctxRes != MA_SUCCESS) {
                soloud_platform_log("miniaudio_changeLinuxBackend_impl: %s: ma_context_init failed with error %d\n", what, ctxRes);
                return false;
            }
            ma_result devRes = ma_device_init(&context, &deviceConfig, &gDevice);
            if (devRes != MA_SUCCESS)
            {
                soloud_platform_log(
                    "miniaudio_changeLinuxBackend_impl: %s: ma_device_init failed with error %d\n",
                    what, devRes);
                close_engine_context();
                return false;
            }
            installDeviceLossHooks();
            gDeviceInitialized.store(true, std::memory_order_release);
            gDeviceStopped.store(true, std::memory_order_release);
            return true;
        };

        if (!openOnStoredBackend("new backend"))
        {
            // Leave the engine on the device it had: reopen the previous
            // backend (stopped, like a successful switch; the caller starts
            // it again when playback needs it) and keep it as the choice.
            gLinuxAudioBackend.store(previousBackend, std::memory_order_release);
            if (hadContext && openOnStoredBackend("restoring previous backend"))
            {
                const char *restoredName = ma_get_backend_name(context.backend);
                soloud_platform_log("miniaudio_changeLinuxBackend_impl: switch failed, back on Linux backend: %s\n", restoredName ? restoredName : "unknown");
            }
            return UNKNOWN_ERROR;
        }

        const char *activeBackendName = ma_get_backend_name(context.backend);
        soloud_platform_log("miniaudio_changeLinuxBackend_impl: switched to Linux backend: %s\n", activeBackendName ? activeBackendName : "unknown");
        return 0;
#else
        (void)aBackend;
        return 0;
#endif
    }
};
#endif
