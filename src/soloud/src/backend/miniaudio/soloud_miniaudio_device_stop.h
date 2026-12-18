// Starting and stopping a miniaudio device that may have stopped by itself:
// workarounds for https://github.com/mackron/miniaudio/issues/1223.
//
// A backend driven by miniaudio's worker thread (WASAPI, ALSA, PulseAudio,
// ...) stops through a handshake: ma_device_stop() sets the state to
// stopping, wakes the worker and waits on stopEvent, which the worker signals
// once it has stopped. But the worker signals it after every stop, also after
// one it makes by itself when the device fails (lost, or taken by another
// client in exclusive mode), when nobody waits. The event is auto-reset, so
// that signal stays, and the next ma_device_stop() takes it at once: it
// returns while the worker is still running, and every later stop is one
// signal behind. Then:
//
// - ma_device_stop() empties the device's intermediary buffer
//   (playback.intermediaryBufferLen = 0) after its wait. Done while the
//   worker is between its copy out of that buffer and its subtraction of what
//   it copied, it wraps the length, and every following callback of the
//   worker reads further past the end of the buffer, until the app crashes in
//   ma_device__on_data() (flutter_soloud#663).
// - Another ma_device_stop() of the device, which is still stopping, fails
//   miniaudio's assert that it is started (a build without NDEBUG aborts),
//   and a start leaves it stopped.
//
// A second bug of ma_device_stop(), in the same issue: if the device stops by
// itself after ma_device_stop() has checked that it is started and before it
// sets the state to stopping, the worker's "stopped" is overwritten. The
// worker then waits for the next start, and the state stays at stopping for
// good: a start finds the device neither started nor stopped, and leaves it
// silent. The window is a few instructions wide, but a device that keeps
// failing hits it (on a Mac, one stop in about 36000 when one write in eight
// fails).
//
// So:
// - drainStaleStopSignal() takes the signal nobody waited for off stopEvent,
//   so that ma_device_stop() waits for the worker again. startDevice() calls
//   it after each start, which also covers the stops miniaudio makes itself
//   (WASAPI's, when the device is unplugged), and stopDevice() before each
//   stop, for a device that miniaudio itself restarted.
// - stopDevice() does not stop a device that is stopping, and it, like the
//   other callers of waitWhileStopping() in soloud_miniaudio.cpp, waits until
//   the worker has stopped it.
// - stopDevice() puts the state back to stopped when its ma_device_stop()
//   returns with the device still stopping: after the drain, the signal that
//   ma_device_stop() took is the one the worker posted once it had stopped.
//   The stops miniaudio makes itself can still leave the state at stopping:
//   soloud_miniaudio.cpp then reports a start as failed, and the Player opens
//   the device again.
//
// Asynchronous backends (AAudio, Core Audio, Web Audio) are stopped when
// ma_device_stop() returns: there these add nothing.
//
// TODO(miniaudio#1223): the drain, the state put back to stopped and the wait
// while the device is stopping (the other workaround for the same bug, from
// flutter_soloud 5.6.0) exist only because of these two bugs of
// ma_device_stop(). Remove them once the vendored miniaudio.h fixes both:
// ma_device_stop() must wait until the worker has really stopped the device
// (the issue proposes to loop on ma_event_wait() until the state is stopped),
// and must move the state from started to stopping with a compare-and-swap,
// returning at once if it fails (the device stopped by itself). The loop alone
// is not enough: in the second bug it waits forever. Then delete this header,
// wait_while_device_stopping() and the failed starts of a device left at
// stopping, and start and stop gDevice in soloud_miniaudio.cpp with
// ma_device_start() and ma_device_stop() alone.
// Together with https://github.com/mackron/miniaudio/issues/1210 (see
// TODO(miniaudio#1210) in soloud_miniaudio.cpp: the iOS route change handler
// that reads the audio session), these are the open miniaudio bugs that the
// device code of soloud_miniaudio.cpp works around: once both are fixed, that
// code can be rewritten without workarounds.
//
// Include after miniaudio.h, in a file that defines MINIAUDIO_IMPLEMENTATION.

