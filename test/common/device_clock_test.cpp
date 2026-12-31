// Standalone native test for the clocked plays against the clock of the output
// device (src/soloud/include/soloud_clocked_anchor.h and
// src/soloud/src/backend/miniaudio/soloud_miniaudio_device_clock.h).
//
// The clocked plays put the sounds of an app on the engine's clock, which counts
// what the device has taken: as far apart as they were played, to the sample. A
// device that starts takes at once the audio that fills its own buffers, so its
// first sounds need room for that; then it runs a little faster or slower than
// the time, or stands still for a while, and the sounds have to stay with it.
//
// No audio hardware and no waits: a simulated device asks for audio at the times
// measured on real ones, the clock is the test's, and the engine mixes on the
// null backend. Half an hour of sounds takes a second.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/device_clock_test.sh

#include "soloud.h"
#include "soloud_audiosource.h"

#include "../../src/soloud/src/backend/miniaudio/soloud_miniaudio_device_clock.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace {

using soloud_device_clock::DeviceClock;

constexpr unsigned int kRate = 44100;

int gFailures = 0;
int gAssertions = 0;

#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

int64_t nsOf(double ms) { return (int64_t)std::llround(ms * 1e6); }
double msOf(double frames) { return frames * 1000.0 / kRate; }

// ---- Devices ---------------------------------------------------------------

// How a device asks for audio when it starts.
struct Model {
    const char *name;
    unsigned int buffer;     // the engine's buffer, in frames
    unsigned int period;     // frames of each request
    double firstMs;          // the first request, from when it is asked to start
    std::vector<double> at;  // the first requests, in ms from the first one;
                             // then one comes every period
    double ppm = 0;          // how much faster than the time its clock runs, in
                             // parts per million
    double burstMs = 0;      // the device takes its audio this often, so the
                             // requests come late, all together
    double stopMs = 1e12;    // from then on, in ms from the start,
    double stoppedMs = 0;    // it takes nothing for this long
    unsigned int more = 0;   // or takes this many requests more, at once
    unsigned int ahead = 0;  // frames that the engine mixes ahead (the ring)
    unsigned int expected = 0; // frames that the backend expects it to take when
                             // it starts, before it ever has
};

const Model kModels[] = {
    {"Galaxy S22, 2048 frames", 2048, 2048, 17, {0, 11, 44, 84, 144, 184, 224}},
    {"Galaxy S22, 1024 frames", 1024, 1024, 16,
     {0, 0, 14, 27, 48, 70, 90, 127, 147, 168, 187, 208}},
    {"Mac, 2048 frames", 2048, 2048, 72, {0, 0}},
    {"Mac, 256 frames", 512, 256, 31, {0, 0}},
    {"three periods at once", 2048, 2048, 1, {0, 0, 0}},
    {"one period at a time", 1024, 1024, 0, {0}},
};

// The same phone, whose engine works with a buffer larger than the requests:
// its first start, in init(), and the ones after the device has been idle.
const Model kColdStart = {"Galaxy S22, first start", 1764, 1024, 13, {0, 0, 21}};
const Model kLaterStart = {"Galaxy S22, later start", 1764, 1024, 3,
                           {0, 0, 14, 27, 48, 70, 90, 127, 147, 168, 187, 208}};

// The time of request [k] of [model], in ms from when it is asked to start.
double requestMs(const Model &model, size_t k)
{
    const size_t last = model.at.size() - 1;
    if (k <= last)
        return model.firstMs + model.at[k];
    const double faster = 1 + model.ppm * 1e-6;
    const double periodMs = msOf(model.period) / faster;
    const auto steady = [&](size_t request) {
        double ms = model.at[last] + (double)(request - last) * periodMs;
        if (model.burstMs > 0)
            ms = std::ceil(ms * faster / model.burstMs) * model.burstMs / faster;
        return model.firstMs + ms;
    };
    const double ms = steady(k);
    if (ms < model.stopMs)
        return ms;
    if (model.more == 0)
        return ms + model.stoppedMs;
    // The requests that are more than they should come together.
    return std::max(k - last > model.more ? steady(k - model.more) : 0, model.stopMs);
}

// How far ahead of the time the device is, in frames, [ms] after it was asked
// to start (requests made at that very time included).
double aheadAt(const Model &model, double ms)
{
    double taken = 0;
    for (size_t k = 0; requestMs(model, k) <= ms; ++k)
        taken += model.period;
    return taken - ms * kRate / 1000.0;
}

// How much further it gets, from [ms] on.
double furtherFrom(const Model &model, double ms)
{
    const double now = aheadAt(model, ms);
    double most = now;
    for (size_t k = 0; requestMs(model, k) < 400; ++k)
    {
        if (requestMs(model, k) > ms)
            most = std::max(most, aheadAt(model, requestMs(model, k)));
    }
    return most - now;
}

// Starts [clock] at [startMs] and gives it the requests that [model] makes in
// [runMs].
void run(DeviceClock &clock, const Model &model, double startMs, double runMs)
{
    clock.start(nsOf(startMs), kRate);
    for (size_t k = 0; requestMs(model, k) < runMs; ++k)
        clock.take(model.period, nsOf(startMs + requestMs(model, k)));
}

// How far ahead of the time [model] gets, from when it is asked to start.
double mostAhead(const Model &model) { return furtherFrom(model, 0) + aheadAt(model, 0); }

// ---- The measure -----------------------------------------------------------

