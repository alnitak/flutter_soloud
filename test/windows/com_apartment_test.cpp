// The COM state of the threads that drive the engine (Windows). Links the
// whole plugin (bindings.cpp, player.cpp, SoLoud, miniaudio) and drives it
// through the C entry points Dart uses.
//
// miniaudio's context calls CoInitializeEx() on the thread that creates it
// and CoUninitialize() on the thread that uninitializes it, and a device
// opened without a context owns one. The engine must leave the COM state of
// the calling thread as it found it: a thread of the host app (Flutter's
// platform thread is an OLE single-threaded apartment) must not lose a COM
// reference, nor be put in an apartment it did not ask for.
//
// Each case runs on a thread of its own, which first sets up COM the way the
// case says (MTA, OLE STA or none), then drives the engine and asks
// CoInitializeEx() again: S_FALSE says COM is still initialized on the thread,
// S_OK that it is not.
//
//   1. initEngine() and dispose() on an MTA thread, three times.
//   2. The same on an OLE STA thread, as Flutter's platform thread.
//   3. changeDevice() and then dispose().
//   4. stopAudioDevice() / startAudioDevice() and then dispose().
//   5. A thread with no COM: it must still have none after initEngine() and
//      changeDevice().
//
// The engine must also really play after each step. Needs an audio output
// device: without one the test prints SKIPPED. No assets.
//
//   powershell -ExecutionPolicy Bypass -File test\windows\com_apartment_test.ps1 [-Asan]
//
// Before the fix (former bug M9) dispose() and changeDevice() uninitialized
// COM on the calling thread once more than they initialized it, and
// changeDevice() left a thread with no COM in the MTA.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "bindings.h"
#include "enums.h"

#include <windows.h>
#include <ole2.h>
#include <mmdeviceapi.h>

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <thread>

static int gChecks = 0, gFailures = 0, gRan = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++gChecks;                                                             \
        if (!(cond)) {                                                         \
            ++gFailures;                                                       \
            std::printf("  FAIL [%s:%d] %s: ", __FILE__, __LINE__, #cond);     \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

static long long nowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// A call that never returns cannot be caught from inside: abort instead of
// hanging the suite.
static std::atomic<long long> gDeadline{0};
static std::atomic<const char *> gStep{""};
static void watchdog()
{
    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const long long d = gDeadline.load();
        if (d != 0 && nowMs() > d)
        {
            std::printf("  FAIL: '%s' blocked past its budget (hang)\n", gStep.load());
            std::fflush(stdout);
            ExitProcess(3);
        }
    }
}
struct Guarded
{
    Guarded(const char *what, int ms)
    {
        gStep = what;
        gDeadline = nowMs() + ms;
    }
    ~Guarded() { gDeadline = 0; }
};

// --- COM state of the current thread ----------------------------------------

enum class Com
{
    initialized,    // in the apartment asked for
    notInitialized, // no COM at all
    otherApartment, // initialized, in the other apartment
};

static const char *comName(Com c)
{
    switch (c)
    {
    case Com::initialized: return "initialized";
    case Com::notInitialized: return "not initialized";
    default: return "in the other apartment";
    }
}

// The COM state of this thread, left as it was: CoInitializeEx() takes one
// more reference when COM is initialized (S_FALSE) or the first one when it is
// not (S_OK), and either is given back at once.
static Com comState(DWORD apartment)
{
    const HRESULT hr = CoInitializeEx(nullptr, apartment);
    if (hr == S_FALSE || hr == S_OK) CoUninitialize();
    if (hr == S_FALSE) return Com::initialized;
    if (hr == S_OK) return Com::notInitialized;
    return Com::otherApartment;
}

// --- engine -------------------------------------------------------------------

// The callbacks own what they are given.
static void onVoiceEnded(unsigned int, double) {}
static void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h, uint64_t *c)
{
    std::free(e);
    std::free(n);
    std::free(h);
    std::free(c);
}
static void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }

static int64_t gOwner = 0;

static bool bringUp()
{
    prepareEngineInit(++gOwner);
    PlayerErrors e;
    {
        Guarded g("initEngine", 15000);
        e = initEngine(-1, 44100, 2048, 2, 0, 0, 0);
    }
    if (e != noError)
    {
        std::printf("  initEngine() -> %d\n", e);
        return false;
    }
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, gOwner);
    return true;
}

static void tearDown()
{
    Guarded g("dispose", 15000);
    if (isInited()) dispose();
}

// The engine clock advances only while the device pulls audio.
static bool engineClockRuns(double minSeconds = 0.1, int budgetMs = 3000)
{
    const double start = getEngineTime();
    const long long end = nowMs() + budgetMs;
    while (nowMs() < end)
    {
        if (getEngineTime() - start >= minSeconds) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return false;
}

static void playTone()
{
    unsigned hash = 0, handle = 0;
    if (loadWaveform(0, false, 1.0f, 1.0f, &hash) != noError) return;
    play(hash, 0, 0.05f, 0, false, true, 0, 0, -1, -1, 1.0f, &handle);
}

static void onThread(const std::function<void()> &body)
{
    std::thread(body).join();
}

static size_t renderEndpointCount()
{
    size_t count = 0;
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *en = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void **)&en)))
    {
        IMMDeviceCollection *col = nullptr;
        if (SUCCEEDED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)))
        {
            UINT n = 0;
            col->GetCount(&n);
            count = n;
            col->Release();
        }
        en->Release();
    }
    if (SUCCEEDED(init)) CoUninitialize();
    return count;
}