#pragma once

#include <chrono>
#include <thread>

namespace soloud_device_stop
{
    /// Takes off [device]'s stopEvent a signal that nobody waited for.
    ///
    /// TODO(miniaudio#1223): remove (see the top of this file). It reads the
    /// layout of miniaudio's ma_event: check it when miniaudio is updated.
    inline void drainStaleStopSignal(ma_device *device)
    {
#if !defined(MA_NO_THREADING)
        if (device == NULL || device->pContext == NULL ||
            ma_context_is_backend_asynchronous(device->pContext))
            return;
        // ma_device_start() and ma_device_stop() hold startStopLock for as
        // long as they wait on the device's events: while it is held, nobody
        // waits on stopEvent, and a signal on it is one nobody took. The
        // worker posts its signal before it waits for the next start, so
        // after a start nothing of the stops before it is still to come.
        ma_mutex_lock(&device->startStopLock);
#if defined(MA_WIN32)
        // An auto-reset event: a wait that times out at once resets it.
        WaitForSingleObject((HANDLE)device->stopEvent, 0);
#else
        // What ma_event_wait() does, without waiting when it is not signaled.
        pthread_mutex_lock((pthread_mutex_t *)&device->stopEvent.lock);
        device->stopEvent.value = 0;
        pthread_mutex_unlock((pthread_mutex_t *)&device->stopEvent.lock);
#endif
        ma_mutex_unlock(&device->startStopLock);
#else
        (void)device;
#endif
    }

    /// Waits, for at most [timeout], while [device] is stopping. Returns
    /// false if it is still stopping then.
    ///
    /// TODO(miniaudio#1223): remove, with its callers (see the top of this
    /// file).
    inline bool waitWhileStopping(ma_device *device,
                                  std::chrono::milliseconds timeout = std::chrono::seconds(2))
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (ma_device_get_state(device) == ma_device_state_stopping)
        {
            if (std::chrono::steady_clock::now() >= deadline)
                return false;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return true;
    }

    /// ma_device_start([device]), then drainStaleStopSignal().
    ///
    /// TODO(miniaudio#1223): replace with ma_device_start() (see the top of
    /// this file).
    inline ma_result startDevice(ma_device *device)
    {
        const ma_result result = ma_device_start(device);
        drainStaleStopSignal(device);
        return result;
    }

    /// ma_device_stop([device]), returning only once the device has stopped,
    /// or after waitWhileStopping()'s timeout, which sets [stillStopping].
    /// A device that is stopping is not stopped again.
    ///
    /// TODO(miniaudio#1223): replace with ma_device_stop() (see the top of
    /// this file).
    inline ma_result stopDevice(ma_device *device, bool *stillStopping = nullptr)
    {
        ma_result result = MA_SUCCESS;
        if (ma_device_get_state(device) != ma_device_state_stopping)
        {
            drainStaleStopSignal(device);
            result = ma_device_stop(device);
            // The second bug at the top of this file: the device stopped by
            // itself while ma_device_stop() set the state to stopping, over
            // the worker's "stopped". After the drain, the signal
            // ma_device_stop() waited for is the one the worker posted once
            // it had stopped, so the worker is waiting for the next start:
            // write the "stopped" it lost. An asynchronous backend's
            // ma_device_stop() sets it itself.
            if (device->pContext != NULL && !ma_context_is_backend_asynchronous(device->pContext))
                ma_atomic_device_state_compare_and_swap(&device->state, ma_device_state_stopping,
                                                        ma_device_state_stopped);
        }
        const bool stopped = waitWhileStopping(device);
        if (stillStopping != nullptr)
            *stillStopping = !stopped;
        return result;
    }
} // namespace soloud_device_stop