// Nothing is known of a device until it has started once. Then what is left of
// a start is known at any time of it, and before it.
void testTheStartIsMeasured()
{
    for (const Model &model : kModels)
    {
        DeviceClock clock;
        EXPECT(clock.fill(0) == 0, "%s: %u frames known before any start", model.name,
               clock.fill(0));
        run(clock, model, 1000, 500);
        clock.stop();

        const double most = mostAhead(model);
        const double before = std::max(most, 0.0);
        EXPECT(std::fabs(clock.fill(nsOf(2000)) - before) <= 2,
               "%s: stopped, %u frames expected ahead, not %.0f", model.name,
               clock.fill(nsOf(2000)), before);

        // The second start, looked at every ms.
        const double start = 3000;
        clock.start(nsOf(start), kRate);
        size_t k = 0;
        for (double ms = 0; ms < 245; ms += 1)
        {
            for (; requestMs(model, k) <= ms; ++k)
                clock.take(model.period, nsOf(start + requestMs(model, k)));
            const double expected = furtherFrom(model, ms);
            const double left = clock.fill(nsOf(start + ms));
            EXPECT(left >= expected - 2, "%s: %.0f ms from the start %.0f frames left, not %.0f",
                   model.name, ms, left, expected);
            // Until the device has got as far as it does, that is exact.
            if (aheadAt(model, ms) + expected >= most - 1)
                EXPECT(left <= expected + 2,
                       "%s: %.0f ms from the start %.0f frames left, only %.0f come", model.name,
                       ms, left, expected);
        }
        // The start is over.
        for (; requestMs(model, k) < 500; ++k)
            clock.take(model.period, nsOf(start + requestMs(model, k)));
        EXPECT(clock.fill(nsOf(start + 510)) == 0, "%s: %u frames left once started", model.name,
               clock.fill(nsOf(start + 510)));

        // Of another device nothing is known.
        clock.stop();
        clock.forget();
        EXPECT(clock.fill(nsOf(9000)) == 0, "%s: %u frames known of another device", model.name,
               clock.fill(nsOf(9000)));
    }
}

// A device that gets [ahead] frames ahead of the time when it starts.
Model startOf(double ahead)
{
    return {"", 2048, 2048, msOf(2048 * 3 - ahead), {0, 0, 0}};
}

// The starts of a device are not all the same. These are the ones of a Galaxy S22
// in a row, in ms: what is known of them stays above most of them, and does not
// keep every sound waiting for the worst.
void testTheStartsDiffer()
{
    DeviceClock clock;
    const double starts[] = {59.5, 98.3, 81.1, 79.3, 90.3, 89.0, 83.0, 95.0, 78.0, 86.0,
                             91.0, 80.0, 88.0, 97.0, 82.0, 85.0, 93.0, 79.0, 87.0, 90.0};
    int above = 0, count = 0;
    double at = 1000;
    for (const double ms : starts)
    {
        const double known = msOf(clock.fill(nsOf(at - 1)));
        if (count++ > 1)
        {
            EXPECT(known >= 75 && known <= 95, "after %d starts, %.1f ms are known", count, known);
            above += known + 10 >= ms ? 1 : 0;
        }
        run(clock, startOf(ms * kRate / 1000), at, 500);
        clock.stop();
        at += 1000;
    }
    EXPECT(above >= count - 3, "only %d of %d starts are within 10 ms of what was known", above,
           count - 2);
}

// Of a device that has never started is known what its backend expects of it, for
// one second at the most. Its starts correct that, and what is expected of it
// does not count any more.
void testTheFirstStartIsExpected()
{
    const Model less = startOf(60 * 44.1);
    DeviceClock clock;
    clock.expect(4000, kRate);
    EXPECT(clock.fill(nsOf(0)) == 4000, "%u frames known, not the 4000 expected",
           clock.fill(nsOf(0)));
    run(clock, less, 1000, 500);
    clock.stop();
    const unsigned int known = clock.fill(nsOf(2000));
    EXPECT(known < 4000 && known > mostAhead(less) + 500,
           "%u frames known after a start of %.0f, 4000 expected", known, mostAhead(less));
    clock.expect(20000, kRate);
    EXPECT(clock.fill(nsOf(3000)) == known, "%u frames known, not %u: what is expected still counts",
           clock.fill(nsOf(3000)), known);

    clock.forget();
    clock.expect(0, kRate); // the backend cannot tell
    EXPECT(clock.fill(nsOf(4000)) == 0, "%u frames known of another device",
           clock.fill(nsOf(4000)));
    clock.expect(0xffffffffu, kRate);
    EXPECT(clock.fill(nsOf(5000)) == kRate, "%u frames known, not one second",
           clock.fill(nsOf(5000)));
}

// A start that fails, or that is stopped before the device asks for anything,
// leaves what was known. One that is cut short counts only if it had already
// gone further.
void testAStartThatDoesNotTellIsIgnored()
{
    const Model &model = kModels[0];
    DeviceClock clock;
    run(clock, model, 0, 500);
    clock.stop();
    const unsigned int known = clock.fill(nsOf(1000));
    EXPECT(known > model.period, "only %u frames known", known);

    clock.start(nsOf(2000), kRate);
    clock.stop();
    EXPECT(clock.fill(nsOf(2500)) == known, "%u frames after a start that failed, not %u",
           clock.fill(nsOf(2500)), known);

    // Audio asked for while the device stops is not of a start.
    clock.take(1 << 20, nsOf(2600));
    EXPECT(clock.fill(nsOf(2700)) == known, "%u frames after a request while stopped, not %u",
           clock.fill(nsOf(2700)), known);

    run(clock, startOf(100), 3000, 100);
    clock.stop();
    EXPECT(clock.fill(nsOf(4000)) == known, "%u frames after a start cut short, not %u",
           clock.fill(nsOf(4000)), known);
    run(clock, startOf(known + 1000), 5000, 100);
    clock.stop();
    EXPECT(std::fabs(clock.fill(nsOf(6000)) - known - 500.0) <= 2,
           "%u frames after a start cut short, that went %u further", clock.fill(nsOf(6000)), 1000u);
}