// --- cases --------------------------------------------------------------------

// Cases 1 and 2: initEngine() and dispose(), three times, on a thread that
// set COM up in [apartment] (with OleInitialize() when [ole]).
static void testInitDispose(const char *name, DWORD apartment, bool ole)
{
    std::printf("initEngine() and dispose() on %s\n", name);
    onThread([&] {
        const HRESULT hr = ole ? OleInitialize(nullptr) : CoInitializeEx(nullptr, apartment);
        if (FAILED(hr))
        {
            std::printf("  not run: COM setup failed (0x%08lx)\n", (unsigned long)hr);
            return;
        }
        gRan++;
        for (int cycle = 1; cycle <= 3; cycle++)
        {
            if (!bringUp())
            {
                CHECK(false, "cycle %d: initEngine() failed", cycle);
                break;
            }
            playTone();
            CHECK(engineClockRuns(), "cycle %d: the engine plays", cycle);
            Com c = comState(apartment);
            CHECK(c == Com::initialized,
                  "cycle %d: COM %s on the thread after initEngine()", cycle, comName(c));
            tearDown();
            c = comState(apartment);
            CHECK(c == Com::initialized,
                  "cycle %d: COM %s on the thread after dispose()", cycle, comName(c));
            // Give the thread its reference back, so the next cycle starts
            // from the same state.
            if (c == Com::notInitialized)
            {
                if (ole) OleInitialize(nullptr);
                else CoInitializeEx(nullptr, apartment);
            }
        }
        if (comState(apartment) == Com::initialized)
        {
            if (ole) OleUninitialize();
            else CoUninitialize();
        }
    });
}

// Case 3: changeDevice() to the default device, then dispose().
static void testChangeDevice()
{
    std::printf("changeDevice() and dispose() on an MTA thread\n");
    onThread([] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        gRan++;
        if (!bringUp())
        {
            CHECK(false, "initEngine() failed");
            CoUninitialize();
            return;
        }
        PlayerErrors e;
        {
            Guarded g("changeDevice", 15000);
            e = changeDevice(-1);
        }
        CHECK(e == noError, "changeDevice(-1) -> %d", e);
        if (e == noError)
        {
            startAudioDevice();
            playTone();
            CHECK(engineClockRuns(), "the engine plays after changeDevice()");
        }
        Com c = comState(COINIT_MULTITHREADED);
        CHECK(c == Com::initialized, "COM %s on the thread after changeDevice()", comName(c));
        tearDown();
        c = comState(COINIT_MULTITHREADED);
        CHECK(c == Com::initialized, "COM %s on the thread after dispose()", comName(c));
        if (c == Com::initialized) CoUninitialize();
    });
}

// Case 4: the device stopped and started again, then dispose().
static void testStopStart()
{
    std::printf("stopAudioDevice() / startAudioDevice() and dispose() on an MTA thread\n");
    onThread([] {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        gRan++;
        if (!bringUp())
        {
            CHECK(false, "initEngine() failed");
            CoUninitialize();
            return;
        }
        PlayerErrors e;
        {
            Guarded g("stopAudioDevice", 15000);
            e = stopAudioDevice(1);
        }
        CHECK(e == noError, "stopAudioDevice(1) -> %d", e);
        {
            Guarded g("startAudioDevice", 15000);
            e = startAudioDevice();
        }
        CHECK(e == noError, "startAudioDevice() -> %d", e);
        playTone();
        CHECK(engineClockRuns(), "the engine plays after startAudioDevice()");
        tearDown();
        const Com c = comState(COINIT_MULTITHREADED);
        CHECK(c == Com::initialized, "COM %s on the thread after dispose()", comName(c));
        if (c == Com::initialized) CoUninitialize();
    });
}

// Case 5: a thread that never initialized COM must not end up with it: had
// the engine left it in the MTA, the thread could no longer become an STA
// (OleInitialize() would fail with RPC_E_CHANGED_MODE).
static void testThreadWithoutCom()
{
    std::printf("a thread with no COM\n");
    onThread([] {
        gRan++;
        if (!bringUp())
        {
            CHECK(false, "initEngine() failed");
            return;
        }
        Com c = comState(COINIT_APARTMENTTHREADED);
        CHECK(c == Com::notInitialized, "COM %s on the thread after initEngine()", comName(c));
        PlayerErrors e;
        {
            Guarded g("changeDevice", 15000);
            e = changeDevice(-1);
        }
        CHECK(e == noError, "changeDevice(-1) -> %d", e);
        if (e == noError)
        {
            startAudioDevice();
            playTone();
            CHECK(engineClockRuns(), "the engine plays after changeDevice()");
        }
        c = comState(COINIT_APARTMENTTHREADED);
        CHECK(c == Com::notInitialized, "COM %s on the thread after changeDevice()", comName(c));
        tearDown();
        c = comState(COINIT_APARTMENTTHREADED);
        CHECK(c == Com::notInitialized, "COM %s on the thread after dispose()", comName(c));
    });
}

int main()
{
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::thread(watchdog).detach();

    if (renderEndpointCount() == 0)
    {
        std::printf("SKIPPED: no active audio output device\n");
        return 0;
    }

    testInitDispose("an MTA thread", COINIT_MULTITHREADED, false);
    testInitDispose("an OLE STA thread (as Flutter's platform thread)", COINIT_APARTMENTTHREADED,
                    true);
    testChangeDevice();
    testStopStart();
    testThreadWithoutCom();

    std::printf("%d case(s) run, %d checks, %d failed\n", gRan, gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
