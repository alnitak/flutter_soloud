// Standalone native tests for SoLoud::TimeStretch
// (src/soloud/src/core/soloud_timestretch.cpp), the time stretch behind the
// pitch-preserving speed change: Sonic's pitch-synchronous overlap-add, driven
// directly on synthetic signals, without the mixer.
//
// Cases (pass one name to run only that one):
//
//   formats   init() and configure() take 8-192 kHz and 1-8 channels and
//             refuse the rest, and a failed init() leaves no buffers and no
//             format; buffers for 8 channels at 192 kHz fit every supported
//             format;
//   same      at speed 1 the output is the input, sample for sample, from
//             the first frame, read in pieces of any length;
//   length    from 0.05x to 20x, 8-192 kHz, 1-8 channels, the output lasts
//             the input divided by the speed: within the longest period
//             (about 15 ms) between 0.5x and 2x, within 2 ms elsewhere;
//   pitch     up to 5x a tone keeps its frequency, within |v - 1| / (2 T)
//             plus one cent, T its period in samples;
//   channels  two channels in opposite phase do not cancel out in the
//             analysis and stay opposite; equal channels stay equal;
//   changes   the speed changed on every read, and the stretch drained and
//             passed by while the source plays, leave no step larger than the
//             tone has, and no frame of the source is lost or left inside;
//   end       a source that fades out over its last 5 ms: the output fades
//             out too, with no step larger than the tone has;
//   bad       NaN and infinities in the input: the output keeps its length
//             and is finite again once they have passed; a speed that is not
//             one plays at speed 1; speeds beyond the shortest period play at
//             it, and leave no error for the speeds after them;
//   format    the source changes format while it is read: the stretch drops
//             what it holds and goes on as a new stretch would with the new
//             one, and the channels added get silence in the frames before
//             the change, also when the format comes with no frames; a format
//             that does not fit passes as it is until one that fits comes;
//   reset     reset(), and a restore refused, drop what the stretch holds;
//   given     when it reads the source, givenInRead() is what read() has
//             written so far, and 0 once read() has returned;
//   held      a source that runs out of data right after a whole read of
//             the stretch, so that it still holds a block, asks what the
//             stretch still gives, as the engine does to time the fade of a
//             stream that runs out (pauseStarvedVoice_internal): the stretch
//             then gives at most 1 ms more, also at speeds just above 1 with
//             a low voice, where it carries the largest error;
//   snapshot  restored from a snapshot, a stretch gives the same output as
//             the original from there on; captureStateInto() refills a
//             snapshot in place and refuses one of another type or too small;
//             a snapshot with no room takes the state of an empty stretch;
//             fitsSnapshot() takes only one with room for all the stretch can
//             hold;
//   alloc     nothing allocates or frees after init(): reads, drains, format
//             changes, reset(), captureStateInto() and restoreState().
//
// No audio device and no assets.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/time_stretch_test.sh [--asan] [case]

#include "soloud_timestretch.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <random>
#include <vector>