// A device that asks for audio without end, or never, or hours after it was
// asked to start: the counts stay in range, and the room under one second.
void testTheRoomIsLimited()
{
    DeviceClock clock;
    clock.start(0, kRate);
    for (int k = 0; k < 200; ++k)
        clock.take(2048, nsOf(k * 0.1));
    clock.stop();
    EXPECT(clock.fill(nsOf(1000)) <= kRate, "%u frames of room", clock.fill(nsOf(1000)));
    EXPECT(clock.fill(nsOf(1000)) >= kRate - 1, "%u frames of room", clock.fill(nsOf(1000)));

    clock.start(nsOf(2000), kRate);
    const int64_t hours = nsOf(2000 + 48 * 3600 * 1000.0);
    EXPECT(clock.fill(hours) <= kRate, "%u frames of room", clock.fill(hours));
    clock.take(2048, hours);
    EXPECT(clock.fill(hours) <= kRate, "%u frames of room", clock.fill(hours));
}

// What a device has gained is known to less than a ms, with requests that come
// one a period or in bursts, some seconds after it has gained it.
void testWhatTheDeviceGainsIsMeasured()
{
    for (const double burstMs : {0.0, 40.0})
    {
        for (const double ppm : {-1000.0, -50.0, 0.0, 50.0, 1000.0})
        {
            Model model = {"", 2048, 2048, 20, {0, 0}};
            model.ppm = ppm;
            model.burstMs = burstMs;
            DeviceClock clock;
            clock.start(0, kRate);
            double worst = 0;
            for (size_t k = 0; requestMs(model, k) < 600000; ++k)
            {
                const double ms = requestMs(model, k);
                clock.take(model.period, nsOf(ms));
                // Between 2 and 10 s ago, at the ends of the averages.
                const double late = std::fabs(ppm) * 1e-6 * 10000;
                const double off = msOf((double)clock.gained()) - ppm * 1e-6 * ms;
                worst = std::max(worst, std::fabs(off) - late);
            }
            EXPECT(worst < 0.9, "%+.0f ppm, a burst every %.0f ms: %.2f ms off", ppm, burstMs,
                   worst);
        }
    }

    // It stands still for 100 ms, or for the hours that the system sleeps, which
    // is not a matter of its clock.
    for (const double stoppedMs : {100.0, 7200000.0})
    {
        Model model = {"", 2048, 2048, 20, {0, 0}};
        model.stopMs = 20000;
        model.stoppedMs = stoppedMs;
        DeviceClock clock;
        run(clock, model, 0, 20000 + stoppedMs + 20000);
        const double lost = stoppedMs > 1000 ? 0 : -stoppedMs;
        EXPECT(std::fabs(msOf((double)clock.gained()) - lost) < 0.5,
               "stopped for %.0f ms, the device has gained %.1f ms", stoppedMs,
               msOf((double)clock.gained()));
        // The anchors of before the next start do not see it change.
        const int64_t gained = clock.gained();
        clock.stop();
        clock.start(nsOf(1e8), kRate);
        EXPECT(clock.gained() == gained, "a start changes what was gained");
    }
}

// A device whose own period is longer than the requests makes several of them in
// a row, and one that starts makes more. How many frames it takes in one go is
// known from the first of those, and soon after the start.
void testWhatTheDeviceTakesAtOnceIsMeasured()
{
    struct Case {
        const char *name;
        unsigned int period;
        double burstMs;  // the period of the device
        std::vector<double> at;
        unsigned int frames;
    };
    const Case cases[] = {
        // Seven requests at once, or six now and then, and all of its buffers at
        // the start.
        {"Galaxy S22, 128 frames", 128, 890 / 44.1, std::vector<double>(28, 0.0), 896},
        // Two, or one.
        {"Linux, 512 frames", 512, 950 / 44.1, {0, 0, 0, 0}, 1024},
        {"Mac, 512 frames", 512, 0, {0, 0}, 512},
        {"2048 frames", 2048, 0, {0, 0, 0}, 2048},
    };
    for (const Case &c : cases)
    {
        Model model = {c.name, 2048, c.period, 20, c.at};
        model.burstMs = c.burstMs;
        DeviceClock clock;
        EXPECT(clock.atOnce() == 0, "%s: %u frames before it has started", c.name, clock.atOnce());
        run(clock, model, 0, 21);
        EXPECT(clock.atOnce() == c.at.size() * c.period, "%s: %u frames at once as it starts",
               c.name, clock.atOnce());
        clock.forget();
        EXPECT(clock.atOnce() == 0, "%s: %u frames of another device", c.name, clock.atOnce());

        for (const double seconds : {3.0, 60.0})
        {
            run(clock, model, 100000 * seconds, seconds * 1000);
            EXPECT(clock.atOnce() >= c.frames && clock.atOnce() <= c.frames + c.period / 4,
                   "%s: %u frames at once after %.0f s, expected %u", c.name, clock.atOnce(),
                   seconds, c.frames);
            // It is the same device after a stop.
            clock.stop();
            EXPECT(clock.atOnce() >= c.frames, "%s: %u frames once stopped", c.name,
                   clock.atOnce());
        }
    }
}

