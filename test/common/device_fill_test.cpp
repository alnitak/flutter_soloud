// Standalone native test for the clocked plays that start the output device
// (src/soloud/src/backend/miniaudio/soloud_miniaudio_device_fill.h and
// Soloud::setClockedAnchor_internal()).
//
// A device that starts takes at once the audio that fills its own buffers, so
// the engine's clock gets ahead of the time. The first clocked play has to
// leave room for that, or the ones after it find their time past and start on
// the buffer grid instead of on their own sample.
//
// No audio hardware and no waits: a simulated device asks for audio at the
// times measured on real ones, the clock is the test's, and the engine mixes on
// the null backend.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/device_fill_test.sh
//
// --strict makes the checks marked KNOWN BUG fail the run.

#include "soloud.h"
#include "soloud_audiosource.h"

#include "../../src/soloud/src/backend/miniaudio/soloud_miniaudio_device_fill.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace {

constexpr unsigned int kRate = 44100;

int gFailures = 0;
int gAssertions = 0;
int gKnownBugs = 0;
bool gStrict = false;

#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

// A check that fails because of a known bug in src/ (test/KNOWN_BUGS.md).
// Reported, but fails the run only with --strict.
#define KNOWN_BUG(id, condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        if (gStrict) ++gFailures; else ++gKnownBugs; \
        std::fprintf(stderr, "  %s %s [%s:%d] " format "\n", \
                     gStrict ? "FAIL" : "KNOWN BUG", id, \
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
    const double periodMs = msOf(model.period) / (1 + model.ppm * 1e-6);
    return model.firstMs + (k <= last ? model.at[k] : model.at[last] + (k - last) * periodMs);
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

// Starts [fill] at [startMs] and gives it the requests that [model] makes in
// [runMs]. Returns how many frames further ahead than expected it told of.
int run(soloud_device_fill::DeviceFill &fill, const Model &model, double startMs, double runMs)
{
    int gain = 0;
    fill.start(nsOf(startMs), kRate, model.buffer);
    for (size_t k = 0; requestMs(model, k) < runMs; ++k)
        gain += fill.take(model.period, nsOf(startMs + requestMs(model, k)));
    return gain;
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
        soloud_device_fill::DeviceFill fill;
        EXPECT(fill.left(0) == 0, "%s: %u frames known before any start", model.name, fill.left(0));
        run(fill, model, 1000, 500);
        fill.stop();

        const double most = mostAhead(model);
        const double before = std::max(most, 0.0);
        EXPECT(std::fabs(fill.left(nsOf(2000)) - before) <= 2,
               "%s: stopped, %u frames expected ahead, not %.0f", model.name,
               fill.left(nsOf(2000)), before);

        // The second start, looked at every ms.
        const double start = 3000;
        fill.start(nsOf(start), kRate, model.buffer);
        size_t k = 0;
        for (double ms = 0; ms < 245; ms += 1)
        {
            for (; requestMs(model, k) <= ms; ++k)
                fill.take(model.period, nsOf(start + requestMs(model, k)));
            const double expected = furtherFrom(model, ms);
            const double left = fill.left(nsOf(start + ms));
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
            fill.take(model.period, nsOf(start + requestMs(model, k)));
        EXPECT(fill.left(nsOf(start + 510)) == 0, "%s: %u frames left once started", model.name,
               fill.left(nsOf(start + 510)));
    }
}

// The first start of a device tells how much further ahead it gets than the
// buffer that the clocked plays leave room for anyway. The next ones do not:
// the clocked plays knew.
void testAStartTellsWhatWasNotExpected()
{
    for (const Model &model : kModels)
    {
        soloud_device_fill::DeviceFill fill;
        const double gain = std::max(0.0, mostAhead(model) - model.buffer);
        const int first = run(fill, model, 0, 500);
        EXPECT(std::fabs(first - gain) <= 2, "%s: told of %d frames, not %.0f", model.name, first,
               gain);
        for (int again = 1; again < 4; ++again)
        {
            fill.stop();
            const int more = run(fill, model, again * 2000.0, 500);
            EXPECT(more <= 1, "%s: start %d told of %d frames", model.name, again + 1, more);
        }

        // Of another device nothing is known.
        fill.stop();
        fill.forget();
        EXPECT(fill.left(nsOf(9000)) == 0, "%s: %u frames known of another device", model.name,
               fill.left(nsOf(9000)));
        const int other = run(fill, model, 10000, 500);
        EXPECT(std::fabs(other - gain) <= 2, "%s: another device told of %d frames, not %.0f",
               model.name, other, gain);
    }

    // One that takes more than before tells of the difference.
    soloud_device_fill::DeviceFill fill;
    run(fill, kColdStart, 0, 500);
    fill.stop();
    const double known = std::max(mostAhead(kColdStart), (double)kColdStart.buffer);
    const int more = run(fill, kLaterStart, 2000, 500);
    EXPECT(std::fabs(more - (mostAhead(kLaterStart) - known)) <= 2,
           "a longer start told of %d frames, not %.0f", more, mostAhead(kLaterStart) - known);
}

// A start that fails, or that is stopped before the device asks for anything,
// leaves what was known. So does one that takes less.
void testAStartThatDoesNotTellIsIgnored()
{
    const Model &model = kModels[0];
    soloud_device_fill::DeviceFill fill;
    run(fill, model, 0, 500);
    fill.stop();
    const unsigned int known = fill.left(nsOf(1000));
    EXPECT(known > model.period, "only %u frames known", known);

    fill.start(nsOf(2000), kRate, model.buffer);
    fill.stop();
    EXPECT(fill.left(nsOf(2500)) == known, "%u frames after a start that failed, not %u",
           fill.left(nsOf(2500)), known);

    // Audio asked for while the device stops is not of a start.
    EXPECT(fill.take(1 << 20, nsOf(2600)) == 0, "a stopped device got ahead");
    EXPECT(fill.left(nsOf(2700)) == known, "%u frames after a request while stopped, not %u",
           fill.left(nsOf(2700)), known);

    const Model slow = {"slow", 2048, 2048, 0, {0}};
    run(fill, slow, 3000, 500);
    fill.stop();
    EXPECT(fill.left(nsOf(4000)) == known, "%u frames after a slower start, not %u",
           fill.left(nsOf(4000)), known);
}

// A device that asks for audio without end, or never, or hours after it was
// asked to start: the counts stay in range, and the room under one second.
void testTheRoomIsLimited()
{
    soloud_device_fill::DeviceFill fill;
    fill.start(0, kRate, 2048);
    for (int k = 0; k < 200; ++k)
        fill.take(2048, nsOf(k * 0.1));
    fill.stop();
    EXPECT(fill.left(nsOf(1000)) <= kRate, "%u frames of room", fill.left(nsOf(1000)));
    EXPECT(fill.left(nsOf(1000)) >= kRate - 1, "%u frames of room", fill.left(nsOf(1000)));

    fill.start(nsOf(2000), kRate, 2048);
    const int64_t hours = nsOf(2000 + 48 * 3600 * 1000.0);
    EXPECT(fill.left(hours) <= kRate, "%u frames of room", fill.left(hours));
    EXPECT(fill.take(2048, hours) == 0, "a device that is late got ahead");
    EXPECT(fill.left(hours) <= kRate, "%u frames of room", fill.left(hours));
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

soloud_device_fill::DeviceFill *gFill = nullptr;
double gNowMs = 0;

unsigned int leftToTake(SoLoud::Soloud *) { return gFill->left(nsOf(gNowMs)); }

// An app that plays a sound every so often on its own clock, with the first one
// starting a device, which had stopped. The simulated backend does what
// soloud_miniaudio.cpp does.
class Session {
public:
    explicit Session(const Model &model)
    {
        gFill = &fill_;
        gNowMs = 0;
        const SoLoud::result result =
            engine_.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER, kRate,
                         model.buffer, 2);
        EXPECT(result == SoLoud::SO_NO_ERROR, "%s: init %u", model.name, result);
        engine_.mBackendFillFunc = leftToTake;
    }

    ~Session() { gFill = nullptr; }

    // Starts the device, that does as [model], plays [count] sounds and stops
    // it. The first sound is played [firstMs] from the start of the device;
    // before it if negative. Sound [lateSound] is played [lateMs] late, with
    // the time it should have been played at. Returns where they are in the
    // output, in frames.
    std::vector<long long> play(const Model &model, int count, double spacingMs, double firstMs,
                                int lateSound = -1, double lateMs = 0)
    {
        std::vector<float> out;
        const double start = gNowMs + 100;
        const double end = start + firstMs + count * spacingMs + 700;
        size_t request = 0;
        int played = 0;
        bool started = false;
        for (double now = gNowMs; now < end; now += 0.5)
        {
            gNowMs = now;
            const double due = start + firstMs + played * spacingMs;
            if (played < count && now >= due + (played == lateSound ? lateMs : 0))
            {
                // The clock of the app counts from anywhere.
                EXPECT(engine_.playClocked((due + 12345.0) / 1000.0, tick_) != 0, "%s: not played",
                       model.name);
                ++played;
            }
            if (!started && now >= start)
            {
                fill_.start(nsOf(now), kRate, model.buffer);
                started = true;
            }
            while (started && now >= start + requestMs(model, request))
            {
                engine_.mClockGain.fetch_add(fill_.take(model.period, nsOf(now)));
                const size_t at = out.size();
                out.resize(at + model.period * 2);
                engine_.mix(out.data() + at, model.period);
                ++request;
            }
        }
        engine_.mClockJumps.fetch_add(1);
        fill_.stop();

        std::vector<long long> onsets;
        long long quiet = kTickFrames;
        for (size_t i = 0; i * 2 < out.size(); ++i)
        {
            if (std::fabs(out[i * 2]) < 0.01f)
            {
                ++quiet;
                continue;
            }
            if (quiet >= 100)
                onsets.push_back((long long)i);
            quiet = 0;
        }
        return onsets;
    }

private:
    soloud_device_fill::DeviceFill fill_;
    SoLoud::Soloud engine_;
    Tick tick_; // goes before the engine that plays it
};

// Whether sound [k] starts [spacingMs] after the one before, to the sample.
bool isEven(const std::vector<long long> &onsets, size_t k, double spacingMs)
{
    return std::fabs((double)(onsets[k] - onsets[k - 1]) - spacingMs * kRate / 1000.0) <= 1.5;
}

// Checks that sounds [from] and later start [spacingMs] apart.
void expectSpacing(const char *what, const Model &model, const std::vector<long long> &onsets,
                   int count, double spacingMs, size_t from = 1)
{
    EXPECT((int)onsets.size() == count, "%s, %s: %zu sounds heard, not %d", model.name, what,
           onsets.size(), count);
    for (size_t k = from; k < onsets.size(); ++k)
        EXPECT(isEven(onsets, k, spacingMs),
               "%s, %s: sound %zu starts %lld frames after the one before, not %.0f", model.name,
               what, k, onsets[k] - onsets[k - 1], spacingMs * kRate / 1000.0);
}

// The sounds are as far apart as they were played, whatever the time between
// them, also when the first of them is what starts the device, or comes while
// it is starting.
void testTheSoundsThatStartTheDeviceKeepTheirSpacing()
{
    for (const Model &model : kModels)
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
// past, but only while the device fills its buffers. The anchor moves by what
// is missing, and the ones after keep their spacing.
void testTheFirstStartOfADeviceRecovers()
{
    for (const Model &model : kModels)
    {
        for (const double spacing : {37.0, 70.0, 101.5})
        {
            Session session(model);
            const std::vector<long long> onsets = session.play(model, 16, spacing, -1);
            expectSpacing("first start", model, onsets, 16, spacing, 9);
            int uneven = 0;
            for (size_t k = 1; k < onsets.size(); ++k)
                uneven += isEven(onsets, k, spacing) ? 0 : 1;
            EXPECT(uneven <= 2, "%s: %d uneven steps in the first start", model.name, uneven);
        }
    }
}

// A start that takes more than expected, but less than the room that the sounds
// have anyway, moves nothing: it used to move the second sound by 62 ms. The
// first sound that comes late once that room is short moves the ones after it
// too, once: then they have all the room they should.
void testALongerStartMovesOnlyWhatIsLate()
{
    {
        Session session(kColdStart);
        session.play(kColdStart, 1, 100, 400);
        expectSpacing("longer than the first", kLaterStart,
                      session.play(kLaterStart, 12, 100, -1), 12, 100);
    }
    {
        Session session(kColdStart);
        session.play(kColdStart, 1, 100, 400);
        // The room left is of 13 ms, and is 40 once moved.
        const std::vector<long long> onsets = session.play(kLaterStart, 12, 100, -1, 6, 38);
        EXPECT(onsets.size() == 12, "%zu sounds heard, not 12", onsets.size());
        if (onsets.size() == 12)
        {
            for (size_t k = 1; k < 12; ++k)
                EXPECT(isEven(onsets, k, 100) == (k != 6),
                       "sound %zu starts %lld frames after the one before", k,
                       onsets[k] - onsets[k - 1]);
            const double moved = mostAhead(kLaterStart) - kLaterStart.buffer;
            EXPECT(std::fabs(onsets[6] - onsets[5] - 4410 - moved) <= 2,
                   "the late sound starts %lld frames after the one before, not %.0f",
                   onsets[6] - onsets[5], 4410 + moved);
        }
    }
    {
        // A late sound with the whole room moves alone, and only if it has to.
        Session session(kLaterStart);
        session.play(kLaterStart, 1, 100, 400);
        expectSpacing("late, in time", kLaterStart,
                      session.play(kLaterStart, 12, 100, -1, 6, 38), 12, 100);
        const std::vector<long long> onsets = session.play(kLaterStart, 12, 100, -1, 6, 95);
        EXPECT(onsets.size() == 12, "%zu sounds heard, not 12", onsets.size());
        for (size_t k = 1; k < onsets.size(); ++k)
            EXPECT(isEven(onsets, k, 100) == (k != 6 && k != 7),
                   "sound %zu starts %lld frames after the one before", k,
                   onsets[k] - onsets[k - 1]);
        EXPECT(onsets.size() == 12 && std::llabs(onsets[7] - onsets[5] - 8820) <= 2,
               "a late sound moves the ones after it");
    }
}

// The room is what the device needs, not more: the sound that starts it comes
// at the most one buffer later than the device can play it.
void testTheRoomIsNotMoreThanNeeded()
{
    for (const Model &model : kModels)
    {
        Session session(model);
        session.play(model, 1, 70, 400);
        const std::vector<long long> onsets = session.play(model, 3, 70, -1);
        const double ahead = std::max(0.0, mostAhead(model)) + model.buffer;
        const double most = std::max(ahead, 2.0 * model.buffer);
        EXPECT(!onsets.empty() && onsets[0] <= most + 100,
               "%s: the first sound starts after %lld frames, not %.0f", model.name,
               onsets.empty() ? -1 : onsets[0], most);
    }
}

// The clock of a sound card is not the one of the system, and may gain some tens
// of parts per million on it: in half an hour as much as this one in two minutes.
// The sounds should be as far apart as they were played all the same.
//
// KNOWN BUG P24: once the device has used up the room that the first sound left,
// the others find their time past, and start with the next buffer.
void testADeviceFasterThanTheTime()
{
    const Model fast = {"1000 ppm faster", 2048, 2048, 5, {0, 0}, 1000};
    Session session(fast);
    const std::vector<long long> onsets = session.play(fast, 1200, 100, 400);
    EXPECT(onsets.size() == 1200, "%s: %zu sounds heard, not 1200", fast.name, onsets.size());
    size_t firstOff = 0, off = 0;
    double most = 0;
    for (size_t k = 1; k < onsets.size(); ++k)
    {
        const double ms = std::fabs(msOf((double)(onsets[k] - onsets[k - 1])) - 100);
        most = std::max(most, ms);
        if (ms <= 1)
            continue;
        if (off++ == 0)
            firstOff = k;
    }
    KNOWN_BUG("P24", off == 0, "%s: from sound %zu on, %zu are out of place, by up to %.0f ms",
              fast.name, firstOff, off, most);
}

} // namespace

int main(int argc, char **argv)
{
    for (int i = 1; i < argc; ++i)
        gStrict = gStrict || std::strcmp(argv[i], "--strict") == 0;

    testTheStartIsMeasured();
    testAStartTellsWhatWasNotExpected();
    testAStartThatDoesNotTellIsIgnored();
    testTheRoomIsLimited();
    testTheSoundsThatStartTheDeviceKeepTheirSpacing();
    testTheFirstStartOfADeviceRecovers();
    testALongerStartMovesOnlyWhatIsLate();
    testTheRoomIsNotMoreThanNeeded();
    testADeviceFasterThanTheTime();

    std::printf("%d assertions, %d failures", gAssertions, gFailures);
    if (gKnownBugs > 0)
        std::printf(" (%d KNOWN BUG)", gKnownBugs);
    std::printf("\n");
    return gFailures == 0 ? 0 : 1;
}