namespace {

int gFailures = 0;
int gChecks = 0;

#define CHECK(cond, ...)                                                    \
    do {                                                                    \
        ++gChecks;                                                          \
        if (!(cond)) {                                                      \
            ++gFailures;                                                    \
            std::fprintf(stderr, "    FAIL [%s:%d] %s: ", __FILE__,         \
                         __LINE__, #cond);                                  \
            std::fprintf(stderr, __VA_ARGS__);                              \
            std::fprintf(stderr, "\n");                                     \
        }                                                                   \
    } while (0)

// Allocations and frees while gCount is set (the test has one thread).
bool gCount = false;
long gAllocs = 0;
long gFrees = 0;

void *countedAlloc(std::size_t n) {
    if (gCount) gAllocs++;
    return std::malloc(n ? n : 1);
}

void countedFree(void *p) {
    if (p != nullptr && gCount) gFrees++;
    std::free(p);
}

}  // namespace

void *operator new(std::size_t n) {
    void *p = countedAlloc(n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void *operator new[](std::size_t n) {
    void *p = countedAlloc(n);
    if (p == nullptr) throw std::bad_alloc();
    return p;
}
void *operator new(std::size_t n, const std::nothrow_t &) noexcept { return countedAlloc(n); }
void *operator new[](std::size_t n, const std::nothrow_t &) noexcept { return countedAlloc(n); }
void operator delete(void *p) noexcept { countedFree(p); }
void operator delete[](void *p) noexcept { countedFree(p); }
void operator delete(void *p, std::size_t) noexcept { countedFree(p); }
void operator delete[](void *p, std::size_t) noexcept { countedFree(p); }
void operator delete(void *p, const std::nothrow_t &) noexcept { countedFree(p); }
void operator delete[](void *p, const std::nothrow_t &) noexcept { countedFree(p); }

namespace {

using SoLoud::TimeStretch;
using SoLoud::TimeStretchSnapshot;

constexpr double kPi = 3.14159265358979323846;
constexpr unsigned kMax = MAX_CHANNELS;
constexpr unsigned kBlock = 512;
const int kRates[] = {8000, 11025, 16000, 22050, 44100, 48000, 96000, 192000};

std::mt19937 gRng(20261215);
double uniform(double a, double b) { return std::uniform_real_distribution<double>(a, b)(gRng); }
double logUniform(double a, double b) { return std::exp(uniform(std::log(a), std::log(b))); }

// The longest period at this rate, in frames: a pitch of 65 Hz.
int longestPeriod(int rate) { return std::max(std::max(2, rate / 400) + 1, rate / 65); }

// One segment of a source: planar frames of one format.
struct Segment {
    float rate;
    unsigned channels;
    unsigned frames;
    std::vector<float> x;  // channel c at [c * frames]
    float at(unsigned c, unsigned i) const { return x[(size_t)c * frames + i]; }
};

Segment tone(float rate, unsigned channels, double seconds, double freq, bool noisy = false,
             bool wholeBlocks = false) {
    unsigned frames = (unsigned)(rate * seconds);
    if (wholeBlocks) frames -= frames % kBlock;
    Segment s{rate, channels, frames, {}};
    s.x.resize((size_t)s.frames * channels);
    double ph = 0;
    for (unsigned i = 0; i < s.frames; i++) {
        ph += 2 * kPi * freq / rate;
        for (unsigned c = 0; c < channels; c++) {
            double v = noisy ? 0.5 * std::sin(ph + c) + 0.2 * std::sin(2 * ph) + uniform(-0.05, 0.05)
                             : 0.5 * std::sin(ph);
            s.x[(size_t)c * s.frames + i] = (float)v;
        }
    }
    return s;
}

// A source made of segments, read in order. A segment's format is reported
// from its first frame on; after the last one the format of the last stays.
// gapEvery: every that many reads the source gives nothing (no data for now).
struct Source {
    std::vector<Segment> segs;
    size_t seg = 0;
    unsigned pos = 0;
    unsigned reads = 0;
    unsigned gapEvery = 0;
    // A format the source reports while it has no frames yet (an automatic
    // format not known yet), until the first segment.
    bool unknownFirst = false;
    unsigned unknownReads = 0;
    // Each segment after the first is reported first with no frames (a
    // stream that has taken a new format and has no data of it yet).
    bool emptyChange = false;
    bool announced = false;

    long long total() const {
        long long n = 0;
        for (auto &s : segs) n += s.frames;
        return n;
    }

    static unsigned int read(void *u, float *buf, unsigned frames, unsigned stride,
                             unsigned *channels, float *rate) {
        Source *s = static_cast<Source *>(u);
        s->reads++;
        if (s->unknownFirst && s->unknownReads > 0) {
            s->unknownReads--;
            *channels = 0;
            *rate = 44100;
            return 0;
        }
        if (s->gapEvery && s->reads % s->gapEvery == 0) {
            const Segment &g = s->segs[std::min(s->seg, s->segs.size() - 1)];
            *channels = g.channels;
            *rate = g.rate;
            return 0;
        }
        while (s->seg + 1 < s->segs.size() && s->pos >= s->segs[s->seg].frames) {
            s->seg++;
            s->pos = 0;
            s->announced = false;
        }
        const Segment &g = s->segs[s->seg];
        if (s->emptyChange && s->seg > 0 && !s->announced) {
            s->announced = true;
            *channels = g.channels;
            *rate = g.rate;
            return 0;
        }
        const unsigned k = std::min(frames, g.frames - std::min(g.frames, s->pos));
        for (unsigned c = 0; c < g.channels; c++)
            std::memcpy(buf + (size_t)c * stride, g.x.data() + (size_t)c * g.frames + s->pos,
                        sizeof(float) * k);
        s->pos += k;
        *channels = g.channels;
        *rate = g.rate;
        return k;
    }
};

// What the stretch gave, planar, one vector per channel, with the channel
// count of each read.
struct Output {
    std::vector<std::vector<float>> ch = std::vector<std::vector<float>>(kMax);
    size_t frames() const { return ch[0].size(); }
};

// Reads until the stretch gives nothing twice in a row and the source is
// done. speedAt(read index) and pieceAt(read index) choose each read.
template <class Speed, class Piece>
Output play(TimeStretch &ts, Source &src, Speed speedAt, Piece pieceAt, int maxReads = 2000000) {
    Output out;
    std::vector<float> buf((size_t)kBlock * kMax);
    int idle = 0;
    for (int k = 0; k < maxReads && idle < 3; k++) {
        const unsigned n = pieceAt(k);
        const unsigned got = ts.read(buf.data(), n, kBlock, speedAt(k), Source::read, &src);
        for (unsigned c = 0; c < kMax; c++)
            out.ch[c].insert(out.ch[c].end(), buf.begin() + (size_t)c * kBlock,
                             buf.begin() + (size_t)c * kBlock + got);
        idle = got == 0 ? idle + 1 : 0;
    }
    return out;
}

Output playAt(TimeStretch &ts, Source &src, double v) {
    return play(ts, src, [=](int) { return v; }, [](int) { return kBlock; });
}

// Frequency by zero crossings, over the middle 80% of x.
double frequency(const std::vector<float> &x, double rate, size_t from = 0, size_t to = 0) {
    if (to == 0) to = x.size();
    const size_t n = to - from;
    double first = -1, last = -1;
    int count = 0;
    for (size_t i = from + n / 10 + 1; i < from + n * 9 / 10; i++) {
        if (x[i - 1] < 0 && x[i] >= 0) {
            const double t = (double)(i - 1) + -x[i - 1] / (double)(x[i] - x[i - 1]);
            if (first < 0) first = t;
            last = t;
            count++;
        }
    }
    return count < 3 ? 0 : (count - 1) * rate / (last - first);
}

// The output frames at the end that come from the silence the stretch puts
// after the end of its source, at speeds down to vMin. Steps there are not
// measured: a tone that stops without fading out has one anyway.
size_t tailFrames(int rate, double vMin) {
    return (size_t)((2 * longestPeriod(rate) + kBlock) / vMin) + kBlock;
}

double largestStep(const std::vector<float> &x, size_t from, size_t to) {
    double step = 0;
    for (size_t i = from + 1; i < to && i < x.size(); i++)
        step = std::max(step, (double)std::fabs(x[i] - x[i - 1]));
    return step;
}

// Whether out holds, from frame at, the channels of g as they are.
bool holds(const Output &out, size_t at, const Segment &g, size_t frames) {
    if (at + frames > out.frames() || frames > g.frames) return false;
    for (unsigned c = 0; c < g.channels; c++)
        if (std::memcmp(out.ch[c].data() + at, g.x.data() + (size_t)c * g.frames,
                        sizeof(float) * frames) != 0)
            return false;
    return true;
}

// How many frames from frame at of a and frame 0 of b are the same in the
// first channels.
size_t sameFrames(const Output &a, size_t at, const Output &b, unsigned channels) {
    size_t n = 0;
    while (at + n < a.frames() && n < b.frames()) {
        for (unsigned c = 0; c < channels; c++)
            if (a.ch[c][at + n] != b.ch[c][n]) return n;
        n++;
    }
    return n;
}

std::unique_ptr<TimeStretch> stretchFor(float rate, unsigned channels, bool largest = false) {
    std::unique_ptr<TimeStretch> ts(new TimeStretch);
    const SoLoud::result r = largest ? ts->init(192000.f, 8) : ts->init(rate, channels);
    CHECK(r == SoLoud::SO_NO_ERROR, "init(%g, %u) = %d", largest ? 192000.0 : (double)rate,
          largest ? 8u : channels, (int)r);
    CHECK(ts->configure(rate, channels), "configure(%g, %u)", (double)rate, channels);
    return ts;
}

void caseFormats() {
    TimeStretch ts;
    CHECK(!ts.fits(44100, 2), "fits before init");
    // A failed init() leaves nothing of the stretch before it.
    CHECK(ts.init(48000, 2) == SoLoud::SO_NO_ERROR && ts.configure(44100, 2),
          "init and configure before the failed ones");
    CHECK(ts.init(7999.f, 2) == SoLoud::INVALID_PARAMETER, "7999 Hz");
    CHECK(ts.init(192001.f, 2) == SoLoud::INVALID_PARAMETER, "192001 Hz");
    CHECK(ts.init(44100, 0) == SoLoud::INVALID_PARAMETER, "0 channels");
    CHECK(ts.init(44100, kMax + 1) == SoLoud::INVALID_PARAMETER, "%u channels", kMax + 1);
    CHECK(ts.init(std::nanf(""), 2) == SoLoud::INVALID_PARAMETER, "NaN rate");
    CHECK(ts.init(INFINITY, 2) == SoLoud::INVALID_PARAMETER, "infinite rate");
    CHECK(!ts.isConfigured() && !ts.fits(44100, 2) && !ts.fits(8000, 1),
          "configured, or with buffers, after a failed init");
    {
        // Without buffers the source passes as it is, at any speed.
        Source src;
        src.segs.push_back(tone(44100, 2, 0.05, 300, true));
        Output o = playAt(ts, src, 1.5);
        const Segment &g = src.segs[0];
        bool same = o.frames() == g.frames;
        for (unsigned c = 0; c < 2 && same; c++)
            same = std::memcmp(o.ch[c].data(), g.x.data() + (size_t)c * g.frames,
                               sizeof(float) * g.frames) == 0;
        CHECK(same, "after a failed init the source does not pass as it is (%zu frames of %u)",
              o.frames(), g.frames);
        std::unique_ptr<TimeStretchSnapshot> snap(ts.captureState());
        CHECK(snap != nullptr && ts.captureStateInto(snap.get()),
              "no snapshot of a stretch without buffers");
        CHECK(!ts.restoreState(snap.get()), "a snapshot restored on a stretch without buffers");
    }
    CHECK(TimeStretch::supports(8000, 1) && TimeStretch::supports(192000, kMax),
          "the limits are supported");
    CHECK(!TimeStretch::supports(7999.9f, 1) && !TimeStretch::supports(192000.1f, 1),
          "beyond the limits");

    CHECK(ts.init(48000, 2) == SoLoud::SO_NO_ERROR, "init(48000, 2)");
    CHECK(!ts.isConfigured(), "init leaves the stretch without a format");
    CHECK(ts.fits(48000, 2) && ts.fits(8000, 1) && ts.fits(44100, 2), "lower formats fit");
    CHECK(!ts.fits(48001, 2) && !ts.fits(48000, 3), "higher formats do not");
    CHECK(ts.configure(22050, 1) && ts.isConfigured() && ts.getSamplerate() == 22050 &&
              ts.getChannels() == 1,
          "configure(22050, 1)");
    CHECK(!ts.configure(96000, 2) && !ts.isConfigured(), "configure beyond the buffers");

    // Buffers for the largest format fit every supported one, and the
    // output is the same as with buffers for the format itself.
    for (int rate : kRates) {
        for (unsigned ch : {1u, 2u, 5u, 8u}) {
            Source a, b;
            a.segs.push_back(tone((float)rate, ch, 0.4, 210, true));
            b = a;
            auto small = stretchFor((float)rate, ch);
            auto big = stretchFor((float)rate, ch, true);
            const double v = 1.7;
            Output oa = playAt(*small, a, v), ob = playAt(*big, b, v);
            bool same = oa.frames() == ob.frames();
            for (unsigned c = 0; c < ch && same; c++) same = oa.ch[c] == ob.ch[c];
            CHECK(same, "%d Hz, %u channels: buffers for 192 kHz and 8 channels give other samples",
                  rate, ch);
        }
    }
}

void caseSame() {
    for (int rate : kRates) {
        for (unsigned ch : {1u, 2u, 8u}) {
            Source src;
            src.segs.push_back(tone((float)rate, ch, 0.3, 330, true));
            auto ts = stretchFor((float)rate, ch);
            std::mt19937 g(rate + ch);
            Output o = play(*ts, src, [](int) { return 1.0; },
                            [&](int) { return 1 + (unsigned)(g() % kBlock); });
            const Segment &s = src.segs[0];
            bool same = o.frames() == s.frames;
            for (unsigned c = 0; c < ch && same; c++)
                same = std::memcmp(o.ch[c].data(), s.x.data() + (size_t)c * s.frames,
                                   sizeof(float) * s.frames) == 0;
            CHECK(same, "%d Hz, %u channels: %zu frames out of %u, not the same samples", rate, ch,
                  o.frames(), s.frames);
        }
    }
}

void caseLength() {
    double nearWorst = 0, farWorst = 0;
    for (int r = 0; r < 1500; r++) {
        const int rate = kRates[gRng() % 8];
        const unsigned ch = r % 5 == 0 ? 1 + (unsigned)(gRng() % kMax) : 1;
        const double v = logUniform(0.05, 20);
        Source src;
        src.segs.push_back(tone((float)rate, ch, uniform(0.02, 1.5), uniform(60, 500), true));
        auto ts = stretchFor((float)rate, ch);
        Output o = playAt(*ts, src, v);
        const double due = src.segs[0].frames / v;
        const double err = std::fabs((double)o.frames() - due) / rate * 1000;
        const bool near = v > 0.5 && v < 2;
        const double tol = near ? longestPeriod(rate) * 1000.0 / rate : 2.0;
        double &worst = near ? nearWorst : farWorst;
        worst = std::max(worst, err);
        CHECK(err <= tol, "%d Hz, %u channels, %.3fx, %u frames: %zu out, %.1f due (%.2f ms off)",
              rate, ch, v, src.segs[0].frames, o.frames(), due, err);
    }
    std::printf("    worst error of the length: %.1f ms between 0.5x and 2x, %.2f ms elsewhere\n",
                nearWorst, farWorst);
}

void casePitch() {
    double worst = 0;
    for (int r = 0; r < 600; r++) {
        const int rate = kRates[gRng() % 8];
        const double f = uniform(70, 390), v = logUniform(0.05, 5);
        Source src;
        src.segs.push_back(tone((float)rate, 1, std::max(1.0, 1.2 * v), f));
        auto ts = stretchFor((float)rate, 1);
        Output o = playAt(*ts, src, v);
        const double got = frequency(o.ch[0], rate);
        const double err = std::fabs(got / f - 1);
        const double tol = std::fabs(v - 1) / (2 * rate / f) + (std::pow(2.0, 1 / 1200.0) - 1);
        worst = std::max(worst, err / tol);
        CHECK(err <= tol, "%d Hz, tone %.1f Hz, %.3fx: %.2f Hz out (error %.5f, tolerance %.5f)",
              rate, f, v, got, err, tol);
    }
    std::printf("    worst pitch error: %.2f of the tolerance\n", worst);
}

void caseChannels() {
    for (int rate : {16000, 44100, 96000}) {
        for (double v : {0.6, 1.5, 3.0}) {
            // Opposite phase: the mix of the analysis does not cancel out.
            Source src;
            Segment s = tone((float)rate, 2, 1.2, 180);
            for (unsigned i = 0; i < s.frames; i++) s.x[s.frames + i] = -s.x[i];
            src.segs.push_back(s);
            auto ts = stretchFor((float)rate, 2);
            Output o = playAt(*ts, src, v);
            const double got = frequency(o.ch[0], rate);
            const double tol = std::fabs(v - 1) / (2 * rate / 180.0) + 0.0006;
            CHECK(std::fabs(got / 180 - 1) <= tol, "opposite phase, %d Hz, %.1fx: %.2f Hz out",
                  rate, v, got);
            bool opposite = true;
            for (size_t i = 0; i < o.frames() && opposite; i++)
                opposite = o.ch[1][i] == -o.ch[0][i];
            CHECK(opposite, "opposite phase, %d Hz, %.1fx: the channels are no longer opposite",
                  rate, v);

            // Eight equal channels stay equal.
            Source eq;
            Segment e = tone((float)rate, 8, 0.6, 240, false);
            for (unsigned c = 1; c < 8; c++)
                std::memcpy(e.x.data() + (size_t)c * e.frames, e.x.data(), sizeof(float) * e.frames);
            eq.segs.push_back(e);
            auto t8 = stretchFor((float)rate, 8);
            Output o8 = playAt(*t8, eq, v);
            bool equal = o8.frames() > 0;
            for (unsigned c = 1; c < 8 && equal; c++) equal = o8.ch[c] == o8.ch[0];
            CHECK(equal, "8 equal channels, %d Hz, %.1fx: they differ", rate, v);
        }
    }
}

// The largest step allowed, for tones up to 350 Hz: the steepest step of a
// 350 Hz tone, and half of it more. The period is a whole number of samples:
// where a crossfade is one frame long, the frames on its two sides are up to
// half a sample of the tone apart.
double stepLimit(int rate) { return 1.5 * 2 * 0.5 * std::sin(kPi * 350 / rate); }

void caseChanges() {
    // The speed changed on every read, between 0.3x and 3x.
    double worstRatio = 0;
    for (int r = 0; r < 60; r++) {
        const int rate = kRates[1 + gRng() % 7];
        const double f = uniform(80, 350);
        Source src;
        src.segs.push_back(tone((float)rate, 1, 2, f));
        auto ts = stretchFor((float)rate, 1);
        const bool smooth = r % 2 == 0;
        Output o = play(*ts, src,
                        [&](int k) {
                            return smooth ? std::exp(std::log(3.0) * std::sin(k * 0.05)) * 0.9
                                          : logUniform(0.4, 3);
                        },
                        [&](int) { return 1 + (unsigned)(gRng() % kBlock); });
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        const size_t tail = tailFrames(rate, 0.3);
        const double step =
            largestStep(o.ch[0], 1, o.frames() > tail ? o.frames() - tail : 0);
        worstRatio = std::max(worstRatio, step / toneStep);
        CHECK(step <= stepLimit(rate),
              "%d Hz, tone %.0f Hz, %s changes: step %.4f, a 350 Hz tone has %.4f", rate, f,
              smooth ? "smooth" : "random", step, toneStep);
        CHECK(src.pos == src.segs[0].frames, "%d Hz: %u of %u source frames read", rate, src.pos,
              src.segs[0].frames);
    }
    std::printf("    largest step with the speed changing: %.2f of a 350 Hz tone's\n", worstRatio);

    // Drained and passed by while the source plays (the mixer, when the
    // switch goes off: what is held, then the source itself), then on again.
    worstRatio = 0;
    long stuck = 0, lost = 0, drainedWrong = 0;
    for (int r = 0; r < 120; r++) {
        const int rate = 48000;
        const double f = uniform(80, 350);
        Source src;
        src.segs.push_back(tone((float)rate, 1, 3, f));
        auto ts = stretchFor((float)rate, 1);
        bool on = true;
        int off = 0;
        double v = logUniform(0.4, 3);
        double held = 0, drained = 0;
        std::vector<float> buf((size_t)kBlock * kMax), y;
        for (int k = 0; k < 100000; k++) {
            if (gRng() % 12 == 0) {
                if (on) {
                    held = ts->heldOutputFrames(1);
                    drained = 0;
                } else if (ts->isEmpty()) {
                    // Turned on again once all it held has been heard.
                    drainedWrong += drained != held;
                    ts->reset();
                }
                on = !on;
                off = 0;
                v = logUniform(0.4, 3);
            }
            unsigned got;
            if (on) {
                got = ts->read(buf.data(), kBlock, kBlock, v, Source::read, &src);
            } else {
                got = ts->drain(buf.data(), kBlock, kBlock);
                drained += got;
                if (got < kBlock) {
                    unsigned ch = 0;
                    float sr = 0;
                    got += Source::read(&src, buf.data() + got, kBlock - got, kBlock, &ch, &sr);
                }
                if (++off > 8 && !ts->isEmpty()) stuck++;
            }
            if (got == 0) break;
            y.insert(y.end(), buf.begin(), buf.begin() + got);
        }
        lost += (long)src.segs[0].frames - (long)src.pos;
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        const size_t tail = tailFrames(rate, 0.4);
        worstRatio = std::max(
            worstRatio, largestStep(y, 1, y.size() > tail ? y.size() - tail : 0) / toneStep);
    }
    CHECK(worstRatio <= 1.5, "switching: step %.2f of a 350 Hz tone's", worstRatio);
    CHECK(stuck == 0, "switching: the stretch still held audio %ld times after 8 blocks", stuck);
    CHECK(lost == 0, "switching: %ld source frames never read", lost);
    CHECK(drainedWrong == 0, "switching: %ld drains gave other than heldOutputFrames(1)",
          drainedWrong);
    std::printf("    largest step switching off and on: %.2f of a 350 Hz tone's\n", worstRatio);
}

void caseEnd() {
    // A source whose last 5 ms fade out, as the data of a stream does where
    // it ends: the output fades out too, with no step larger than the tone
    // has, wherever the end falls in a period, and then silence. The cut at
    // the end takes back output frames beyond the length of the source, and
    // fades the ones before it, which come from inside the last period.
    double worstRatio = 0;
    for (int r = 0; r < 600; r++) {
        const int rate = kRates[gRng() % 8];
        const double v = logUniform(0.3, 5);
        const double f = uniform(80, 350);
        Source src;
        Segment s = tone((float)rate, 1, uniform(0.1, 0.4), f);
        const unsigned fade = std::min(s.frames, (unsigned)std::lround(rate * 0.005));
        for (unsigned i = 0; i < fade; i++)
            s.x[s.frames - 1 - i] *= (float)(i + 1) / (float)(fade + 1);
        src.segs.push_back(s);
        auto ts = stretchFor((float)rate, 1);
        Output o = playAt(*ts, src, v);
        std::vector<float> x = o.ch[0];
        x.push_back(0);  // the silence after the end
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        const double step = largestStep(x, 1, x.size());
        worstRatio = std::max(worstRatio, step / toneStep);
        CHECK(step <= stepLimit(rate),
              "%d Hz, tone %.0f Hz, %.3fx, %u frames: step %.4f, a 350 Hz tone has %.4f", rate, f, v,
              s.frames, step, toneStep);
    }
    std::printf("    largest step up to the end: %.2f of a 350 Hz tone's\n", worstRatio);
}

void caseBad() {
    for (double v : {0.5, 0.8, 1.5, 3.0}) {
        const int rate = 44100;
        Segment s = tone((float)rate, 2, 1.6, 200);
        const unsigned at = rate / 2;
        for (unsigned i = at; i < at + 480; i++)
            for (unsigned c = 0; c < 2; c++) s.x[(size_t)c * s.frames + i] = std::nanf("");
        for (unsigned i = at + 480; i < at + 960; i++)
            for (unsigned c = 0; c < 2; c++)
                s.x[(size_t)c * s.frames + i] = (i % 2) ? INFINITY : -INFINITY;
        Source src;
        src.segs.push_back(s);
        auto ts = stretchFor((float)rate, 2);
        Output o = playAt(*ts, src, v);
        const double due = s.frames / v;
        CHECK(std::fabs(o.frames() - due) <= longestPeriod(rate) + 1,
              "NaN and infinities, %.1fx: %zu frames out, %.0f due", v, o.frames(), due);
        // Once the stretch holds none of them, all is finite again.
        const size_t clean =
            (size_t)((at + 960 + 2 * longestPeriod(rate) + kBlock) / v) + longestPeriod(rate);
        bool finite = o.frames() > clean + rate / 10;
        for (size_t i = clean; i < o.frames() && finite; i++)
            finite = std::isfinite(o.ch[0][i]) && std::isfinite(o.ch[1][i]);
        CHECK(finite, "NaN and infinities, %.1fx: not finite after frame %zu of %zu", v, clean,
              o.frames());
    }
    // A speed that is not one plays at speed 1.
    for (double v : {(double)std::nanf(""), 0.0, -1.0, (double)INFINITY, -(double)INFINITY}) {
        Source src;
        src.segs.push_back(tone(22050, 1, 0.2, 300, true));
        auto ts = stretchFor(22050, 1);
        Output o = playAt(*ts, src, v);
        CHECK(o.frames() == src.segs[0].frames && o.ch[0] == src.segs[0].x,
              "speed %g: not played at speed 1 (%zu frames out of %u)", v, o.frames(),
              src.segs[0].frames);
    }
    // Speeds beyond what a step can give play at the nearest one it can: the
    // shortest period times faster or slower (120 at 48 kHz). They stay
    // finite, and leave no error that the next speed would pay for.
    for (double v : {1e-9, 1e9, 1e-3, 1e3}) {
        const int rate = 48000;
        const double most = std::max(2, rate / 400);
        const double clamped = std::min(std::max(v, 1 / most), most);
        Source src;
        src.segs.push_back(tone((float)rate, 1, 0.5, 300, true));
        auto ts = stretchFor((float)rate, 1);
        Output o = playAt(*ts, src, v);
        bool finite = o.frames() > 0;
        for (size_t i = 0; i < o.frames() && finite; i++) finite = std::isfinite(o.ch[0][i]);
        CHECK(finite, "speed %g: %zu frames out, not finite or none", v, o.frames());
        const double due = src.segs[0].frames / clamped;
        const double tol = std::max(2.0 * rate / 1000, 0.01 * due);
        CHECK(std::fabs(o.frames() - due) <= tol, "speed %g: %zu frames out, %.0f due at %.4gx", v,
              o.frames(), due, clamped);

        // Some reads at that speed in the middle of a source, then 1.5x to
        // its end: the rest lasts what it should at 1.5x.
        Source mid;
        mid.segs.push_back(tone((float)rate, 1, 4, 300, true));
        auto t2 = stretchFor((float)rate, 1);
        std::vector<float> buf((size_t)kBlock * kMax);
        int reads = 0;
        while (reads < 400 && mid.pos < mid.segs[0].frames / 2) {
            t2->read(buf.data(), kBlock, kBlock, v, Source::read, &mid);
            reads++;
        }
        const double held = t2->heldOutputFrames(1.5);
        const unsigned left = mid.segs[0].frames - mid.pos;
        Output rest = playAt(*t2, mid, 1.5);
        const double restDue = left / 1.5 + held;
        CHECK(std::fabs(rest.frames() - restDue) <= longestPeriod(rate) + 2 * kBlock,
              "after %d reads at %g: %zu frames out at 1.5x, about %.0f due", reads, v,
              rest.frames(), restDue);
    }
}

void caseFormat() {
    // 44.1 kHz stereo, then 22.05 kHz with 8 channels, then 48 kHz mono, each
    // a whole number of blocks: the source changes format in a full read, so
    // in the middle of a read of the stretch.
    int withFramesBefore = 0;
    for (unsigned piece : {kBlock, 300u, 129u})
    for (double v : {1.0, 1.5}) {
        Source src;
        src.segs.push_back(tone(44100, 2, 0.5, 200, false, true));
        src.segs.push_back(tone(22050, 8, 0.6, 300, false, true));
        src.segs.push_back(tone(48000, 1, 0.6, 250, false, true));
        auto ts = stretchFor(44100, 2, true);
        std::vector<float> buf((size_t)kBlock * kMax);
        Output out;
        std::vector<unsigned> chans;
        int idle = 0, zeroed = 0, changes = 0;
        for (int k = 0; k < 100000 && idle < 3; k++) {
            const unsigned before = ts->getChannels();
            for (float &x : buf) x = 7.f;  // what the slot held before
            const unsigned got = ts->read(buf.data(), piece, kBlock, v, Source::read, &src);
            const unsigned after = ts->getChannels();
            if (after > before && got > 0) {
                changes++;
                // The frames before the change have silence in the channels
                // the new format adds; the new frames, a tone, are not 0.
                bool written = true;
                for (unsigned c = before; c < after; c++)
                    for (unsigned i = 0; i < got && written; i++)
                        written = buf[(size_t)c * kBlock + i] != 7.f;
                zeroed += written;
                withFramesBefore += buf[(size_t)before * kBlock] == 0.f;
            }
            for (unsigned c = 0; c < kMax; c++)
                out.ch[c].insert(out.ch[c].end(), buf.begin() + (size_t)c * kBlock,
                                 buf.begin() + (size_t)c * kBlock + got);
            chans.insert(chans.end(), got, after);
            idle = got == 0 ? idle + 1 : 0;
        }
        CHECK(changes == 1 && zeroed == 1, "pieces of %u, %.1fx: %d changes with more channels, "
              "%d with all the frames of the new ones written", piece, v, changes, zeroed);
        CHECK(ts->isConfigured() && ts->getSamplerate() == 48000 && ts->getChannels() == 1,
              "the last format is %g Hz, %u channels", (double)ts->getSamplerate(),
              ts->getChannels());
        const Segment &s1 = src.segs[0], &s2 = src.segs[1], &s3 = src.segs[2];
        if (v == 1.0) {
            // Nothing is held at speed 1: the output is the source, every
            // frame of every segment.
            CHECK(out.frames() == (size_t)s1.frames + s2.frames + s3.frames &&
                      holds(out, 0, s1, s1.frames) && holds(out, s1.frames, s2, s2.frames) &&
                      holds(out, (size_t)s1.frames + s2.frames, s3, s3.frames),
                  "pieces of %u, 1x: %zu frames out, not the three segments as they are", piece,
                  out.frames());
            continue;
        }
        // After a change the output is that of a stretch that starts with the
        // new format: nothing of the old one is left, and the first block of
        // the new one is stretched like the others.
        size_t first8 = chans.size(), first1 = chans.size();
        for (size_t i = 0; i < chans.size(); i++) {
            if (chans[i] == 8 && first8 == chans.size()) first8 = i;
            if (chans[i] == 1 && first1 == chans.size()) first1 = i;
        }
        auto fresh = [&](const Segment &g) {
            Source f;
            f.segs.push_back(g);
            auto t = stretchFor(g.rate, g.channels, true);
            return playAt(*t, f, v);
        };
        // Where the output of a fresh stretch starts: in the read that first
        // labels its frames with its channel count, after the frames of the
        // old format in that read.
        auto start = [&](const Output &f, size_t labelled, unsigned channels) {
            for (size_t at = labelled; at < labelled + piece && at < out.frames(); at++)
                if (sameFrames(out, at, f, channels) >= 256) return at;
            return out.frames();
        };
        const Output f2 = fresh(s2), f3 = fresh(s3);
        const size_t at2 = start(f2, first8, 8), at3 = start(f3, first1, 1);
        CHECK(at2 < out.frames() && at3 < out.frames(),
              "pieces of %u, %.1fx: the output after a change is not that of a new stretch "
              "(at %zu and %zu of %zu)", piece, v, at2, at3, out.frames());
        if (at2 < out.frames() && at3 < out.frames()) {
            // The 8 channels last until the next change, which drops what
            // the stretch holds: less than two of its longest periods of
            // source, and the error of one period.
            const int lp = longestPeriod(22050);
            const double due = s2.frames / v;
            CHECK(sameFrames(out, at2, f2, 8) == at3 - at2 && at3 - at2 <= due + lp &&
                      at3 - at2 >= due - 2 * lp / v - lp,
                  "pieces of %u, %.1fx: 8 channels for %zu frames as a new stretch gives them, "
                  "about %.0f due", piece, v, at3 - at2, due);
            CHECK(sameFrames(out, at3, f3, 1) == f3.frames() && out.frames() - at3 == f3.frames(),
                  "pieces of %u, %.1fx: the last segment differs from a new stretch's", piece, v);
            for (unsigned c = 0; c < 8; c += 7) {
                const double f = frequency(out.ch[c], 22050, at2, at3);
                CHECK(std::fabs(f / 300 - 1) < 0.01,
                      "pieces of %u, %.1fx: channel %u after the change: %.1f Hz, not 300", piece,
                      v, c, f);
            }
        }
    }
    CHECK(withFramesBefore > 0, "no change came after frames of the old format in the same read");

    // The new format comes with no frames, after frames of the old one in
    // the same read: the channels it adds are silent in those frames too,
    // whether it fits or not.
    int seen = 0;
    for (unsigned piece : {kBlock, 300u, 129u, 77u}) {
        for (bool fits : {true, false}) {
            Source src;
            src.emptyChange = true;
            src.segs.push_back(tone(44100, 1, 0.3, 200, false, true));
            src.segs.push_back(fits ? tone(44100, 3, 0.2, 200) : tone(4000, 3, 0.2, 200));
            auto ts = stretchFor(44100, 1, true);
            std::vector<float> buf((size_t)kBlock * kMax);
            int idle = 0, bad = 0;
            for (int k = 0; k < 100000 && idle < 3; k++) {
                const bool announcedBefore = src.announced;
                for (float &x : buf) x = 7.f;
                const unsigned got = ts->read(buf.data(), piece, kBlock, 1.5, Source::read, &src);
                if (!announcedBefore && src.announced && got > 0) {
                    seen++;
                    for (unsigned c = 1; c < 3; c++)
                        for (unsigned i = 0; i < got; i++) bad += buf[(size_t)c * kBlock + i] != 0.f;
                }
                idle = got == 0 ? idle + 1 : 0;
            }
            CHECK(bad == 0, "pieces of %u, a format that %s with no frames: %d samples of the "
                  "added channels not silent", piece, fits ? "fits" : "does not fit", bad);
        }
    }
    CHECK(seen > 0, "no format came with no frames after frames of the old one in the same read");

    // A format that does not fit passes as it is, until one that fits.
    struct Case {
        const char *name;
        float initRate;
        unsigned initChannels;
        Segment odd;
    };
    std::vector<Case> cases;
    cases.push_back({"4 kHz", 192000, 8, tone(4000, 1, 0.3, 200, true)});
    cases.push_back({"96 kHz on buffers for 48 kHz", 48000, 2, tone(96000, 2, 0.3, 200, true)});
    cases.push_back({"4 channels on buffers for 2", 48000, 2, tone(44100, 4, 0.3, 200, true)});
    for (auto &c : cases) {
        Source src;
        src.segs.push_back(tone(44100, 2, 0.4, 200, true));
        src.segs.push_back(c.odd);
        src.segs.push_back(tone(44100, 2, 0.4, 200, true));
        std::unique_ptr<TimeStretch> ts(new TimeStretch);
        CHECK(ts->init(c.initRate, c.initChannels) == SoLoud::SO_NO_ERROR, "%s: init", c.name);
        CHECK(ts->configure(44100, 2), "%s: configure", c.name);
        const double v = 2;
        Output out = playAt(*ts, src, v);
        // The odd segment comes out whole and as it is.
        const Segment &o = c.odd;
        size_t at = 0;
        bool found = false;
        for (size_t i = 0; i + o.frames <= out.frames() && !found; i++) {
            if (out.ch[0][i] == o.at(0, 0) && holds(out, i, o, o.frames)) {
                found = true;
                at = i;
            }
        }
        CHECK(found, "%s: the segment that does not fit is not in the output as it is", c.name);
        CHECK(ts->isConfigured() && ts->getSamplerate() == 44100 && ts->getChannels() == 2,
              "%s: the format that fits again is not taken", c.name);
        if (!found) continue;
        // Before it the first segment, stretched to its end (it ends with a
        // short read); after it the last one, as a new stretch gives it.
        const double due = src.segs[0].frames / v;
        CHECK(std::fabs(at - due) <= 2 * 44100 / 1000.0,
              "%s: %zu frames before the segment, %.0f due", c.name, at, due);
        Source f;
        f.segs.push_back(src.segs[2]);
        auto t = stretchFor(44100, 2);
        const Output last = playAt(*t, f, v);
        const size_t after = at + o.frames;
        CHECK(out.frames() - after == last.frames() && sameFrames(out, after, last, 2) == last.frames(),
              "%s: the segment after it differs from a new stretch's (%zu frames, %zu due)",
              c.name, out.frames() - after, last.frames());
    }

    // A stretch without a format (an automatic format not known yet): the
    // first format that fits is taken, and stretched from its first frame
    // as by a stretch that had it from the start.
    {
        Source src;
        src.unknownFirst = true;
        src.unknownReads = 2;
        src.segs.push_back(tone(44100, 2, 0.5, 220, true));
        Source known = src;
        known.unknownFirst = false;
        TimeStretch ts;
        CHECK(ts.init(192000, 8) == SoLoud::SO_NO_ERROR, "init");
        Output o = playAt(ts, src, 2);
        CHECK(ts.isConfigured() && ts.getChannels() == 2, "the format is not taken");
        auto t = stretchFor(44100, 2);
        const Output want = playAt(*t, known, 2);
        CHECK(o.frames() == want.frames() && sameFrames(o, 0, want, 2) == want.frames(),
              "%zu frames out, %zu from a stretch with the format from the start: not stretched "
              "from the first frame", o.frames(), want.frames());
    }
}

// The snapshot of some filter: a tag of its own, and data that must stay as
// it is when a stretch refuses it.
const char kOtherKind = 0;
struct OtherSnapshot : SoLoud::FilterStateSnapshot {
    unsigned char bytes[4096];
    OtherSnapshot() {
        mKind = &kOtherKind;
        std::memset(bytes, 0x5a, sizeof(bytes));
    }
    bool unchanged() const {
        for (unsigned char b : bytes)
            if (b != 0x5a) return false;
        return mKind == &kOtherKind;
    }
};

// reset(), restoreState(nullptr) and a refused restore drop what the stretch
// holds: at speed 1 the next frames out are the next frames of the source.
void checkDropped(TimeStretch &ts, Source &src, const char *what) {
    CHECK(ts.isEmpty() && ts.heldOutputFrames(1) == 0 && ts.heldOutputFrames(1.5) == 0,
          "%s: the stretch still holds audio", what);
    const Segment &g = src.segs[src.seg];
    const unsigned pos = src.pos;
    std::vector<float> buf((size_t)kBlock * kMax);
    const unsigned got = ts.read(buf.data(), kBlock, kBlock, 1.0, Source::read, &src);
    bool same = got == kBlock && pos + kBlock <= g.frames;
    for (unsigned c = 0; c < g.channels && same; c++)
        same = std::memcmp(buf.data() + (size_t)c * kBlock, g.x.data() + (size_t)c * g.frames + pos,
                           sizeof(float) * kBlock) == 0;
    CHECK(same, "%s: the next frames at speed 1 are not the next of the source", what);
}

void caseReset() {
    std::vector<float> buf((size_t)kBlock * kMax);
    for (int which = 0; which < 3; which++) {
        Source src;
        src.segs.push_back(tone(22050, 1, 2, 200, true));
        auto ts = stretchFor(22050, 1);
        int guard = 0;
        do {
            ts->read(buf.data(), 100, kBlock, 1.5, Source::read, &src);
        } while ((ts->heldOutputFrames(1.5) < 300 || guard < 10) && ++guard < 1000);
        CHECK(!ts->isEmpty(), "the stretch holds nothing to drop");
        if (which == 0) {
            ts->reset();
            checkDropped(*ts, src, "reset()");
        } else if (which == 1) {
            CHECK(!ts->restoreState(nullptr), "a null snapshot restored");
            checkDropped(*ts, src, "restoreState(nullptr)");
        } else {
            Source other;
            other.segs.push_back(tone(48000, 2, 0.5, 200, true));
            auto big = stretchFor(48000, 2);
            for (int k = 0; k < 10; k++)
                big->read(buf.data(), kBlock, kBlock, 1.7, Source::read, &other);
            std::unique_ptr<TimeStretchSnapshot> snap(big->captureState());
            CHECK(snap && !ts->restoreState(snap.get()), "a snapshot that does not fit restored");
            checkDropped(*ts, src, "a refused restore");
        }
    }
}

// The source is read in the middle of a read(): givenInRead() then tells how
// many frames read() has written, which the mixer counts when the source
// runs out there.
struct Watched {
    Source src;
    TimeStretch *ts = nullptr;
    float *dst = nullptr;
    unsigned stride = 0;
    unsigned channels = 0;
    long wrong = 0, middle = 0, calls = 0;

    static unsigned int read(void *u, float *buf, unsigned frames, unsigned stride,
                             unsigned *channels, float *rate) {
        Watched *w = static_cast<Watched *>(u);
        const unsigned given = w->ts->givenInRead();
        w->calls++;
        w->middle += given > 0;
        // Written up to given, and not after: the read starts from NaN.
        for (unsigned c = 0; c < w->channels; c++) {
            const float *d = w->dst + (size_t)c * w->stride;
            if ((given > 0 && std::isnan(d[given - 1])) ||
                (given < kBlock && !std::isnan(d[given])))
                w->wrong++;
        }
        return Source::read(&w->src, buf, frames, stride, channels, rate);
    }
};

void caseGiven() {
    for (double speed : {0.5, 1.0, 1.5, 3.0}) {
        Watched w;
        w.src.segs.push_back(tone(16000, 2, 1.0, 200, true));
        auto ts = stretchFor(16000, 2);
        std::vector<float> buf((size_t)kBlock * kMax);
        w.ts = ts.get();
        w.dst = buf.data();
        w.stride = kBlock;
        w.channels = 2;
        long after = 0;
        for (int k = 0; k < 40; k++) {
            std::fill(buf.begin(), buf.end(), std::numeric_limits<float>::quiet_NaN());
            ts->read(buf.data(), kBlock, kBlock, speed, Watched::read, &w);
            after += ts->givenInRead() != 0;
        }
        CHECK(after == 0, "speed %.1f: givenInRead() is not 0 after %ld reads", speed, after);
        CHECK(w.calls > 0 && w.wrong == 0,
              "speed %.1f: %ld of %ld reads of the source see another givenInRead()", speed,
              w.wrong, w.calls);
        if (speed != 1.0)
            CHECK(w.middle > 0, "speed %.1f: the source is never read in the middle of a read()",
                  speed);
    }
}

// A source that, the first time it has no frames, asks the stretch what it
// still gives: givenInRead() plus heldOutputFrames(), as the engine asks when
// a stream runs out of data.
struct Starving {
    Source src;
    TimeStretch *ts = nullptr;
    double speed = 1;
    double said = -1;

    static unsigned int read(void *u, float *buf, unsigned frames, unsigned stride,
                             unsigned *channels, float *rate) {
        Starving *s = static_cast<Starving *>(u);
        const unsigned got = Source::read(&s->src, buf, frames, stride, channels, rate);
        if (got == 0 && s->said < 0)
            s->said = (double)s->ts->givenInRead() + s->ts->heldOutputFrames(s->speed);
        return got;
    }
};

void caseHeld() {
    double worst = 0;
    std::vector<float> buf((size_t)kBlock * kMax);
    for (int rate : {16000, 44100, 48000})
        for (double freq : {70.0, 110.0, 180.0})
            for (double v : {0.6, 0.8, 1.1, 1.25, 1.5, 2.5})
                for (unsigned blocks = 30; blocks < 38; blocks++) {
                    // The data ends with a whole read of the stretch.
                    Starving s;
                    s.src.segs.push_back(
                        tone((float)rate, 1, (blocks * kBlock + 100.0) / rate, freq, false, true));
                    auto ts = stretchFor((float)rate, 1);
                    s.ts = ts.get();
                    s.speed = v;
                    long after = -1;  // given from the read() that found no frames
                    for (int k = 0; k < 100000; k++) {
                        const unsigned got =
                            ts->read(buf.data(), kBlock, kBlock, v, Starving::read, &s);
                        if (after < 0 && s.said >= 0) after = 0;
                        if (after >= 0) after += got;
                        if (after >= 0 && got == 0 && ts->isEmpty()) break;
                    }
                    if (after < 0) {
                        CHECK(false, "%d Hz, %.0f Hz tone at %.2fx: the source never ran out", rate,
                              freq, v);
                        continue;
                    }
                    const double more = (double)after - s.said;
                    const double limit = std::max(1.0, std::round(rate * 0.001)) + 1;
                    worst = std::max(worst, more / limit);
                    CHECK(more <= limit,
                          "%d Hz, %.0f Hz tone, %u blocks at %.2fx: %ld frames given after the "
                          "source ran out, heldOutputFrames() said %.1f",
                          rate, freq, blocks, v, after, s.said);
                }
    std::printf("    most frames given beyond what heldOutputFrames() said: %.2f of 1 ms + 1\n",
                worst);
}

void caseSnapshot() {
    long compared = 0, differ = 0;
    for (int r = 0; r < 200; r++) {
        const int rate = kRates[gRng() % 8];
        const unsigned ch = 1 + (unsigned)(gRng() % kMax);
        Source src;
        src.segs.push_back(tone((float)rate, ch, uniform(0.3, 1.2), uniform(80, 400), true));
        src.gapEvery = r % 4 == 0 ? 7 : 0;
        auto ts = stretchFor((float)rate, ch);
        std::vector<float> buf((size_t)kBlock * kMax);
        std::mt19937 g(r);
        auto speed = [&]() { return g() % 6 == 0 ? 1.0 : logUniform(0.1, 8); };
        // Some reads, then the snapshot.
        const int before = 1 + (int)(g() % 60);
        double v = speed();
        for (int k = 0; k < before; k++) {
            if (g() % 5 == 0) v = speed();
            ts->read(buf.data(), 1 + (unsigned)(g() % kBlock), kBlock, v, Source::read, &src);
        }
        std::unique_ptr<TimeStretchSnapshot> snap(ts->captureState());
        CHECK(snap != nullptr, "captureState() gave nothing");
        if (!snap) continue;
        // Refilled in place, a spare snapshot holds the same state. One of
        // the largest format has room for any state.
        std::unique_ptr<TimeStretchSnapshot> spare(stretchFor(192000, 8)->captureState());
        const bool refilled = spare && ts->captureStateInto(spare.get());
        const Source saved = src;
        const std::mt19937 gSaved = g;
        const std::mt19937 rngSaved = gRng;
        // The rest, from the original.
        std::vector<std::vector<float>> want;
        auto rest = [&](TimeStretch &t, Source &s, std::mt19937 &gg, double vv,
                        std::vector<std::vector<float>> &o) {
            for (int k = 0; k < 200; k++) {
                if (gg() % 5 == 0) vv = gg() % 6 == 0 ? 1.0 : logUniform(0.1, 8);
                const unsigned n = 1 + (unsigned)(gg() % kBlock);
                const unsigned got = t.read(buf.data(), n, kBlock, vv, Source::read, &s);
                o.emplace_back(buf.begin(), buf.begin() + got);
                for (unsigned c = 1; c < ch; c++)
                    o.back().insert(o.back().end(), buf.begin() + (size_t)c * kBlock,
                                    buf.begin() + (size_t)c * kBlock + got);
            }
        };
        rest(*ts, src, g, v, want);
        // A new stretch, from the snapshot; with buffers for the largest
        // format from the refilled one.
        for (int which = 0; which < 2; which++) {
            TimeStretchSnapshot *from = which == 0 ? snap.get() : spare.get();
            if (which == 1 && !refilled) {
                CHECK(false, "captureStateInto() refused a large enough snapshot");
                continue;
            }
            auto t2 = stretchFor((float)rate, ch, which == 1);
            CHECK(t2->restoreState(from), "restoreState() refused its own snapshot");
            Source s2 = saved;
            std::mt19937 g2 = gSaved;
            gRng = rngSaved;
            std::vector<std::vector<float>> got;
            rest(*t2, s2, g2, v, got);
            compared++;
            differ += got != want;
        }
    }
    CHECK(differ == 0, "%ld of %ld restored stretches gave other samples", differ, compared);

    // captureStateInto() refuses a snapshot of another type, or too small.
    {
        Source src;
        src.segs.push_back(tone(48000, 2, 0.5, 200, true));
        auto ts = stretchFor(48000, 2);
        std::vector<float> buf((size_t)kBlock * kMax);
        for (int k = 0; k < 10; k++)
            ts->read(buf.data(), kBlock, kBlock, 1.7, Source::read, &src);
        SoLoud::FilterStateSnapshot untagged;
        CHECK(!ts->captureStateInto(&untagged), "a snapshot without a type was refilled");
        // A snapshot of a filter: another type, with a tag of its own.
        OtherSnapshot other;
        CHECK(!ts->captureStateInto(&other) && other.unchanged(),
              "a snapshot of another type was refilled or changed");
        CHECK(!ts->captureStateInto(nullptr), "a null snapshot was refilled");
        TimeStretchSnapshot small;
        CHECK(!ts->captureStateInto(&small) && small.mSamplerate == 0 && small.mNIn == 0,
              "a snapshot too small was refilled or changed");
        // One with room for the frames of one channel, offered by a stereo
        // stretch that holds more than that and less than twice as much.
        Source s8;
        s8.segs.push_back(tone(8000, 1, 0.5, 200, true));
        auto t8 = stretchFor(8000, 1);
        for (int k = 0; k < 5; k++) t8->read(buf.data(), kBlock, kBlock, 1.7, Source::read, &s8);
        std::unique_ptr<TimeStretchSnapshot> mono(t8->captureState());
        const unsigned room = mono ? mono->mCapacity : 0;
        const std::vector<float> monoData(mono ? mono->mData : nullptr,
                                          mono ? mono->mData + room : nullptr);
        const int monoIn = mono ? mono->mNIn : 0;
        bool between = false;
        std::mt19937 g(7);
        for (int k = 0; k < 20000 && !between && mono; k++) {
            ts->read(buf.data(), 1 + (unsigned)(g() % 64), kBlock, 1.7, Source::read, &src);
            std::unique_ptr<TimeStretchSnapshot> now(ts->captureState());
            const unsigned held = now ? (unsigned)(now->mNIn + now->mNOut) : 0;
            between = held <= room && 2 * held > room;
            if (src.pos >= src.segs[0].frames) src.pos = 0;
        }
        CHECK(between, "the stereo stretch never held between %u and %u frames", room / 2, room);
        CHECK(mono && !ts->captureStateInto(mono.get()) && mono->mSamplerate == 8000 &&
                  mono->mNIn == monoIn &&
                  std::equal(monoData.begin(), monoData.end(), mono->mData),
              "a snapshot with room for one channel was refilled with two, or changed");

        // A snapshot with no room at all (of a stretch without a format or
        // a channel) takes the state of one that holds nothing.
        std::unique_ptr<TimeStretchSnapshot> none(stretchFor(48000, 2)->captureState());
        TimeStretch blank;
        CHECK(blank.init(48000, 2) == SoLoud::SO_NO_ERROR, "init");
        std::unique_ptr<TimeStretchSnapshot> empty(blank.captureState());
        CHECK(empty && empty->mCapacity == 0 && none && none->mNIn == 0 && none->mNOut == 0,
              "a stretch without a format gave a snapshot with room");
        auto configured = stretchFor(48000, 2);
        CHECK(empty && configured->captureStateInto(empty.get()) && empty->mConfigured,
              "a snapshot with no room refused the state of a stretch that holds nothing");
        // fitsSnapshot(): only a snapshot of a stretch with room for all the
        // stretch can hold, whatever it holds now.
        std::unique_ptr<TimeStretchSnapshot> own(ts->captureState());
        CHECK(own && ts->fitsSnapshot(own.get()), "a snapshot of the stretch does not fit it");
        CHECK(!ts->fitsSnapshot(&other) && !ts->fitsSnapshot(&untagged) &&
                  !ts->fitsSnapshot(nullptr),
              "a snapshot of another type fits");
        CHECK(empty && !configured->fitsSnapshot(empty.get()),
              "a snapshot with no room fits a stretch that holds nothing");
        CHECK(mono && !ts->fitsSnapshot(mono.get()) && t8->fitsSnapshot(mono.get()),
              "a mono 8 kHz snapshot fits a stereo 48 kHz stretch, or not its own");
        auto t3 = stretchFor(22050, 1, true);
        CHECK(empty && t3->restoreState(empty.get()) && t3->isConfigured() &&
                  t3->getSamplerate() == 48000 && t3->isEmpty(),
              "a snapshot with no room not restored");
        // A snapshot that does not fit the buffers: refused, and the stretch
        // is reset without a format.
        std::unique_ptr<TimeStretchSnapshot> big(ts->captureState());
        auto t2 = stretchFor(22050, 1);
        CHECK(big && !t2->restoreState(big.get()) && !t2->isConfigured() && t2->isEmpty(),
              "a snapshot of 48 kHz stereo restored on buffers for 22.05 kHz mono");
        CHECK(!t2->restoreState(nullptr), "a null snapshot restored");
    }

    // The frames of a format that does not fit, still to pass, are in the
    // snapshot too.
    {
        Source src;
        src.segs.push_back(tone(44100, 2, 0.1, 200, true));
        src.segs.push_back(tone(4000, 1, 0.5, 200, true));
        auto ts = stretchFor(44100, 2, true);
        std::vector<float> buf((size_t)kBlock * kMax);
        int guard = 0;
        while (ts->isConfigured() && guard++ < 1000)
            ts->read(buf.data(), 100, kBlock, 1.5, Source::read, &src);
        CHECK(!ts->isConfigured() && !ts->isEmpty(), "no frames waiting to pass");
        std::unique_ptr<TimeStretchSnapshot> snap(ts->captureState());
        const Source saved = src;
        std::vector<float> want(buf.begin(),
                                buf.begin() + ts->read(buf.data(), kBlock, kBlock, 1.5, Source::read, &src));
        auto t2 = stretchFor(44100, 2, true);
        CHECK(snap && t2->restoreState(snap.get()) && !t2->isConfigured(),
              "restored without a format");
        Source s2 = saved;
        std::vector<float> got(buf.begin(),
                               buf.begin() + t2->read(buf.data(), kBlock, kBlock, 1.5, Source::read, &s2));
        CHECK(got == want, "the frames waiting to pass differ after the restore");
    }
}

void caseAlloc() {
    Source src;
    src.segs.push_back(tone(44100, 2, 0.6, 200, true));
    src.segs.push_back(tone(22050, 8, 0.4, 300, true));
    src.segs.push_back(tone(4000, 1, 0.3, 300, true));
    src.segs.push_back(tone(192000, 3, 0.3, 300, true));
    src.gapEvery = 9;
    auto ts = stretchFor(44100, 2, true);
    // A spare with room for any state of the largest format.
    std::unique_ptr<TimeStretchSnapshot> spare(stretchFor(192000, 8)->captureState());
    std::vector<float> buf((size_t)kBlock * kMax);
    gAllocs = gFrees = 0;
    gCount = true;
    int idle = 0;
    bool refilled = true, restored = true;
    for (int k = 0; k < 100000 && idle < 3; k++) {
        const double v = k % 50 < 10 ? 1.0 : 0.3 + (k % 7) * 0.5;
        unsigned got;
        if (k % 23 == 0)
            got = ts->drain(buf.data(), kBlock, kBlock);
        else
            got = ts->read(buf.data(), 1 + (unsigned)(k * 37 % kBlock), kBlock, v, Source::read,
                           &src);
        if (k % 31 == 0) refilled = refilled && ts->captureStateInto(spare.get());
        if (k % 97 == 0) restored = restored && ts->restoreState(spare.get());
        if (k % 211 == 0) ts->reset();
        idle = got == 0 && src.seg + 1 >= src.segs.size() ? idle + 1 : 0;
    }
    ts->configure(8000, 1);
    ts->configure(192000, 8);
    gCount = false;
    CHECK(refilled && restored, "a large enough spare was refused (refilled %d, restored %d)",
          refilled, restored);
    CHECK(gAllocs == 0 && gFrees == 0, "%ld allocations and %ld frees after init()", gAllocs,
          gFrees);
}

}  // namespace

int main(int argc, char **argv) {
    const struct {
        const char *name;
        void (*fn)();
    } cases[] = {
        {"formats", caseFormats}, {"same", caseSame},         {"length", caseLength},
        {"pitch", casePitch},     {"channels", caseChannels}, {"changes", caseChanges},
        {"bad", caseBad},         {"format", caseFormat},     {"reset", caseReset},
        {"end", caseEnd},         {"given", caseGiven},       {"held", caseHeld},
        {"snapshot", caseSnapshot}, {"alloc", caseAlloc},
    };
    const char *only = argc > 1 ? argv[1] : nullptr;
    int ran = 0;
    for (auto &c : cases) {
        if (only && std::strcmp(only, c.name) != 0) continue;
        ran++;
        const int before = gFailures;
        std::printf("[%s]\n", c.name);
        c.fn();
        std::printf("  %s %s\n", gFailures == before ? "PASS" : "FAIL", c.name);
    }
    if (!ran) {
        std::fprintf(stderr, "unknown case '%s'\n", only);
        return 2;
    }
    std::printf("\n%d checks, %d failures\n", gChecks, gFailures);
    if (gFailures) {
        std::printf("FAILED\n");
        return 1;
    }
    std::printf("ALL PASSED\n");
    return 0;
}