// In a browser the clocked plays look at the clock of the audio context instead:
// at any moment of a buffer, and with the 10 ms or so that it mixes at once. The
// engine can have missed some buffers, that the context has played.
void testWhatABrowserGainsIsMeasured()
{
    constexpr unsigned int kBuffer = 2048;
    for (const double everyMs : {100.0, 487.0, 3000.0})
    {
        for (const int missed : {0, 3})
        {
            const double ppm = 50;
            DeviceClock clock;
            clock.start(nsOf(1000), kRate);
            const double startMs = 1300; // the context resumes later
            double expected = 0;
            for (double ms = 1000; ms < 1000 + 600000; ms += everyMs)
            {
                const double played = std::max(ms - startMs, 0.0) * (1 + ppm * 1e-6) * kRate / 1000;
                const double context = std::floor(played / 512) * 512;
                const int lost = ms > 100000 ? missed : 0;
                const int64_t mixed =
                    (int64_t)(std::ceil((context + 1) / kBuffer) - lost) * kBuffer;
                clock.look(5 + context / kRate, mixed, kBuffer, nsOf(ms));
                expected = (ms - startMs) * ppm * 1e-6 - lost * msOf(kBuffer);
            }
            EXPECT(clock.fill(nsOf(700000)) == 0, "%u frames known", clock.fill(nsOf(700000)));
            // The averages take 16 looks, and what is gained meanwhile is not in.
            const double late = std::max(8000.0, 32 * everyMs) * ppm * 1e-6;
            const double off = msOf((double)clock.gained()) - expected;
            EXPECT(std::fabs(off) < 2.5 + late, "every %.0f ms, %d buffers missed: %.1f ms off",
                   everyMs, missed, off);
        }
    }
}

// ---- The clocked plays -----------------------------------------------------

constexpr unsigned int kTickFrames = 220; // 5 ms

// A short sound: silence once it is over.
class TickInstance final : public SoLoud::AudioSourceInstance {
public:
    unsigned int getAudio(float *buffer, unsigned int samplesToRead,
                          unsigned int bufferSize) override {
        for (unsigned int ch = 0; ch < mChannels; ++ch)
            for (unsigned int i = 0; i < samplesToRead; ++i)
                buffer[ch * bufferSize + i] = offset_ + i < kTickFrames ? 0.5f : 0.0f;
        offset_ += samplesToRead;
        return samplesToRead;
    }
    bool hasEnded() override { return offset_ >= kTickFrames; }

private:
    unsigned int offset_ = 0;
};

class Tick final : public SoLoud::AudioSource {
public:
    Tick() {
        mBaseSamplerate = (float)kRate;
        mChannels = 1;
    }
    SoLoud::AudioSourceInstance *createInstance() override { return new TickInstance(); }
};

DeviceClock *gClock = nullptr;
double gNowMs = 0;

// What soloud_miniaudio.cpp tells the engine.
void clockOf(SoLoud::Soloud *, SoLoud::DeviceClockState &state)
{
    state.mNow = gNowMs / 1000;
    state.mFill = gClock->fill(nsOf(gNowMs));
    state.mGained = gClock->gained();
    state.mAtOnce = gClock->atOnce();
}

// A sound that an app plays: its time on the clock of the app, and when the app
// gets to play it, both in ms from the first one.
struct Sound {
    double timeMs;
    double calledMs;
};

// [count] sounds [spacingMs] apart, played by a timer that is late by a different
// time at each tick, up to [lateMs].
std::vector<Sound> ticks(int count, double spacingMs, double lateMs = 2.5)
{
    const double late[] = {0, 0.4, 0.1, 1, 0.25, 0.05, 0.6};
    std::vector<Sound> sounds;
    for (int k = 0; k < count; ++k)
        sounds.push_back({k * spacingMs, k * spacingMs + late[k % 7] * lateMs});
    return sounds;
}

// The same, played by a game: at the first frame, 60 times a second, that comes
// after their time.
std::vector<Sound> shots(int count, double spacingMs)
{
    std::vector<Sound> sounds;
    for (int k = 0; k < count; ++k)
        sounds.push_back({k * spacingMs, std::ceil(k * spacingMs * 0.06 - 1e-9) / 0.06});
    return sounds;
}

// Where the sounds are in the output, in frames.
typedef std::vector<long long> Onsets;

// An app that plays sounds on its own clock, on a device that has stopped. The
// simulated backend does what soloud_miniaudio.cpp does.
class Session {
public:
    explicit Session(const Model &model)
    {
        gClock = &clock_;
        gNowMs = 0;
        if (model.ahead > 0)
            engine_.setRenderAheadConfig(model.period, model.ahead);
        const SoLoud::result result =
            engine_.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER, kRate,
                         model.buffer, 2);
        EXPECT(result == SoLoud::SO_NO_ERROR, "%s: init %u", model.name, result);
        engine_.mBackendClockFunc = clockOf;
        clock_.expect(model.expected, kRate);
    }

    ~Session() { gClock = nullptr; }

    // Without what the backend tells of the device.
    void withoutTheClock() { engine_.mBackendClockFunc = nullptr; }

    // Starts the device, that does as [model], plays [sounds] and stops it. The
    // first one is played [firstMs] from the start of the device; before it if
    // negative.
    Onsets play(const Model &model, const std::vector<Sound> &sounds, double firstMs)
    {
        const double start = gNowMs + 100;
        const double end = start + firstMs + sounds.back().calledMs + 900;
        std::vector<float> out(model.period * 2);
        Onsets onsets;
        long long frame = 0, quiet = kTickFrames;
        size_t request = 0, played = 0;
        bool started = false;
        for (;;)
        {
            // What comes next: a sound, the start of the device, or a request.
            const double call = played < sounds.size()
                                    ? start + firstMs + sounds[played].calledMs : 1e300;
            const double device = started ? start + requestMs(model, request) : start;
            gNowMs = std::min(call, device);
            if (gNowMs > end)
                break;
            if (call <= device)
            {
                // The clock of the app counts from anywhere.
                EXPECT(engine_.playClocked((sounds[played].timeMs + 12345.0) / 1000.0, tick_) != 0,
                       "%s: not played", model.name);
                ++played;
                continue;
            }
            if (!started)
            {
                clock_.start(nsOf(gNowMs), kRate);
                started = true;
                continue;
            }
            if (model.ahead > 0)
            {
                clock_.take(engine_.readRenderRingForDevice_internal(out.data(), model.period),
                            nsOf(gNowMs));
            }
            else
            {
                engine_.mix(out.data(), model.period);
                clock_.take(model.period, nsOf(gNowMs));
            }
            ++request;
            for (unsigned int i = 0; i < model.period; ++i, ++frame)
            {
                if (std::fabs(out[i * 2]) < 0.01f)
                {
                    ++quiet;
                    continue;
                }
                if (quiet >= 100)
                    onsets.push_back(frame);
                quiet = 0;
            }
        }
        engine_.mClockJumps.fetch_add(1);
        clock_.stop();
        gNowMs = end;
        return onsets;
    }

    // The same, with sounds every [spacingMs].
    Onsets play(const Model &model, int count, double spacingMs, double firstMs)
    {
        return play(model, ticks(count, spacingMs), firstMs);
    }

private:
    DeviceClock clock_;
    SoLoud::Soloud engine_;
    Tick tick_; // goes before the engine that plays it
};

// How far sound [k] is from where the one before wants it, in ms.
double stepMs(const Onsets &onsets, const std::vector<Sound> &sounds, size_t k)
{
    return msOf((double)(onsets[k] - onsets[k - 1])) - (sounds[k].timeMs - sounds[k - 1].timeMs);
}

// Whether sound [k] starts where the one before wants it, to the sample.
bool isEven(const Onsets &onsets, const std::vector<Sound> &sounds, size_t k)
{
    return std::fabs(stepMs(onsets, sounds, k)) <= msOf(1.5);
}

// Checks that all the sounds were heard, and that from [from] on they are as far
// apart as they were played. Returns how many before that are not, and in
// [mostMs] by how much at the most.
int expectSpacing(const char *what, const Model &model, const Onsets &onsets,
                  const std::vector<Sound> &sounds, size_t from = 1, double *mostMs = nullptr)
{
    EXPECT(onsets.size() == sounds.size(), "%s, %s: %zu sounds heard, not %zu", model.name, what,
           onsets.size(), sounds.size());
    int uneven = 0;
    for (size_t k = 1; k < std::min(onsets.size(), sounds.size()); ++k)
    {
        if (isEven(onsets, sounds, k))
            continue;
        EXPECT(k < from, "%s, %s: sound %zu is %.2f ms off", model.name, what, k,
               stepMs(onsets, sounds, k));
        ++uneven;
        if (mostMs != nullptr)
            *mostMs = std::max(*mostMs, std::fabs(stepMs(onsets, sounds, k)));
    }
    return uneven;
}

int expectSpacing(const char *what, const Model &model, const Onsets &onsets, int count,
                  double spacingMs, size_t from = 1)
{
    return expectSpacing(what, model, onsets, ticks(count, spacingMs), from);
}

// The sounds are as far apart as they were played, whatever the time between
// them, also when the first of them is what starts the device, or comes while
// it is starting.
void testTheSoundsThatStartTheDeviceKeepTheirSpacing()
{
    std::vector<Model> models(std::begin(kModels), std::end(kModels));
    // The phone asks for small periods with the render-ahead ring.
    models.push_back({"Galaxy S22, ring", 512, 128, 17, {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
                      0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 14, 14, 14, 14, 14, 14, 14, 27,
                      27, 27, 27, 27, 27, 27}});
    models.back().ahead = 1024;
    for (const Model &model : models)
    {
        Session session(model);
        session.play(model, 1, 70, 400); // the device starts for the first time
        for (const double spacing : {37.0, 70.0, 101.5})
        {
            for (const double first : {-1.0, 0.0, 5.0, 20.0, 60.0, 95.0, 180.0, 300.0})
            {
                char what[64];
                std::snprintf(what, sizeof(what), "every %.1f ms from %.0f ms", spacing, first);
                expectSpacing(what, model, session.play(model, 12, spacing, first), 12, spacing);
            }
        }
    }
}

// The first start of a device is not known: its sounds can find their time
// past. Then they move the ones after them, by no more than they need, and soon
// none has to.
void testTheFirstStartOfADeviceRecovers()
{
    for (const Model &model : kModels)
    {
        for (const double spacing : {37.0, 70.0, 101.5})
        {
            Session session(model);
            const std::vector<Sound> sounds = ticks(120, spacing);
            const Onsets onsets = session.play(model, sounds, -1);
            const int uneven = expectSpacing("first start", model, onsets, sounds, 80);
            EXPECT(uneven <= 9, "%s: %d uneven steps in the first start", model.name, uneven);
            // The device and the latest call take more than two buffers, and one ms
            // is left to the last sound that comes late.
            const double needed =
                std::max(0.0, msOf(mostAhead(model) - 2.0 * model.buffer) + 2.5) + 1.1;
            const double moved = msOf((double)(onsets.back() - onsets[0])) - sounds.back().timeMs;
            EXPECT(moved > -0.1 && moved <= needed, "%s: the sounds move by %.1f ms, %.1f needed",
                   model.name, moved, needed);
        }
    }
}

// The first start of a phone, in init(), can take less than the others, and tells
// too little of them: what fills the buffers of the phone tells more. These are
// the starts of a Galaxy S22 with the default settings, and how late an app was with
// its calls. The second sound after the first init() was 6.76 ms off on the phone,
// and is here if nothing is expected.
void testTheStartsAfterInitAreExpected()
{
    const auto start = [](double firstMs, std::vector<double> at) {
        Model model = {"Galaxy S22, default", 1764, 2048, firstMs, at};
        model.expected = 1764 + 2048;
        return model;
    };
    struct Start {
        Model model;
        std::vector<double> lateMs; // of each sound; none in init()
    };
    const std::vector<Start> inits[] = {
        {{start(12.0, {0, 26, 75, 120, 183, 223, 263}), {}},
         {start(2.7, {0, 13, 53, 93, 153, 193, 233, 293}), {0, 6, 6, 6, 6, 7, 8, 7, 7, 7, 6, 6}},
         {start(14.6, {0, 35, 58, 98, 158, 199, 238, 298}), {0, 3, 3, 3, 3, 3, 3, 3, 3, 2, 3, 3}},
         {start(13.3, {0, 30, 54, 94, 154, 194, 235, 293}), {0, 3, 2, 1, 2, 2, 2, 2, 2, 2, 2, 2}}},
        {{start(1.7, {0, 21, 59, 100, 160, 200, 240, 300}), {}},
         {start(21.2, {0, 13, 43, 83, 143, 184, 224, 283}), {0, 2, 2, 3, 2, 2, 2, 3, 2, 3, 2, 3}},
         {start(18.7, {0, 20, 47, 87, 147, 186, 227, 287}), {0, 3, 3, 3, 4, 2, 2, 3, 3, 3, 2, 4}}}};
    for (const std::vector<Start> &starts : inits)
    {
        // The device goes idle after init(), and after each sequence.
        Session session(starts[0].model);
        session.play(starts[0].model, 1, 100, 400);
        for (size_t k = 1; k < starts.size(); ++k)
        {
            std::vector<Sound> sounds = ticks(12, 100);
            for (size_t n = 0; n < sounds.size(); ++n)
                sounds[n].calledMs = sounds[n].timeMs + starts[k].lateMs[n];
            const Model &model = starts[k].model;
            const Onsets onsets = session.play(model, sounds, 0);
            expectSpacing("after init()", model, onsets, sounds);
            // No later than for the longest of those starts.
            EXPECT(!onsets.empty() && msOf((double)onsets[0]) <= 100.5,
                   "the first sound starts after %.1f ms", msOf((double)onsets[0]));
        }
        // The app does not wait for the first start to end, or it is what starts a
        // device that has replaced another.
        for (const Start &first : starts)
        {
            for (const double playedMs : {0.0, 5.0, 20.0, 60.0, 100.0, 180.0, 300.0})
            {
                Session early(first.model);
                char what[64];
                std::snprintf(what, sizeof(what), "%.0f ms after init()", playedMs);
                expectSpacing(what, first.model, early.play(first.model, 12, 100, playedMs), 12,
                              100);
            }
        }
    }
}

// The first sound comes when the device can play it, or little later: 10 ms are
// for the calls to come. It waits for two buffers anyway.
void testTheRoomIsNotMoreThanNeeded()
{
    for (const Model &model : kModels)
    {
        Session session(model);
        session.play(model, 1, 70, 400);
        const Onsets onsets = session.play(model, 3, 70, -1);
        const double needed = mostAhead(model) + std::min(kRate / 100, model.buffer);
        const double most = std::max(needed, 2.0 * model.buffer);
        EXPECT(!onsets.empty() && std::fabs(onsets[0] - most) <= 46,
               "%s: the first sound starts after %lld frames, not %.0f", model.name,
               onsets.empty() ? -1 : onsets[0], most);
    }
}

// A start that takes more than expected, but less than the room that the sounds
// have anyway, moves nothing. A sound that comes late for that moves the ones
// after it, by what it is late for the device and not for the app.
void testALongerStartMovesOnlyWhatIsLate()
{
    Session session(kColdStart);
    session.play(kColdStart, 1, 100, 400);
    expectSpacing("longer than the first", kLaterStart, session.play(kLaterStart, 12, 100, -1), 12,
                  100);

    // 10 ms more than there is room for.
    const Model known = startOf(60 * 44.1), further = startOf(103 * 44.1);
    Session other(known);
    other.play(known, 1, 100, 400);
    std::vector<Sound> sounds = ticks(80, 100);
    double most = 0;
    int uneven = expectSpacing("further than known", further, other.play(further, sounds, -1),
                               sounds, 60, &most);
    EXPECT(uneven >= 1 && uneven <= 5, "%d uneven steps", uneven);
    EXPECT(most <= 11.5, "a step of %.1f ms", most);
    // A few starts later it is known.
    for (int start = 0; start < 3; ++start)
        other.play(further, 1, 100, -1);
    expectSpacing("then known", further, other.play(further, sounds, -1), sounds);
}

// A sound that the app plays late, by more than the room, is alone: the ones
// after it are where they would have been, but for the 5 ms that the room grows.
void testASoundPlayedLateIsAlone()
{
    const Model &model = kModels[0];
    Session session(model);
    session.play(model, 1, 100, 400);
    for (int time = 0; time < 2; ++time)
    {
        std::vector<Sound> sounds = ticks(12, 100);
        sounds[6].calledMs += 95;
        const Onsets onsets = session.play(model, sounds, -1);
        EXPECT(onsets.size() == 12, "%zu sounds heard, not 12", onsets.size());
        if (onsets.size() != 12)
            continue;
        for (size_t k = 1; k < onsets.size(); ++k)
            EXPECT(isEven(onsets, sounds, k) == (k != 6 && k != 7), "sound %zu is %.2f ms off", k,
                   stepMs(onsets, sounds, k));
        const double grown = msOf((double)(onsets[7] - onsets[5])) - 200;
        EXPECT(grown > -0.05 && grown < 5.05, "a late sound moves the ones after it by %.2f ms",
               grown);
    }
}

// A game plays what has happened since its last frame: up to 17 ms late, more
// than the first room. The room grows, once and for all.
void testTheRoomGrowsWithTheApp()
{
    const Model model = startOf(110 * 44.1); // more than two buffers
    Session session(model);
    session.play(model, 1, 100, 400);
    const std::vector<Sound> sounds = shots(400, 87);
    double most = 0;
    const int uneven = expectSpacing("game", model, session.play(model, sounds, -1), sounds, 300,
                                     &most);
    EXPECT(uneven >= 1 && uneven <= 4, "%d uneven steps", uneven);
    EXPECT(most <= 8, "a step of %.1f ms", most);
    expectSpacing("game, again", model, session.play(model, sounds, -1), sounds);
}

// Checks that [onsets], heard on a device that runs [ppm] faster than the time,
// come always as long after their time on the clock of the app, within [mostMs].
void expectOnTime(const char *what, const Model &model, const Onsets &onsets,
                  const std::vector<Sound> &sounds, double mostMs)
{
    double least = 0, most = 0, step = 0;
    const size_t count = std::min(onsets.size(), sounds.size());
    for (size_t k = 1; k < count; ++k)
    {
        const double heard = msOf((double)(onsets[k] - onsets[0])) / (1 + model.ppm * 1e-6);
        const double off = heard - (sounds[k].timeMs - sounds[0].timeMs);
        least = std::min(least, off);
        most = std::max(most, off);
        step = std::max(step, std::fabs(stepMs(onsets, sounds, k)));
    }
    EXPECT(count == sounds.size() && onsets.size() == count, "%s, %s: %zu sounds heard, not %zu",
           model.name, what, onsets.size(), sounds.size());
    EXPECT(least >= -mostMs && most <= mostMs, "%s, %s: the sounds come from %.1f ms early to %.1f late",
           model.name, what, -least, most);
    EXPECT(step <= 2, "%s, %s: a step of %.2f ms", model.name, what, step);
}

// The clock of a sound card gains or loses some tens of parts per million on the
// one of the system. The sounds stay on the clock of the app all the same, for as
// long as they are played: they used to have no room left after a quarter of an
// hour, and to come later and later with a slower one.
void testTheSoundsStayOnTheClockOfTheApp()
{
    for (const double ppm : {-300.0, -50.0, 50.0, 300.0})
    {
        for (const double burstMs : {0.0, 40.0})
        {
            Model model = kModels[0];
            model.ppm = ppm;
            model.burstMs = burstMs;
            Session session(model);
            session.play(model, 1, 100, 400);
            char what[64];
            std::snprintf(what, sizeof(what), "%+.0f ppm, a burst every %.0f ms", ppm, burstMs);
            const std::vector<Sound> sounds = ticks(3600, 500);
            // The device has gained 1 ms before the sounds follow it, and what
            // it gains in 10 s while that is measured.
            expectOnTime(what, model, session.play(model, sounds, -1), sounds,
                         1.6 + std::fabs(ppm) * 1e-2);
        }
    }
}

// In the first seconds, and for as long as the device keeps the time, the sounds
// are where they were played to the sample.
void testNothingMovesOnADeviceThatKeepsTheTime()
{
    for (const double burstMs : {0.0, 40.0})
    {
        Model model = kModels[0];
        model.burstMs = burstMs;
        Session session(model);
        session.play(model, 1, 100, 400);
        const std::vector<Sound> sounds = ticks(6000, 100);
        expectSpacing("ten minutes", model, session.play(model, sounds, -1), sounds);
    }
}

// An app may play its sounds on the clock of the engine, that goes as the device
// does: there is nothing to follow.
void testTheClockOfTheEngineIsNotFollowed()
{
    for (const double ppm : {-300.0, 300.0})
    {
        Model model = kModels[0];
        model.ppm = ppm;
        Session session(model);
        session.play(model, 1, 100, 400);
        std::vector<Sound> sounds = ticks(3600, 500);
        for (Sound &sound : sounds)
            sound.calledMs -= sound.timeMs - sound.timeMs / (1 + ppm * 1e-6);
        const Onsets onsets = session.play(model, sounds, -1);
        EXPECT(onsets.size() == sounds.size(), "%zu sounds heard, not %zu", onsets.size(),
               sounds.size());
        // Of the 540 ms that the device gains or loses, only the lateness of a
        // call can be taken for it.
        for (size_t k = 1; k < onsets.size(); ++k)
        {
            const double moved = msOf((double)(onsets[k] - onsets[0])) - sounds[k].timeMs;
            EXPECT(std::fabs(moved) <= 2.6, "%+.0f ppm: sound %zu has moved by %.1f ms", ppm, k,
                   moved);
        }
    }
}

// The device stands still for 100 ms, as when the system does not feed it in
// time: what follows would come as late for good. The sounds get back to their
// time, by less than can be heard at once. The same if it takes more at once.
void testADeviceThatStopsIsFollowed()
{
    for (const double lostMs : {100.0, -msOf(2048)})
    {
        Model model = kModels[0];
        model.stopMs = 10000;
        model.stoppedMs = std::max(lostMs, 0.0);
        model.more = lostMs < 0 ? 1 : 0;
        Session session(model);
        session.play(model, 1, 100, 400);
        const std::vector<Sound> sounds = ticks(120, 500);
        const Onsets onsets = session.play(model, sounds, -1);
        EXPECT(onsets.size() == sounds.size(), "%zu sounds heard, not %zu", onsets.size(),
               sounds.size());
        double most = 0;
        for (size_t k = 1; k < onsets.size(); ++k)
        {
            most = std::max(most, std::fabs(stepMs(onsets, sounds, k)));
            EXPECT(k < 80 || isEven(onsets, sounds, k), "sound %zu is %.2f ms off", k,
                   stepMs(onsets, sounds, k));
        }
        // At the end the sounds are where they were in the time.
        const double moved = msOf((double)(onsets.back() - onsets[0])) - sounds.back().timeMs;
        EXPECT(std::fabs(moved + lostMs) < 2.5, "with %.0f ms lost the sounds have moved by %.1f",
               lostMs, moved);
        if (lostMs > 0)
            EXPECT(most <= 10.1, "a step of %.1f ms", most);
    }
}

// The clock of the app stands still: a timer that skips the ticks it could not
// make, or a game that is paused. From then on every call is late, by the same.
// The sounds used to start with the next buffer until the clock was 2 s behind.
void testAClockThatStoodStillIsCaughtUp()
{
    for (const double lostMs : {200.0, 500.0, 1500.0})
    {
        for (const double spacing : {100.0, 487.0})
        {
            const Model &model = kModels[0];
            Session session(model);
            session.play(model, 1, 100, 400);
            const int seconds = (int)std::ceil(1000 / spacing);
            std::vector<Sound> sounds = ticks(20 + 60 * seconds, spacing);
            for (size_t k = 20; k < sounds.size(); ++k)
                sounds[k].calledMs += lostMs;
            char what[64];
            std::snprintf(what, sizeof(what), "stopped for %.0f ms, every %.0f ms", lostMs,
                          spacing);
            // Four calls and a second tell that it is so, twice at the worst.
            const size_t caught = 20 + 2 * std::max(seconds + 1, 5);
            const Onsets onsets = session.play(model, sounds, -1);
            EXPECT(onsets.size() == sounds.size(), "%s: %zu sounds heard, not %zu", what,
                   onsets.size(), sounds.size());
            for (size_t k = caught + 1; k < onsets.size(); ++k)
                EXPECT(isEven(onsets, sounds, k), "%s: sound %zu is %.2f ms off", what, k,
                       stepMs(onsets, sounds, k));
        }
    }
}

// What backend tells nothing of its device has clocked plays too: the first one
// decides, and what comes late starts at once.
void testWithoutTheClockTheAnchorStays()
{
    const Model &model = kModels[0];
    Session session(model);
    session.withoutTheClock();
    std::vector<Sound> sounds = ticks(12, 100);
    sounds[6].calledMs += 95;
    const Onsets onsets = session.play(model, sounds, 400);
    EXPECT(onsets.size() == 12, "%zu sounds heard, not 12", onsets.size());
    for (size_t k = 1; k < onsets.size(); ++k)
        EXPECT(isEven(onsets, sounds, k) == (k != 6 && k != 7), "sound %zu is %.2f ms off", k,
               stepMs(onsets, sounds, k));
    EXPECT(onsets.size() == 12 && std::llabs(onsets[7] - onsets[5] - 8820) <= 2,
           "a late sound moves the ones after it");
}

} // namespace

int main()
{
    testTheStartIsMeasured();
    testTheStartsDiffer();
    testTheFirstStartIsExpected();
    testAStartThatDoesNotTellIsIgnored();
    testTheRoomIsLimited();
    testWhatTheDeviceGainsIsMeasured();
    testWhatTheDeviceTakesAtOnceIsMeasured();
    testWhatABrowserGainsIsMeasured();
    testTheSoundsThatStartTheDeviceKeepTheirSpacing();
    testTheFirstStartOfADeviceRecovers();
    testTheStartsAfterInitAreExpected();
    testTheRoomIsNotMoreThanNeeded();
    testALongerStartMovesOnlyWhatIsLate();
    testASoundPlayedLateIsAlone();
    testTheRoomGrowsWithTheApp();
    testTheSoundsStayOnTheClockOfTheApp();
    testNothingMovesOnADeviceThatKeepsTheTime();
    testTheClockOfTheEngineIsNotFollowed();
    testADeviceThatStopsIsFollowed();
    testAClockThatStoodStillIsCaughtUp();
    testWithoutTheClockTheAnchorStays();

    std::printf("%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
