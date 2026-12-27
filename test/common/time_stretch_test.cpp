// Standalone native tests for SoLoud::TimeStretch
// (src/soloud/src/core/soloud_timestretch.cpp), the time stretch behind the
// pitch-preserving speed change, driven directly on synthetic signals,
// without the mixer: its speech algorithm, Sonic's pitch-synchronous
// overlap-add, and its music one, SoLoud::MusicStretch
// (soloud_musicstretch.cpp, over Signalsmith Stretch). Every read through
// play() also checks that a read gives fewer frames than asked only when the
// source has come up short (or a piece of the music algorithm has ended).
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
//             changes, reset(), captureStateInto() and restoreState();
//
// The music algorithm (MusicStretch, through the TimeStretch in MUSIC mode
// unless said otherwise):
//
//   music-formats   supports(), init() and fits() take 8-192 kHz and refuse
//             the rest, snapshots only when asked for; the TimeStretch takes
//             the music algorithm only for the format of its MusicStretch,
//             changes algorithm at once while empty, and setMusic() gives
//             back the one it replaces;
//   music-same      at speed 1 the output is the source within rounding
//             (-120 dB), the same in pieces of any length;
//   music-length    from 1/64x to 64x the output lasts the source divided by
//             the speed, plus 60 ms * (1 - 1 / speed), within 1 + 2 / speed
//             frames;
//   music-onset     bursts in silence are heard at their time within 1 ms
//             from 0.5x to 2x, within 8 ms elsewhere;
//   music-pitch     from 1/16x to 16x a tone keeps its pitch within 0.1% (1%
//             below 0.5x, where the phases turn at random), and a chord its
//             notes: at most -20 dB of its power off them;
//   music-high      a high tone over a low one keeps its level within 1 dB;
//   music-channels  channels in opposite phase stay opposite within 1e-3,
//             equal ones equal within 1e-4, and a tone in one channel stays
//             60 dB under in the other;
//   music-end       a source that ends faded out, or that stops at once, ends
//             with no step larger than a 350 Hz tone has;
//   music-silence   silence in the source, long enough for the library to
//             stop stretching, is stretched as the rest: the sound before
//             it ends, and the sound after it starts, with no step, and the
//             silence stays silent;
//   music-changes   the speed changed on every read leaves no such step, and
//             every frame of the source is read;
//   music-drain     switched off, the stretch gives what it holds as it is,
//             from the frame heard, as many frames as heldOutputFrames(1)
//             said; on again it is a new stretch from there; neither leaves
//             a step 1.5 times a tone's, nor a frame of the source unread;
//   music-switch    from one algorithm to the other while the source plays:
//             no step larger than a tone's, every frame read, the length off
//             by a period and the latency of the music algorithm a change at
//             most; a change made again once the stretch has emptied fades
//             in as well; a change asked while the speech algorithm holds
//             audio, then a drain: the speech algorithm gives what it holds
//             as without the change, which comes with the next read;
//   music-gap       a source that has no data for a read every few reads: a
//             piece ends at each gap and the next starts with the data, every
//             frame read, the length within 2 frames a piece, no step;
//   music-format    the source changes format: a format with no MusicStretch
//             takes the speech algorithm, each part is what a new stretch of
//             its algorithm gives, and a format found later takes the music
//             algorithm;
//   music-held      a source that runs out: the stretch gives what
//             heldOutputFrames() said, within 1 + 1 / speed frames;
//   music-given     givenInRead() as in given;
//   music-snapshot  restored from a snapshot (also while draining, after
//             the end, and between two pieces with part of the output of the
//             first given), the same output as the original, and the same
//             moves of the position (with one pending in the snapshot);
//             snapshots of the other algorithm, of another format or damaged
//             are refused, and a snapshot of the speech algorithm restores
//             that one;
//   music-alloc     nothing allocates or frees after init(): reads, drains,
//             gaps, format and speed changes, refilled and restored spares;
//   music-bad       NaN and infinities as in bad; a speed that is not one
//             plays at speed 1, speeds beyond 1/64x and 64x at those;
//   music-heard     MusicStretch::heardFrame(), which keeps the position of
//             a voice on what is heard, moves in each give() by what the
//             frames play of the source, within 2 frames: 1 a frame in the
//             first output latency of a piece, then the speed of the chunk
//             made the output latency before (a change of speed is heard
//             that much later); by their number in a drain(); from a piece
//             to the next only between them: also while the output of a
//             piece that has ended is given, before and after the next
//             piece starts, and after a drain and a resume.
//
// No audio device and no assets.
//
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/time_stretch_test.sh [--asan] [case]

#include "soloud_timestretch.h"
#include "soloud_musicstretch.h"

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

// The snapshot of a stretch that uses the speech algorithm.
TimeStretchSnapshot *speechSnapshot(SoLoud::FilterStateSnapshot *s) {
    CHECK(s == nullptr || !SoLoud::MusicStretch::isSnapshot(s),
          "a snapshot of the music algorithm from the speech algorithm");
    return static_cast<TimeStretchSnapshot *>(s);
}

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
    // The reads that gave fewer frames than asked.
    unsigned shortReads = 0;

    long long total() const {
        long long n = 0;
        for (auto &s : segs) n += s.frames;
        return n;
    }

    static unsigned int read(void *u, float *buf, unsigned frames, unsigned stride,
                             unsigned *channels, float *rate) {
        Source *s = static_cast<Source *>(u);
        const unsigned got = s->give(buf, frames, stride, channels, rate);
        if (got < frames) s->shortReads++;
        return got;
    }

    unsigned give(float *buf, unsigned frames, unsigned stride, unsigned *channels, float *rate) {
        Source *s = this;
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
        // A segment without frames has no samples: memcpy takes no null
        // pointer, even for no bytes.
        for (unsigned c = 0; c < g.channels && k > 0; c++)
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
// done. speedAt(read index) and pieceAt(read index) choose each read. A read
// gives fewer frames than asked only when the source has come up short in
// it, or when a piece of the MusicStretch has ended in it, after the source
// came up short before: the engine takes it for a source that has no more.
template <class Speed, class Piece>
Output play(TimeStretch &ts, Source &src, Speed speedAt, Piece pieceAt, int maxReads = 2000000) {
    Output out;
    std::vector<float> buf((size_t)kBlock * kMax);
    int idle = 0, early = 0, firstEarly = -1;
    for (int k = 0; k < maxReads && idle < 3; k++) {
        const unsigned n = pieceAt(k);
        const unsigned shortBefore = src.shortReads;
        const unsigned got = ts.read(buf.data(), n, kBlock, speedAt(k), Source::read, &src);
        if (got < n && src.shortReads == shortBefore && !(ts.usesMusic() && ts.isEmpty())) {
            if (early++ == 0) firstEarly = k;
        }
        for (unsigned c = 0; c < kMax; c++)
            out.ch[c].insert(out.ch[c].end(), buf.begin() + (size_t)c * kBlock,
                             buf.begin() + (size_t)c * kBlock + got);
        idle = got == 0 ? idle + 1 : 0;
    }
    CHECK(early == 0, "%d reads gave fewer frames than asked with the source not short, the first read %d",
          early, firstEarly);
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
        std::unique_ptr<TimeStretchSnapshot> snap(speechSnapshot(ts.captureState()));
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
    double mildWorst = 0, farWorst = 0;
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
        const bool mild = v > 0.5 && v < 2;
        const double tol = mild ? longestPeriod(rate) * 1000.0 / rate : 2.0;
        double &worst = mild ? mildWorst : farWorst;
        worst = std::max(worst, err);
        CHECK(err <= tol, "%d Hz, %u channels, %.3fx, %u frames: %zu out, %.1f due (%.2f ms off)",
              rate, ch, v, src.segs[0].frames, o.frames(), due, err);
    }
    std::printf("    worst error of the length: %.1f ms between 0.5x and 2x, %.2f ms elsewhere\n",
                mildWorst, farWorst);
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
            std::unique_ptr<TimeStretchSnapshot> snap(speechSnapshot(big->captureState()));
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
        std::unique_ptr<TimeStretchSnapshot> snap(speechSnapshot(ts->captureState()));
        CHECK(snap != nullptr, "captureState() gave nothing");
        if (!snap) continue;
        // Refilled in place, a spare snapshot holds the same state. One of
        // the largest format has room for any state.
        std::unique_ptr<TimeStretchSnapshot> spare(speechSnapshot(stretchFor(192000, 8)->captureState()));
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
        std::unique_ptr<TimeStretchSnapshot> mono(speechSnapshot(t8->captureState()));
        const unsigned room = mono ? mono->mCapacity : 0;
        const std::vector<float> monoData(mono ? mono->mData : nullptr,
                                          mono ? mono->mData + room : nullptr);
        const int monoIn = mono ? mono->mNIn : 0;
        bool between = false;
        std::mt19937 g(7);
        for (int k = 0; k < 20000 && !between && mono; k++) {
            ts->read(buf.data(), 1 + (unsigned)(g() % 64), kBlock, 1.7, Source::read, &src);
            std::unique_ptr<TimeStretchSnapshot> now(speechSnapshot(ts->captureState()));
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
        std::unique_ptr<TimeStretchSnapshot> none(speechSnapshot(stretchFor(48000, 2)->captureState()));
        TimeStretch blank;
        CHECK(blank.init(48000, 2) == SoLoud::SO_NO_ERROR, "init");
        std::unique_ptr<TimeStretchSnapshot> empty(speechSnapshot(blank.captureState()));
        CHECK(empty && empty->mCapacity == 0 && none && none->mNIn == 0 && none->mNOut == 0,
              "a stretch without a format gave a snapshot with room");
        auto configured = stretchFor(48000, 2);
        CHECK(empty && configured->captureStateInto(empty.get()) && empty->mConfigured,
              "a snapshot with no room refused the state of a stretch that holds nothing");
        // fitsSnapshot(): only a snapshot of a stretch with room for all the
        // stretch can hold, whatever it holds now.
        std::unique_ptr<TimeStretchSnapshot> own(speechSnapshot(ts->captureState()));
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
        std::unique_ptr<TimeStretchSnapshot> big(speechSnapshot(ts->captureState()));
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
        std::unique_ptr<TimeStretchSnapshot> snap(speechSnapshot(ts->captureState()));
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
    std::unique_ptr<TimeStretchSnapshot> spare(speechSnapshot(stretchFor(192000, 8)->captureState()));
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


// ---------------------------------------------------------------------------
// The music algorithm: a MusicStretch (Signalsmith Stretch) run by the
// TimeStretch in MUSIC mode.

using SoLoud::MusicStretch;
using SoLoud::MusicStretchSnapshot;

// A stretch in MUSIC mode with a MusicStretch for this format, which *aMusic
// gets when given; buffers of the speech algorithm for this format, or for
// 192 kHz and 8 channels (largest).
std::unique_ptr<TimeStretch> musicFor(float rate, unsigned channels, bool largest = false,
                                      MusicStretch **aMusic = nullptr) {
    std::unique_ptr<TimeStretch> ts(new TimeStretch);
    const SoLoud::result r = largest ? ts->init(192000.f, 8) : ts->init(rate, channels);
    CHECK(r == SoLoud::SO_NO_ERROR, "init(%g, %u) = %d", largest ? 192000.0 : (double)rate,
          largest ? 8u : channels, (int)r);
    MusicStretch *m = new MusicStretch;
    const SoLoud::result mr = m->init(rate, channels, true);
    CHECK(mr == SoLoud::SO_NO_ERROR, "MusicStretch::init(%g, %u) = %d", (double)rate, channels,
          (int)mr);
    MusicStretch *old = ts->setMusic(m);
    CHECK(old == nullptr, "a new stretch had a MusicStretch");
    delete old;
    ts->setMode(TimeStretch::MUSIC);
    CHECK(ts->configure(rate, channels) && ts->usesMusic(),
          "configure(%g, %u) in MUSIC mode does not use the MusicStretch", (double)rate, channels);
    if (aMusic) *aMusic = m;
    return ts;
}

int outputLatency(float rate) {
    MusicStretch m;
    CHECK(m.init(rate, 1, false) == SoLoud::SO_NO_ERROR, "MusicStretch::init(%g, 1)", (double)rate);
    return m.getOutputLatency();
}

int inputLatency(float rate) {
    MusicStretch m;
    CHECK(m.init(rate, 1, false) == SoLoud::SO_NO_ERROR, "MusicStretch::init(%g, 1)", (double)rate);
    return m.getInputLatency();
}

// The output frame where source frame p of a piece is heard at speed v: the
// start plays the output latency at speed 1.
double heardOut(double p, double v, int latency) {
    return p <= latency ? p : latency + (p - latency) / v;
}

// The source frame heard at output frame t of a piece.
double heardIn(double t, double v, int latency) {
    return t <= latency ? t : latency + (t - latency) * v;
}

int musicFade(int rate) { return std::max(1, std::min((int)kBlock, (int)std::lround(rate * 0.005))); }

// A tone whose last 5 ms fade out, as the data of a stream does before a
// gap: one that stops at once has a step of its own, which the library
// spreads over its window, before the end.
Segment fadedTone(float rate, unsigned channels, double seconds, double freq, bool noisy = false) {
    Segment s = tone(rate, channels, seconds, freq, noisy);
    const unsigned fade = std::min(s.frames, (unsigned)std::lround(rate * 0.005));
    for (unsigned c = 0; c < channels; c++)
        for (unsigned i = 0; i < fade; i++)
            s.x[(size_t)c * s.frames + s.frames - 1 - i] *= (float)(i + 1) / (float)(fade + 1);
    return s;
}

// The power of x[from, from + n) at n / 2 + 1 frequencies, with a Hann
// window; n a power of 2.
std::vector<double> powerSpectrum(const std::vector<float> &x, size_t from, size_t n) {
    std::vector<double> re(n), im(n, 0.0);
    for (size_t i = 0; i < n; i++)
        re[i] = (0.5 - 0.5 * std::cos(2 * kPi * (double)i / (double)n)) * x[from + i];
    for (size_t i = 1, j = 0; i < n; i++) {
        size_t bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }
    for (size_t len = 2; len <= n; len <<= 1) {
        for (size_t k = 0; k < len / 2; k++) {
            const double a = -2 * kPi * (double)k / (double)len;
            const double wr = std::cos(a), wi = std::sin(a);
            for (size_t i = 0; i < n; i += len) {
                const size_t p = i + k, q = p + len / 2;
                const double tr = wr * re[q] - wi * im[q], ti = wr * im[q] + wi * re[q];
                re[q] = re[p] - tr;
                im[q] = im[p] - ti;
                re[p] += tr;
                im[p] += ti;
            }
        }
    }
    std::vector<double> p(n / 2 + 1);
    for (size_t k = 0; k <= n / 2; k++) p[k] = re[k] * re[k] + im[k] * im[k];
    return p;
}

// The share of the power of x[from, from + n) away from the frequencies
// given (beyond 8 bins of each), from 20 Hz up, in dB.
double offNotes(const std::vector<float> &x, size_t from, size_t n, double rate,
                const std::vector<double> &freqs) {
    const std::vector<double> p = powerSpectrum(x, from, n);
    const double bin = rate / (double)n;
    double total = 0, off = 0;
    for (size_t k = (size_t)(20 / bin); k < p.size(); k++) {
        total += p[k];
        bool wanted = false;
        for (double f : freqs) wanted = wanted || std::fabs((double)k - f / bin) <= 8;
        if (!wanted) off += p[k];
    }
    return 10 * std::log10(std::max(off, 1e-30) / std::max(total, 1e-30));
}

// The centre of the power of x within 20 Hz of f, over the whole of x but
// its first and last tenth: power spectra of bins of 2 Hz (up to 8 Hz when
// x is short), half overlapping, added.
double bandCentre(const std::vector<float> &x, double rate, double f) {
    const size_t from = x.size() / 10, to = x.size() - x.size() / 10;
    size_t n = 1;
    while ((double)n < rate / 2) n *= 2;
    while (to < from + n && (double)n > rate / 8) n /= 2;
    if (to < from + n) return 0;
    std::vector<double> sum(n / 2 + 1, 0.0);
    for (size_t at = from; at + n <= to; at += n / 2) {
        const std::vector<double> p = powerSpectrum(x, at, n);
        for (size_t k = 0; k < p.size(); k++) sum[k] += p[k];
    }
    const double bin = rate / (double)n;
    double m = 0, e = 0;
    for (size_t k = 1; k < sum.size(); k++)
        if (std::fabs((double)k * bin - f) <= 20) {
            m += (double)k * bin * sum[k];
            e += sum[k];
        }
    return e > 0 ? m / e : 0;
}

void caseMusicFormats() {
    CHECK(MusicStretch::supports(8000, 1) && MusicStretch::supports(192000, kMax),
          "the limits are supported");
    CHECK(!MusicStretch::supports(7999.9f, 1) && !MusicStretch::supports(192000.1f, 1) &&
              !MusicStretch::supports(44100, 0) && !MusicStretch::supports(44100, kMax + 1) &&
              !MusicStretch::supports(std::nanf(""), 1) && !MusicStretch::supports(INFINITY, 1),
          "beyond the limits");
    {
        MusicStretch m;
        CHECK(!m.fits(48000, 2) && m.isEmpty() && m.captureState() == nullptr &&
                  m.newSnapshot() == nullptr,
              "before init");
        CHECK(m.init(48000, 2, false) == SoLoud::SO_NO_ERROR && m.fits(48000, 2) &&
                  !m.fits(44100, 2) && !m.fits(48000, 1) && m.isEmpty(),
              "init(48000, 2)");
        CHECK(m.newSnapshot() == nullptr, "a snapshot from newSnapshot() not asked for");
        std::unique_ptr<MusicStretchSnapshot> s(m.captureState());
        CHECK(s && MusicStretch::isSnapshot(s.get()) && m.fitsSnapshot(s.get()),
              "captureState() without the snapshots asked for");
        // A failed init() leaves nothing of the one before.
        CHECK(m.init(7999.f, 2, true) == SoLoud::INVALID_PARAMETER && !m.fits(48000, 2) &&
                  !m.fits(7999.f, 2) && m.captureState() == nullptr && !m.fitsSnapshot(s.get()),
              "after a failed init");
        CHECK(m.init(192001.f, 2, true) == SoLoud::INVALID_PARAMETER &&
                  m.init(44100, 0, true) == SoLoud::INVALID_PARAMETER &&
                  m.init(44100, kMax + 1, true) == SoLoud::INVALID_PARAMETER &&
                  m.init(std::nanf(""), 2, true) == SoLoud::INVALID_PARAMETER,
              "a format beyond the limits");
    }
    // Every supported format, in a stretch with buffers of the speech
    // algorithm for it or for the largest.
    for (int rate : kRates) {
        for (unsigned ch : {1u, 2u, 8u}) {
            for (bool largest : {false, true}) {
                Source src;
                src.segs.push_back(tone((float)rate, ch, 0.3, 210, true));
                auto ts = musicFor((float)rate, ch, largest);
                Output o = playAt(*ts, src, 1.7);
                const double due = heardOut(src.segs[0].frames, 1.7, outputLatency((float)rate));
                CHECK(std::fabs(o.frames() - due) <= 2, "%d Hz, %u channels: %zu frames, %.1f due",
                      rate, ch, o.frames(), due);
            }
        }
    }
    // MUSIC without a MusicStretch: the speech algorithm.
    {
        Source a, b;
        a.segs.push_back(tone(48000, 2, 0.5, 200, true));
        b = a;
        auto ts = stretchFor(48000, 2);
        ts->setMode(TimeStretch::MUSIC);
        CHECK(ts->getMode() == TimeStretch::MUSIC && !ts->usesMusic() && ts->isConfigured(),
              "MUSIC without a MusicStretch");
        auto plain = stretchFor(48000, 2);
        const Output oa = playAt(*ts, a, 1.5), ob = playAt(*plain, b, 1.5);
        CHECK(oa.ch[0] == ob.ch[0] && oa.ch[1] == ob.ch[1],
              "MUSIC without a MusicStretch does not give the speech algorithm's samples");
    }
    // A MusicStretch for one format: the other formats keep the speech
    // algorithm, also in MUSIC mode.
    {
        auto ts = stretchFor(44100, 2, true);
        MusicStretch *m = new MusicStretch;
        CHECK(m->init(48000, 2, false) == SoLoud::SO_NO_ERROR, "init");
        CHECK(ts->setMusic(m) == nullptr, "setMusic");
        CHECK(!ts->usesMusic() && ts->hasMusicFor(48000, 2) && !ts->hasMusicFor(44100, 2),
              "a MusicStretch for 48 kHz in SPEECH mode");
        ts->setMode(TimeStretch::MUSIC);
        CHECK(!ts->usesMusic() && ts->isConfigured() && ts->getSamplerate() == 44100,
              "MUSIC with a MusicStretch for another format");
        CHECK(ts->configure(48000, 2) && ts->usesMusic(), "configure(48000, 2) in MUSIC mode");
        CHECK(ts->configure(44100, 2) && !ts->usesMusic(), "configure(44100, 2) in MUSIC mode");
        CHECK(ts->configure(96000, 1) && !ts->usesMusic(), "configure(96000, 1) in MUSIC mode");
        ts->setMode(TimeStretch::SPEECH);
        CHECK(ts->configure(48000, 2) && !ts->usesMusic() && ts->getMode() == TimeStretch::SPEECH,
              "configure(48000, 2) in SPEECH mode");
        // An empty stretch takes the mode at once.
        ts->setMode(TimeStretch::MUSIC);
        CHECK(ts->usesMusic(), "an empty stretch does not take MUSIC at once");
        ts->setMode(TimeStretch::SPEECH);
        CHECK(!ts->usesMusic(), "an empty stretch does not take SPEECH at once");
        // Modes that are not one are SPEECH.
        ts->setMode(7);
        CHECK(ts->getMode() == TimeStretch::SPEECH && !ts->usesMusic(), "mode 7");
    }
    // setMusic() refuses while the MusicStretch in use holds audio, and
    // gives back the one it had.
    {
        MusicStretch *m = nullptr;
        auto ts = musicFor(48000, 2, false, &m);
        Source src;
        src.segs.push_back(tone(48000, 2, 1, 200, true));
        std::vector<float> buf((size_t)kBlock * kMax);
        for (int k = 0; k < 20; k++) ts->read(buf.data(), kBlock, kBlock, 1.3, Source::read, &src);
        CHECK(!ts->isEmpty(), "the stretch holds nothing");
        MusicStretch *other = new MusicStretch;
        CHECK(other->init(48000, 2, false) == SoLoud::SO_NO_ERROR, "init");
        CHECK(ts->setMusic(other) == other && ts->usesMusic() && !ts->isEmpty(),
              "a MusicStretch taken while the one in use holds audio");
        ts->reset();
        MusicStretch *old = ts->setMusic(other);
        CHECK(old == m && ts->usesMusic(), "setMusic() on an empty stretch");
        delete old;
        MusicStretch *back = ts->setMusic(nullptr);
        CHECK(back == other && !ts->usesMusic() && ts->isConfigured() &&
                  ts->getMode() == TimeStretch::MUSIC,
              "setMusic(nullptr) does not give the speech algorithm back");
        delete back;
    }
    // A stretch whose init() failed: the source as it is, MusicStretch or not.
    {
        TimeStretch ts;
        CHECK(ts.init(7999.f, 2) == SoLoud::INVALID_PARAMETER, "init(7999, 2)");
        MusicStretch *m = new MusicStretch;
        CHECK(m->init(48000, 2, true) == SoLoud::SO_NO_ERROR, "init");
        delete ts.setMusic(m);
        ts.setMode(TimeStretch::MUSIC);
        CHECK(!ts.configure(48000, 2) && !ts.usesMusic(), "configured without buffers");
        Source src;
        src.segs.push_back(tone(48000, 2, 0.05, 300, true));
        const Output o = playAt(ts, src, 1.5);
        CHECK(o.frames() == src.segs[0].frames && holds(o, 0, src.segs[0], src.segs[0].frames),
              "without buffers the source does not pass as it is");
    }
}

void caseMusicSame() {
    double worstDb = -1000;
    for (int rate : kRates) {
        for (unsigned ch : {1u, 2u}) {
            Source a;
            a.segs.push_back(tone((float)rate, ch, 0.6, 330, true));
            Source b = a;
            const Segment &s = a.segs[0];
            auto ta = musicFor((float)rate, ch), tb = musicFor((float)rate, ch);
            const Output oa = playAt(*ta, a, 1.0);
            std::mt19937 g(rate + ch);
            const Output ob = play(*tb, b, [](int) { return 1.0; },
                                   [&](int) { return 1 + (unsigned)(g() % kBlock); });
            CHECK(oa.frames() == s.frames, "%d Hz, %u channels: %zu frames out of %u", rate, ch,
                  oa.frames(), s.frames);
            bool same = ob.frames() == oa.frames();
            for (unsigned c = 0; c < ch && same; c++) same = oa.ch[c] == ob.ch[c];
            CHECK(same, "%d Hz, %u channels: read in pieces, other samples", rate, ch);
            // Near the source, but for the frames that fade at the end.
            const size_t n = std::min((size_t)s.frames, oa.frames()) - musicFade(rate);
            double err = 0, sig = 0;
            for (unsigned c = 0; c < ch; c++)
                for (size_t i = 0; i < n; i++) {
                    const double d = (double)oa.ch[c][i] - s.at(c, (unsigned)i);
                    err += d * d;
                    sig += (double)s.at(c, (unsigned)i) * s.at(c, (unsigned)i);
                }
            // The rounding of floats: the worst seen is -129 dB. A shift of
            // a frame gives about -30 dB, a gain off by 1e-5 -100 dB.
            const double db = 10 * std::log10(err / sig);
            worstDb = std::max(worstDb, db);
            std::printf("      %d Hz, %u ch: error %.1f dB\n", rate, ch, db);
            CHECK(db <= -120, "%d Hz, %u channels: %.1f dB from the source at 1x, -120 allowed", rate, ch,
                  db);
        }
    }
    std::printf("    worst difference from the source at 1x: %.1f dB\n", worstDb);
}

void caseMusicLength() {
    double worst = 0;
    for (int r = 0; r < 400; r++) {
        const int rate = kRates[gRng() % 8];
        const unsigned ch = r % 5 == 0 ? 1 + (unsigned)(gRng() % kMax) : 1;
        const double v = r % 10 == 0 ? 1.0 : logUniform(1.0 / 64, 64);
        const double seconds = std::min(uniform(0.005, 1.5), 4 * v);
        Source src;
        src.segs.push_back(tone((float)rate, ch, seconds, uniform(60, 500), true));
        auto ts = musicFor((float)rate, ch);
        Output o = playAt(*ts, src, v);
        const double due = heardOut(src.segs[0].frames, v, outputLatency((float)rate));
        const double err = std::fabs((double)o.frames() - due);
        worst = std::max(worst, (err - 1) * v);
        CHECK(err <= 1 + 2 / v, "%d Hz, %u channels, %.4fx, %u frames: %zu out, %.1f due", rate, ch,
              v, src.segs[0].frames, o.frames(), due);
    }
    std::printf("    worst error of the length: %.2f source frames\n", worst);
}

// A burst: 2 ms of a 3 kHz tone under a Hann window, from frame at.
void addBurst(Segment &s, unsigned at) {
    const int n = (int)s.rate / 500;
    for (int i = 0; i < n; i++) {
        const double w = 0.5 - 0.5 * std::cos(2 * kPi * (i + 0.5) / n);
        s.x[at + i] += (float)(0.8 * w * std::sin(2 * kPi * 3000.0 * i / s.rate));
    }
}

// The centre of the power of x[from, to).
double centre(const std::vector<float> &x, size_t from, size_t to) {
    double m = 0, p = 0;
    for (size_t i = from; i < to && i < x.size(); i++) {
        m += (double)i * x[i] * x[i];
        p += (double)x[i] * x[i];
    }
    return p > 0 ? m / p : -1;
}

void caseMusicOnset() {
    double worst = 0, worstMild = 0;
    for (int rate : {22050, 44100, 48000, 96000}) {
        const int lat = outputLatency((float)rate);
        for (double v : {0.25, 0.4, 0.5, 0.8, 1.0, 1.25, 1.6, 2.0, 3.0}) {
            // Bursts in silence, the first at the first frame.
            const double spacing = 0.5 * std::max(1.0, v);
            Segment s{(float)rate, 1, (unsigned)(rate * spacing * 5.5), {}};
            s.x.assign(s.frames, 0.f);
            std::vector<unsigned> at;
            for (int i = 0; i < 5; i++) {
                at.push_back(i == 0 ? 0 : (unsigned)(rate * spacing * i + gRng() % 1000));
                addBurst(s, at.back());
            }
            Source src;
            src.segs.push_back(s);
            auto ts = musicFor((float)rate, 1);
            const Output o = playAt(*ts, src, v);
            for (size_t i = 0; i < at.size(); i++) {
                const double p = centre(s.x, at[i], at[i] + rate / 500);
                const double want = heardOut(p, v, lat);
                const double half = rate * spacing / v / 2;
                const double got = centre(o.ch[0], (size_t)std::max(0.0, want - half),
                                          (size_t)(want + half));
                const double ms = (got - want) * 1000.0 / rate;
                // The library takes a window of the source every 30 ms of
                // output: beyond 0.5x to 2x a burst between two moves toward
                // one of them, by up to 6.5 ms at 3x. (Over 4x a burst can
                // fall between two windows and be lost.)
                const bool mild = v >= 0.5 && v <= 2;
                (mild ? worstMild : worst) = std::max(mild ? worstMild : worst, std::fabs(ms));
                CHECK(std::fabs(ms) <= (mild ? 1.0 : 8.0), "%d Hz, %.2fx: the burst at frame %u heard "
                      "%.2f ms from frame %.0f", rate, v, at[i], ms, want);
            }
        }
    }
    std::printf("    worst time of a burst: %.2f ms from 0.5x to 2x, %.2f ms elsewhere\n", worstMild,
                worst);
}

void caseMusicPitch() {
    double worst = 0, worstSlow = 0;
    for (int r = 0; r < 160; r++) {
        const int rate = kRates[gRng() % 8];
        const double f = uniform(70, std::min(3000.0, rate / 8.0)), v = logUniform(1.0 / 16, 16);
        Source src;
        src.segs.push_back(tone((float)rate, 1, std::max(0.3, 0.8 * v), f));
        auto ts = musicFor((float)rate, 1);
        Output o = playAt(*ts, src, v);
        // Below half speed the library turns the phases at random: a tone
        // spreads over a few Hz, and dips where extra zero crossings come.
        // The centre of its power is its pitch there.
        const bool slow = v < 0.5;
        const double got = slow ? bandCentre(o.ch[0], rate, f) : frequency(o.ch[0], rate);
        const double err = std::fabs(got / f - 1);
        (slow ? worstSlow : worst) = std::max(slow ? worstSlow : worst, err);
        CHECK(err <= (slow ? 0.01 : 0.001), "%d Hz, tone %.1f Hz, %.3fx: %.3f Hz out (error %.5f)", rate,
              f, v, got, err);
    }
    std::printf("    worst pitch error of a tone: %.5f from 0.5x, %.5f below\n", worst, worstSlow);

    // A chord, three notes and their second and third harmonics: the music
    // algorithm keeps its notes, which the speech algorithm, looking for one
    // period, does not.
    double worstChord = -1000;
    for (int rate : {44100, 48000}) {
        for (double v : {0.5, 0.75, 1.25, 1.5, 2.0, 3.0}) {
            const double notes[] = {220.0, 277.18, 329.63};
            std::vector<double> partials;
            Segment s{(float)rate, 1, (unsigned)(rate * 1.6 * std::max(1.0, v)), {}};
            s.x.assign(s.frames, 0.f);
            for (double n : notes)
                for (int h = 1; h <= 3; h++) {
                    partials.push_back(n * h);
                    for (unsigned i = 0; i < s.frames; i++)
                        s.x[i] += (float)(0.15 / h * std::sin(2 * kPi * n * h * i / rate + h + n));
                }
            Source a, b;
            a.segs.push_back(s);
            b = a;
            auto music = musicFor((float)rate, 1);
            auto speech = stretchFor((float)rate, 1);
            const Output om = playAt(*music, a, v), os = playAt(*speech, b, v);
            const size_t n = 32768;
            const double inDb = offNotes(s.x, (s.frames - n) / 2, n, rate, partials);
            const double mDb = offNotes(om.ch[0], (om.frames() - n) / 2, n, rate, partials);
            const double sDb = offNotes(os.ch[0], (os.frames() - n) / 2, n, rate, partials);
            worstChord = std::max(worstChord, mDb);
            CHECK(inDb < -60 && mDb <= -20, "a chord at %d Hz, %.2fx: %.1f dB of the power off its notes",
                  rate, v, mDb);
            std::printf("      a chord at %d Hz, %.2fx: off its notes %.1f dB, %.1f dB with the speech "
                        "algorithm\n", rate, v, mDb, sDb);
        }
    }
    std::printf("    a chord: at most %.1f dB of its power off its notes\n", worstChord);
}

// The power of x[from, from + n) within 8 bins of f.
double bandPower(const std::vector<float> &x, size_t from, size_t n, double rate, double f) {
    const std::vector<double> p = powerSpectrum(x, from, n);
    const double bin = rate / (double)n;
    double e = 0;
    for (size_t k = 0; k < p.size(); k++)
        if (std::fabs((double)k - f / bin) <= 8) e += p[k];
    return e;
}

void caseMusicHigh() {
    // A high tone over a low one, not one of its harmonics: it keeps its
    // level.
    double worst = 0;
    for (int rate : {44100, 48000}) {
        for (double f : {6013.0, 10013.0, 14013.0, 18013.0}) {
            for (double v : {0.5, 0.75, 1.5, 2.0, 3.0}) {
                Segment s = tone((float)rate, 1, 1.6 * std::max(1.0, v), 150);
                for (unsigned i = 0; i < s.frames; i++)
                    s.x[i] = 0.8f * s.x[i] + (float)(0.1 * std::sin(2 * kPi * f * i / rate));
                Source a;
                a.segs.push_back(s);
                auto music = musicFor((float)rate, 1);
                const Output om = playAt(*music, a, v);
                const size_t n = 16384;
                const double in = bandPower(s.x, (s.frames - n) / 2, n, rate, f);
                const double m = 10 * std::log10(bandPower(om.ch[0], (om.frames() - n) / 2, n, rate, f) / in);
                worst = std::max(worst, std::fabs(m));
                CHECK(std::fabs(m) <= 1, "%d Hz, a %.0f Hz tone over 150 Hz at %.2fx: %.2f dB", rate, f, v, m);
            }
        }
    }
    std::printf("    a high tone over a low one: its level within %.2f dB\n", worst);
}

void caseMusicChannels() {
    // The library takes the phases of the channels from each other: they
    // keep their relations, but for rounding.
    double worstOpposite = 0, worstEqual = 0, worstCross = -1000;
    for (int rate : {16000, 44100, 96000}) {
        for (double v : {0.6, 1.0, 1.5, 3.0}) {
            Source src;
            Segment s = tone((float)rate, 2, 1.2, 180);
            for (unsigned i = 0; i < s.frames; i++) s.x[s.frames + i] = -s.x[i];
            src.segs.push_back(s);
            auto ts = musicFor((float)rate, 2);
            const Output o = playAt(*ts, src, v);
            double most = 0;
            for (size_t i = 0; i < o.frames(); i++)
                most = std::max(most, (double)std::fabs(o.ch[1][i] + o.ch[0][i]));
            const double got = frequency(o.ch[0], rate);
            worstOpposite = std::max(worstOpposite, most);
            CHECK(std::fabs(got / 180 - 1) <= 0.001 && most <= 1e-3,
                  "opposite phase, %d Hz, %.1fx: %.2f Hz out, the channels %.3g from opposite", rate, v,
                  got, most);

            Source eq;
            Segment e = tone((float)rate, 8, 0.6, 240, true);
            for (unsigned c = 1; c < 8; c++)
                std::memcpy(e.x.data() + (size_t)c * e.frames, e.x.data(), sizeof(float) * e.frames);
            eq.segs.push_back(e);
            auto t8 = musicFor((float)rate, 8);
            const Output o8 = playAt(*t8, eq, v);
            double apart = o8.frames() > 0 ? 0 : 1;
            for (unsigned c = 1; c < 8; c++)
                for (size_t i = 0; i < o8.frames(); i++)
                    apart = std::max(apart, (double)std::fabs(o8.ch[c][i] - o8.ch[0][i]));
            worstEqual = std::max(worstEqual, apart);
            // In each band the channel with the most energy takes its phase
            // as it is, the others through more products: equal channels
            // come out apart by rounding (1e-5 seen, -94 dB under the tone).
            CHECK(apart <= 1e-4, "8 equal channels, %d Hz, %.1fx: %.3g apart", rate, v, apart);

            // Two tones, one in each channel: each stays in its own.
            Segment t = tone((float)rate, 2, 1.5 * std::max(1.0, v), 300);
            const Segment t2 = tone((float)rate, 1, 1.5 * std::max(1.0, v), 450);
            std::memcpy(t.x.data() + t.frames, t2.x.data(), sizeof(float) * t.frames);
            Source two;
            two.segs.push_back(t);
            auto tt = musicFor((float)rate, 2);
            const Output ot = playAt(*tt, two, v);
            const size_t n = rate >= 44100 ? 16384 : 8192;
            if (ot.frames() > n) {
                const std::vector<double> p0 = powerSpectrum(ot.ch[0], (ot.frames() - n) / 2, n);
                const double bin = (double)rate / n;
                auto band = [&](const std::vector<double> &p, double f) {
                    double e = 0;
                    for (size_t k = 0; k < p.size(); k++)
                        if (std::fabs(k - f / bin) <= 4) e += p[k];
                    return e;
                };
                const double cross = 10 * std::log10(band(p0, 450) / band(p0, 300));
                worstCross = std::max(worstCross, cross);
                CHECK(cross <= -60, "a tone in each channel, %d Hz, %.1fx: the other at %.1f dB", rate, v,
                      cross);
            } else {
                CHECK(false, "a tone in each channel, %d Hz, %.1fx: %zu frames out", rate, v, ot.frames());
            }
        }
    }
    std::printf("    channels: opposite within %.2g, equal within %.2g, the tone of the other channel "
                "at %.1f dB\n", worstOpposite, worstEqual, worstCross);
}

void caseMusicEnd() {
    // Sources that end faded out (see fadedTone()), and that stop at once:
    // the last 5 ms the library reads fade out (MusicStretch::end()).
    double worstRatio = 0;
    for (int r = 0; r < 300; r++) {
        const int rate = kRates[gRng() % 8];
        const double v = r % 7 == 0 ? 1.0 : logUniform(0.25, 12);
        const double f = uniform(80, 350);
        const bool faded = r % 2 == 0;
        const double seconds = uniform(0.05, 0.6);
        Source src;
        const Segment s = faded ? fadedTone((float)rate, 1, seconds, f) : tone((float)rate, 1, seconds, f);
        src.segs.push_back(s);
        auto ts = musicFor((float)rate, 1);
        const Output o = playAt(*ts, src, v);
        std::vector<float> x = o.ch[0];
        x.push_back(0);  // the silence after the end
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        // From the second frame: the first one follows the silence before
        // the start, which the source has too.
        const double step = largestStep(x, 1, x.size());
        worstRatio = std::max(worstRatio, step / toneStep);
        CHECK(step <= stepLimit(rate), "%d Hz, tone %.0f Hz, %.3fx, %u frames%s: step %.4f, a 350 Hz tone has %.4f",
              rate, f, v, s.frames, faded ? ", faded" : "", step, toneStep);
    }
    std::printf("    largest step up to the end: %.2f of a 350 Hz tone's\n", worstRatio);
}

void caseMusicSilence() {
    // A tone, digital silence long enough for the library to take it as
    // silence (two of its blocks of input, 240 ms), and another tone, both
    // fading in and out over 5 ms. Silence is stretched as any other input:
    // left to the library, after two blocks of it its process() would give
    // its input as it is, which cuts off at once what it still holds of the
    // first tone, and gives that later, when the second tone comes.
    double worstRatio = 0, worstSilent = 0;
    for (int rate : {16000, 44100, 48000}) {
        for (double v : {1.0, 2.0, 3.0, 4.0, 6.0, 8.0, 12.0, 16.0}) {
            const unsigned a = (unsigned)(rate * 0.6), z = (unsigned)(rate * std::max(0.8, 0.5 * v)),
                           b = (unsigned)(rate * 0.4);
            const unsigned fade = (unsigned)std::lround(rate * 0.005);
            Segment s{(float)rate, 1, a + z + b, {}};
            s.x.assign(s.frames, 0.f);
            for (unsigned i = 0; i < a; i++)
                s.x[i] = (float)(0.5 * std::sin(2 * kPi * 220 * i / rate) * std::min(1.0, (a - i) / (double)fade));
            for (unsigned i = 0; i < b; i++)
                s.x[a + z + i] = (float)(0.5 * std::sin(2 * kPi * 330 * i / rate) *
                                         std::min({1.0, (i + 1) / (double)fade, (b - i) / (double)fade}));
            Source src;
            src.segs.push_back(s);
            auto ts = musicFor((float)rate, 1);
            const Output o = playAt(*ts, src, v);
            const std::vector<float> &x = o.ch[0];
            const int latency = outputLatency((float)rate);
            const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
            const double step = largestStep(x, 1, x.size());
            worstRatio = std::max(worstRatio, step / toneStep);
            CHECK(step <= stepLimit(rate), "%d Hz, %.0fx, a tone, silence and a tone: step %.4f, a 350 Hz tone has %.4f",
                  rate, v, step, toneStep);
            // Between what the window keeps of the first tone and what it
            // takes of the second, 120 ms of output after and before.
            const double window = 0.12 * rate;
            const size_t from = (size_t)(heardOut(a, v, latency) + window),
                         to = (size_t)(heardOut(a + z, v, latency) - window);
            double silent = 0;
            for (size_t i = from; i < to && i < x.size(); i++) silent = std::max(silent, (double)std::fabs(x[i]));
            worstSilent = std::max(worstSilent, silent);
            CHECK(from < to && silent <= 1e-4, "%d Hz, %.0fx: up to %.3g in the silence (frames %zu to %zu)", rate, v,
                  silent, from, to);
            // The second tone is heard where it is due, and to its end.
            double second = 0;
            const size_t bFrom = (size_t)heardOut(a + z, v, latency), bTo = (size_t)heardOut(a + z + b, v, latency);
            for (size_t i = bFrom + (bTo - bFrom) / 4; i < bFrom + (bTo - bFrom) * 3 / 4 && i < x.size(); i++)
                second = std::max(second, (double)std::fabs(x[i]));
            CHECK(second > 0.3, "%d Hz, %.0fx: the second tone up to %.3f", rate, v, second);
        }
    }
    std::printf("    largest step: %.2f of a 350 Hz tone's; in the silence up to %.2g\n", worstRatio, worstSilent);
}

void caseMusicChanges() {
    double worstRatio = 0;
    for (int r = 0; r < 40; r++) {
        const int rate = kRates[1 + gRng() % 7];
        const double f = uniform(80, 350);
        Source src;
        src.segs.push_back(tone((float)rate, 1, 2, f));
        auto ts = musicFor((float)rate, 1);
        const bool smooth = r % 2 == 0;
        Output o = play(*ts, src,
                        [&](int k) {
                            return smooth ? std::exp(std::log(3.0) * std::sin(k * 0.05)) * 0.9
                                          : logUniform(0.3, 8);
                        },
                        [&](int) { return 1 + (unsigned)(gRng() % kBlock); });
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        const double step = largestStep(o.ch[0], 1, o.frames());
        worstRatio = std::max(worstRatio, step / toneStep);
        CHECK(step <= stepLimit(rate),
              "%d Hz, tone %.0f Hz, %s changes: step %.4f, a 350 Hz tone has %.4f", rate, f,
              smooth ? "smooth" : "random", step, toneStep);
        CHECK(src.pos == src.segs[0].frames, "%d Hz: %u of %u source frames read", rate, src.pos,
              src.segs[0].frames);
    }
    std::printf("    largest step with the speed changing: %.2f of a 350 Hz tone's\n", worstRatio);
}

void caseMusicDrain() {
    const int rate = 48000;
    const int lat = outputLatency(rate), inLat = inputLatency(rate);
    // The most the drain gives (MusicStretch::init()): over EXACT_SPEED it
    // starts after the frame heard.
    const int history = inLat + MusicStretch::EXACT_SPEED * (lat + MusicStretch::CHUNK_FRAMES) +
                        MusicStretch::CHUNK_INPUT + MusicStretch::BLOCK + musicFade(rate);
    const int fade = musicFade(rate);
    double worstRatio = 0, worstFrom = 0, worstOnStep = 0;
    long lost = 0, wrongRaw = 0, wrongHeld = 0, notFresh = 0, stuck = 0;
    std::vector<float> buf((size_t)kBlock * kMax);
    for (int r = 0; r < 90; r++) {
        const double f = uniform(80, 350);
        Source src;
        src.segs.push_back(tone((float)rate, 1, 4, f));
        const Segment &g = src.segs[0];
        auto ts = musicFor((float)rate, 1);
        const double v = r % 9 == 0 ? 1.0 : logUniform(0.25, r % 3 == 0 ? 16 : 4);
        std::vector<float> y;
        // On from the start of the source, for some reads.
        const int onReads = 2 + (int)(gRng() % 100);
        size_t given = 0;
        for (int k = 0; k < onReads; k++) {
            const unsigned got = ts->read(buf.data(), kBlock, kBlock, v, Source::read, &src);
            y.insert(y.end(), buf.begin(), buf.begin() + got);
            given += got;
        }
        const unsigned readOn = src.pos;
        // Off: what the stretch holds, then the source, block by block; on
        // again once it is empty, or while it drains (resume).
        const bool resume = r % 2 == 1;
        const int drainBlocks = 1 + (int)(gRng() % 4);
        std::vector<float> drained;
        double held = -1;
        int off = 0;
        bool resumed = false;
        for (; off < 1000; off++) {
            if (resume && off == drainBlocks && !ts->isEmpty()) {
                resumed = true;
                break;
            }
            unsigned got = ts->drain(buf.data(), kBlock, kBlock);
            if (held < 0) held = got + (ts->isEmpty() ? 0 : ts->heldOutputFrames(1));
            drained.insert(drained.end(), buf.begin(), buf.begin() + got);
            if (got < kBlock) {
                unsigned ch = 0;
                float sr = 0;
                got += Source::read(&src, buf.data() + got, kBlock - got, kBlock, &ch, &sr);
            }
            y.insert(y.end(), buf.begin(), buf.begin() + got);
            if (ts->isEmpty() && (off > 0 || gRng() % 2 == 0)) {
                off++;
                break;
            }
        }
        if (!ts->isEmpty() && !resumed) stuck++;
        // The drain: the source from the frame heard next to the last one
        // read, the first frames crossed from the stretched sound.
        const long from = (long)readOn - (long)held;
        bool raw = from >= 0;
        if (!resumed) {
            for (size_t i = (size_t)std::min<long>(fade, (long)drained.size()); i < drained.size() && raw; i++)
                raw = drained[i] == g.x[(size_t)from + i];
            wrongRaw += !raw;
            wrongHeld += (long)held != (long)drained.size();
        }
        double due = heardIn((double)given, v, lat);
        if (v > MusicStretch::EXACT_SPEED) due = std::max(due, (double)readOn - history);
        // A piece played to its end was cut at a whole output frame: the
        // frame heard is then the end of the source within half an output
        // frame, v / 2 source frames.
        const bool over = readOn == g.frames && held == 0;
        if (!resumed || drained.size() > (size_t)fade) {
            const double off = std::fabs(from - due) - (over ? v / 2 : 0);
            worstFrom = std::max(worstFrom, off);
            CHECK(off <= 2, "%.3fx after %zu frames: the drain starts at %ld, %.1f due", v, given, from,
                  due);
        }
        // On again, at another speed, to the end.
        const double v2 = logUniform(0.5, 3);
        const size_t onAt = y.size();
        const unsigned pos = resumed ? (unsigned)(from + drained.size()) : src.pos;
        for (int k = 0; k < 100000; k++) {
            const unsigned got = ts->read(buf.data(), kBlock, kBlock, v2, Source::read, &src);
            if (got == 0) break;
            y.insert(y.end(), buf.begin(), buf.begin() + got);
        }
        lost += (long)g.frames - (long)src.pos;
        // The rest is what a new stretch gives from there.
        Source rest;
        rest.segs.push_back(Segment{(float)rate, 1, g.frames - pos,
                                    std::vector<float>(g.x.begin() + pos, g.x.end())});
        auto fresh = musicFor((float)rate, 1);
        const Output want = playAt(*fresh, rest, v2);
        const bool same = y.size() - onAt == want.frames() &&
                          std::equal(want.ch[0].begin(), want.ch[0].end(), y.begin() + onAt);
        notFresh += !same;
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        const size_t tail = (size_t)(rate * 0.2);
        worstRatio = std::max(worstRatio,
                              largestStep(y, 1, y.size() > tail ? y.size() - tail : 0) / toneStep);
        worstOnStep = std::max(worstOnStep, largestStep(y, onAt > 0 ? onAt - 1 : 0, onAt + 2) / toneStep);
    }
    CHECK(worstRatio <= 1.5, "switching: step %.2f of a 350 Hz tone's", worstRatio);
    CHECK(stuck == 0, "switching: the stretch still held audio %ld times", stuck);
    CHECK(lost == 0, "switching: %ld source frames never read", lost);
    CHECK(wrongRaw == 0, "switching: %ld drains not the source as it is", wrongRaw);
    CHECK(wrongHeld == 0, "switching: %ld drains gave other than heldOutputFrames(1)", wrongHeld);
    CHECK(notFresh == 0, "switching: %ld times on again not as a new stretch from there", notFresh);
    std::printf("    largest step switching off and on: %.2f of a 350 Hz tone's (%.2f where on again)\n",
                worstRatio, worstOnStep);
    std::printf("    worst start of the drain: %.2f frames from the frame heard (past the cut's rounding)\n",
                worstFrom);
}

void caseMusicSwitch() {
    double worstRatio = 0, worstLength = 0;
    long lost = 0, wrongMode = 0;
    std::vector<float> buf((size_t)kBlock * kMax);
    for (int r = 0; r < 60; r++) {
        const int rate = r % 2 ? 48000 : 44100;
        const double f = uniform(80, 350);
        const double v = r % 6 == 0 ? 1.0 : logUniform(0.5, 3);
        Source src;
        src.segs.push_back(tone((float)rate, 1, 3, f));
        auto ts = musicFor((float)rate, 1);
        if (r % 4 >= 2) {
            ts->setMode(TimeStretch::SPEECH);
            ts->configure((float)rate, 1);
        }
        std::vector<float> y;
        int changes = 0, since = 0;
        for (int k = 0; k < 100000; k++) {
            if (k > 0 && gRng() % 25 == 0) {
                ts->setMode(ts->getMode() == TimeStretch::MUSIC ? TimeStretch::SPEECH
                                                                : TimeStretch::MUSIC);
                changes++;
                since = 0;
            }
            const unsigned got = ts->read(buf.data(), kBlock, kBlock, v, Source::read, &src);
            if (got == 0) break;
            y.insert(y.end(), buf.begin(), buf.begin() + got);
            // Some time after a change, the stretch uses its mode.
            if (++since == 40 && ts->usesMusic() != (ts->getMode() == TimeStretch::MUSIC))
                wrongMode++;
        }
        lost += (long)src.segs[0].frames - (long)src.pos;
        const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
        const size_t tail = tailFrames(rate, 0.5);
        const double step = largestStep(y, 1, y.size() > tail ? y.size() - tail : 0);
        worstRatio = std::max(worstRatio, step / toneStep);
        CHECK(step <= stepLimit(rate), "%d Hz, tone %.0f Hz, %.2fx, %d changes: step %.4f, %.4f allowed",
              rate, f, v, changes, step, stepLimit(rate));
        // Each piece of the speech algorithm lasts its source divided by
        // the speed within a period, each of the music algorithm its
        // output latency * (1 - 1 / speed) more.
        const double due = src.segs[0].frames / v;
        const double err = std::fabs((double)y.size() - due);
        const double music = outputLatency((float)rate) * std::fabs(1 - 1 / v);
        worstLength = std::max(worstLength, err / (changes + 1));
        CHECK(err <= (changes + 1) * (longestPeriod(rate) + music + 2.0),
              "%d Hz, %.2fx, %d changes: %zu frames out, %.0f due", rate, v, changes, y.size(), due);
    }
    CHECK(lost == 0, "mode changes: %ld source frames never read", lost);
    CHECK(wrongMode == 0, "mode changes: %ld times the stretch did not take its mode", wrongMode);

    // The change taken back while the MusicStretch fades out, then made
    // again once the faded end has been heard to the last frame of a read:
    // the stretch is empty, and setMode() changes algorithm at once. The
    // speech algorithm starts faded in.
    for (int rate : {44100, 48000}) {
        for (double v : {1.0, 0.6, 2.3}) {
            Source src;
            src.segs.push_back(tone((float)rate, 1, 3, 211));
            auto ts = musicFor((float)rate, 1);
            std::vector<float> y;
            auto readInto = [&](unsigned n) {
                const unsigned got = ts->read(buf.data(), n, kBlock, v, Source::read, &src);
                y.insert(y.end(), buf.begin(), buf.begin() + got);
            };
            for (int k = 0; k < 30; k++) readInto(kBlock);
            ts->setMode(TimeStretch::SPEECH);
            readInto(kBlock);
            ts->setMode(TimeStretch::MUSIC);
            const unsigned pos = src.pos;
            for (int k = 0; k < 1000 && !ts->isEmpty(); k++)
                readInto((unsigned)std::max(1.0, std::min((double)kBlock, std::ceil(ts->heldOutputFrames(v)))));
            CHECK(ts->isEmpty() && src.pos == pos && ts->usesMusic(),
                  "%d Hz, %.1fx: the faded end not heard alone (%u source frames read since)", rate, v,
                  src.pos - pos);
            ts->setMode(TimeStretch::SPEECH);
            CHECK(!ts->usesMusic(), "%d Hz, %.1fx: the speech algorithm not at once", rate, v);
            for (int k = 0; k < 10; k++) readInto(kBlock);
            const double step = largestStep(y, 1, y.size());
            worstRatio = std::max(worstRatio, step / (2 * 0.5 * std::sin(kPi * 350 / rate)));
            CHECK(step <= stepLimit(rate), "%d Hz, %.1fx, the change made again once empty: step %.4f, %.4f allowed",
                  rate, v, step, stepLimit(rate));
        }
    }

    // The change to the music algorithm asked while the speech algorithm
    // holds audio, then a drain (the switch turned off): what it holds
    // comes out as a drain without the change gives it, with no end faded
    // by the MusicStretch. The change comes with the next read of the
    // source.
    for (int rate : {44100, 48000}) {
        for (double v : {0.6, 0.8, 1.7}) {
            Source sa, sb;
            sa.segs.push_back(tone((float)rate, 1, 3, 211));
            sb.segs.push_back(tone((float)rate, 1, 3, 211));
            auto ta = musicFor((float)rate, 1), tb = musicFor((float)rate, 1);
            for (TimeStretch *t : {ta.get(), tb.get()}) {
                t->setMode(TimeStretch::SPEECH);
                t->configure((float)rate, 1);
            }
            for (int k = 0; k < 20; k++) {
                ta->read(buf.data(), kBlock, kBlock, v, Source::read, &sa);
                tb->read(buf.data(), kBlock, kBlock, v, Source::read, &sb);
            }
            const double held = tb->heldOutputFrames(1);
            tb->setMode(TimeStretch::MUSIC);
            CHECK(held > 0 && !tb->usesMusic(), "%d Hz, %.1fx: the change not pending (%.1f frames held)",
                  rate, v, held);
            auto drainAll = [&](TimeStretch &t, std::vector<float> &y) {
                for (int k = 0; k < 1000 && !t.isEmpty(); k++) {
                    const unsigned got = t.drain(buf.data(), kBlock, kBlock);
                    if (got == 0) break;
                    y.insert(y.end(), buf.begin(), buf.begin() + got);
                }
            };
            std::vector<float> ya, yb;
            drainAll(*ta, ya);
            drainAll(*tb, yb);
            CHECK(tb->isEmpty() && !tb->usesMusic() && yb.size() == ya.size() && (double)yb.size() == held &&
                      std::equal(ya.begin(), ya.end(), yb.begin()),
                  "%d Hz, %.1fx: the drain with the change pending gave %zu frames, %zu without it "
                  "(%.1f held)%s",
                  rate, v, yb.size(), ya.size(), held, tb->usesMusic() ? ", through the MusicStretch" : "");
            tb->read(buf.data(), kBlock, kBlock, v, Source::read, &sb);
            CHECK(tb->usesMusic(), "%d Hz, %.1fx: the change not made with the next read of the source", rate, v);
        }
    }
    std::printf("    largest step changing mode: %.2f of a 350 Hz tone's; length off by %.1f frames a change\n",
                worstRatio, worstLength);
}

// A stream as the engine reads it (Soloud::readSourceSamples_internal()):
// the last 5 ms of a read that comes up short before the end fade out, and
// the frames after the gap fade in. Each read is noted.
struct GapFaded {
    Source src;
    bool hadAudio = false;
    unsigned fadeInFrames = 0, fadeInLeft = 0;
    std::vector<unsigned> reads;

    static unsigned int read(void *u, float *buf, unsigned frames, unsigned stride,
                             unsigned *channels, float *rate) {
        GapFaded *g = static_cast<GapFaded *>(u);
        const unsigned got = Source::read(&g->src, buf, frames, stride, channels, rate);
        g->reads.push_back(got);
        const unsigned ch = *channels;
        if (g->fadeInLeft > 0) {
            const unsigned done = g->fadeInFrames - g->fadeInLeft;
            const unsigned count = std::min(got, g->fadeInLeft);
            for (unsigned i = 0; i < count; i++)
                for (unsigned c = 0; c < ch; c++)
                    buf[(size_t)c * stride + i] *= (float)(done + i + 1) / (float)(g->fadeInFrames + 1);
            g->fadeInLeft -= count;
        }
        const Source &s = g->src;
        const bool ended = s.seg + 1 >= s.segs.size() && s.pos >= s.segs[s.seg].frames;
        if (got < frames && !ended && (got > 0 || g->hadAudio)) {
            const unsigned n = std::max(1u, (unsigned)(0.005 * *rate + 0.5));
            const unsigned count = std::min(got, n);
            for (unsigned i = 0; i < count; i++)
                for (unsigned c = 0; c < ch; c++)
                    buf[(size_t)c * stride + got - count + i] *= (float)(count - i) / (float)(count + 1);
            g->fadeInFrames = n;
            g->fadeInLeft = n;
        }
        if (got > 0) g->hadAudio = true;
        return got;
    }
};

void caseMusicGap() {
    double worstRatio = 0, worstLength = 0;
    for (int rate : {44100, 48000})
        for (double v : {0.5, 0.8, 1.0, 1.5, 2.5, 6.0})
            for (unsigned every : {2u, 5u, 13u, 29u}) {
                GapFaded gf;
                gf.src.segs.push_back(tone((float)rate, 1, 2.5, uniform(80, 350)));
                gf.src.gapEvery = every;
                auto ts = musicFor((float)rate, 1);
                std::vector<float> buf((size_t)kBlock * kMax), y;
                int empty = 0;
                for (int k = 0; k < 200000 && empty < 3 * (int)every; k++) {
                    const unsigned got = ts->read(buf.data(), kBlock, kBlock, v, GapFaded::read, &gf);
                    y.insert(y.end(), buf.begin(), buf.begin() + got);
                    empty = got == 0 && gf.src.pos >= gf.src.segs[0].frames ? empty + 1 : 0;
                }
                CHECK(gf.src.pos == gf.src.segs[0].frames, "%d Hz, %.1fx, a gap every %u reads: %u of %u frames read",
                      rate, v, every, gf.src.pos, gf.src.segs[0].frames);
                // Each piece between two gaps lasts what it should.
                const int lat = outputLatency((float)rate);
                double due = 0;
                long piece = 0;
                int pieces = 0;
                for (unsigned n : gf.reads) {
                    piece += n;
                    if (n < kBlock) {
                        if (piece > 0) {
                            due += std::floor(heardOut((double)piece, v, lat) + 0.5);
                            pieces++;
                        }
                        piece = 0;
                    }
                }
                const double err = std::fabs((double)y.size() - due);
                worstLength = std::max(worstLength, err / std::max(1, pieces));
                CHECK(err <= 2.0 * pieces, "%d Hz, %.1fx, a gap every %u reads: %zu frames out, %.0f due (%d pieces)",
                      rate, v, every, y.size(), due, pieces);
                const double toneStep = 2 * 0.5 * std::sin(kPi * 350 / rate);
                const double step = largestStep(y, 1, y.size());
                worstRatio = std::max(worstRatio, step / toneStep);
                CHECK(step <= stepLimit(rate), "%d Hz, %.1fx, a gap every %u reads: step %.4f, %.4f allowed",
                      rate, v, every, step, stepLimit(rate));
            }
    std::printf("    largest step with gaps: %.2f of a 350 Hz tone's; length off by %.2f frames a piece\n",
                worstRatio, worstLength);
}

void caseMusicHeard() {
    int tails = 0;
    for (double v : {0.5, 2.0}) {
        const double other = v < 1 ? 0.8 : 1.5;
        MusicStretch m;
        CHECK(m.init(48000, 1, false) == SoLoud::SO_NO_ERROR, "init");
        std::vector<float> src(144000), out(512);
        for (size_t i = 0; i < src.size(); i++)
            src[i] = (float)(0.3 * std::sin(2 * kPi * 220.0 * (double)i / 48000.0));
        // The source of the piece: frames fed, and where it has no more (its
        // last chunk then holds more than 300 frames at both speeds).
        unsigned fed = 0, limit = 24400;
        // What heardFrame() is due to be at output frame aOut of a piece: the
        // first output latency plays at speed 1, then each frame plays at the
        // speed of the chunk made the output latency before it (speeds: the
        // output frame where each starts, and the speed).
        const double latency = m.getOutputLatency();
        std::vector<std::pair<double, double>> speeds;
        auto heardAt = [&](double aOut) {
            if (aOut <= latency)
                return aOut;
            const double to = aOut - latency;
            double h = latency;
            for (size_t i = 0; i < speeds.size(); i++) {
                const double a = speeds[i].first;
                const double b = i + 1 < speeds.size() ? std::min(speeds[i + 1].first, to) : to;
                if (b > a)
                    h += (b - a) * speeds[i].second;
            }
            return h;
        };
        // The output frames of the piece given so far.
        double given = 0;
        auto startPiece = [&](double aSpeed) {
            given = 0;
            speeds.assign(1, {0.0, aSpeed});
        };
        // One chunk of output at aSpeed, the source fed as the TimeStretch
        // feeds it (TimeStretch::produceMusic()); false when none comes. A
        // chunk is made once the one before has been given: it starts at
        // output frame `given`.
        auto produce = [&](double aSpeed) {
            if (speeds.back().second != aSpeed)
                speeds.push_back({given, aSpeed});
            for (;;) {
                if (!m.needsInput(aSpeed)) {
                    if (m.produce(aSpeed))
                        return true;
                    if (m.isIdle() || !m.needsInput(aSpeed))
                        return false;
                    continue;
                }
                if (fed >= limit) {
                    if (m.isIdle())
                        return false;
                    m.end();
                    continue;
                }
                const unsigned k = std::min(512u, limit - fed);
                m.append(src.data() + fed, k, k);
                fed += k;
            }
        };
        int gives = 0;
        // Gives what it holds in pieces of 100 frames, each moving
        // heardFrame() by what heardAt() says, within 2 frames (the library
        // reads whole frames: a chunk at speed s reads within a frame of its
        // frames times s).
        auto give = [&](const char *aWhat) {
            for (;;) {
                const double before = m.heardFrame();
                const unsigned k = m.give(out.data(), 512, 0, 100);
                if (k == 0)
                    return;
                gives++;
                const double moved = m.heardFrame() - before;
                const double due = heardAt(given + k) - heardAt(given);
                CHECK(std::fabs(moved - due) <= 2,
                      "%.1fx, %s: heardFrame() moved by %.3f in a give() of %u frames from output frame %.0f, "
                      "%.3f due", v, aWhat, moved, k, given, due);
                given += k;
            }
        };
        // The output of a piece that has ended, aLast frames still to give
        // when it ended: given in pieces of 100 frames, but aKeep frames, each
        // moving heardFrame() at the pace of its last chunk, which the frames
        // left cover.
        auto giveTail = [&](double aEnd, double aLast, const char *aWhat, unsigned aKeep) {
            const double pace = (heardAt(aEnd) - heardAt(aEnd - aLast)) / aLast;
            for (;;) {
                const double left = aEnd - given - aKeep;
                if (left < 1)
                    return;
                const double before = m.heardFrame();
                const unsigned k = m.give(out.data(), 512, 0, (unsigned)std::min(100.0, left));
                if (k == 0)
                    return;
                gives++;
                const double moved = m.heardFrame() - before;
                CHECK(std::fabs(moved - k * pace) <= 2,
                      "%.1fx, %s: heardFrame() moved by %.3f in a give() of %u frames, %.3f due", v, aWhat, moved,
                      k, k * pace);
                given += k;
            }
        };
        // A piece that ends: its last output is still to give when it ends.
        startPiece(v);
        bool ended = false;
        while (!ended && produce(v)) {
            ended = m.isIdle();
            if (!ended)
                give("the first piece");
        }
        CHECK(ended, "%.1fx: the first piece ends with output still to give", v);
        // Part of it while no piece runs.
        const double held = m.heldOutputFrames(1);
        const double end = given + held;
        giveTail(end, held, "the end of the first piece", 60);
        tails += held >= 160 && m.isIdle() && m.heldOutputFrames(1) == 60;
        // The next piece starts first: the output of the one before goes
        // first, and ends where it starts.
        limit = fed + 96000;
        m.append(src.data() + fed, 512, 512);
        fed += 512;
        giveTail(end, held, "the end of the first piece, the next one started", 0);
        CHECK(std::fabs(m.heardFrame()) < 1e-9 && m.heldOutputFrames(1) > 0 && given == end,
              "%.1fx: heardFrame() %.3f at the start of the next piece, %.0f of %.0f frames given", v,
              m.heardFrame(), given, end);
        // Its start at speed 1, then the speed, then another, heard the
        // output latency later.
        startPiece(v);
        int chunks = 0;
        for (int r = 0; r < 20 && produce(v); r++, chunks++)
            give("the second piece");
        for (int r = 0; r < 20 && produce(other); r++, chunks++)
            give("after a change of speed");
        CHECK(chunks == 40, "%.1fx: %d chunks of the second piece", v, chunks);
        // A drain from the frame heard next, one frame of the source a frame.
        int drains = 0;
        for (int i = 0; i < 20; i++) {
            const double before = m.heardFrame();
            const unsigned k = m.drain(out.data(), 512, 0, 100);
            if (k == 0)
                break;
            drains++;
            const double moved = m.heardFrame() - before;
            CHECK(std::fabs(moved - k) <= 1, "%.1fx: heardFrame() moved by %.3f in a drain() of %u frames", v,
                  moved, k);
        }
        CHECK(drains == 20, "%.1fx: %d drains", v, drains);
        // Then a new piece from there.
        m.resume();
        CHECK(std::fabs(m.heardFrame()) < 1e-9, "%.1fx: heardFrame() %.3f after resume()", v, m.heardFrame());
        startPiece(other);
        int after = 0;
        for (int r = 0; r < 20 && produce(other); r++, after++)
            give("after resume()");
        CHECK(after == 20 && gives > 200, "%.1fx: %d chunks after resume(), %d gives", v, after, gives);
    }
    CHECK(tails == 2, "the end of the first piece given while no piece runs at %d of 2 speeds", tails);
}

void caseMusicFormat() {
    // 44.1 kHz stereo with the music algorithm, then 22.05 kHz with 8
    // channels, which has no MusicStretch and takes the speech algorithm,
    // then 44.1 kHz stereo again: each part is what a new stretch of its
    // algorithm gives from the first frame of its format.
    for (unsigned piece : {kBlock, 300u, 129u})
        for (double v : {1.0, 1.5}) {
            Source src;
            src.segs.push_back(tone(44100, 2, 0.5, 200, false, true));
            src.segs.push_back(tone(22050, 8, 0.6, 300, false, true));
            src.segs.push_back(tone(44100, 2, 0.6, 250, false, true));
            auto ts = musicFor(44100, 2, true);
            std::vector<float> buf((size_t)kBlock * kMax);
            Output out;
            std::vector<unsigned> chans;
            std::vector<bool> music;
            int idle = 0;
            for (int k = 0; k < 100000 && idle < 3; k++) {
                const unsigned got = ts->read(buf.data(), piece, kBlock, v, Source::read, &src);
                for (unsigned c = 0; c < kMax; c++)
                    out.ch[c].insert(out.ch[c].end(), buf.begin() + (size_t)c * kBlock,
                                     buf.begin() + (size_t)c * kBlock + got);
                chans.insert(chans.end(), got, ts->getChannels());
                music.insert(music.end(), got, ts->usesMusic());
                idle = got == 0 ? idle + 1 : 0;
            }
            CHECK(src.seg == 2 && src.pos == src.segs[2].frames, "pieces of %u, %.1fx: the source not read to its end",
                  piece, v);
            CHECK(ts->usesMusic() && ts->getChannels() == 2, "pieces of %u, %.1fx: the last format has no music",
                  piece, v);
            size_t first8 = chans.size(), last2 = chans.size();
            for (size_t i = 0; i < chans.size(); i++) {
                if (chans[i] == 8 && first8 == chans.size()) first8 = i;
                if (chans[i] == 2 && first8 < chans.size() && last2 == chans.size()) last2 = i;
            }
            CHECK(first8 < chans.size() && last2 < chans.size() && !music[first8] && music[last2],
                  "pieces of %u, %.1fx: the algorithms do not follow the formats", piece, v);
            if (first8 >= chans.size() || last2 >= chans.size()) continue;
            auto start = [&](const Output &f, size_t labelled, unsigned channels) {
                for (size_t at = labelled > piece ? labelled - piece : 0; at < labelled + piece && at < out.frames(); at++)
                    if (sameFrames(out, at, f, channels) >= 256) return at;
                return out.frames();
            };
            Source f1, f2, f3;
            f1.segs.push_back(src.segs[0]);
            f2.segs.push_back(src.segs[1]);
            f3.segs.push_back(src.segs[2]);
            auto m1 = musicFor(44100, 2), s2 = stretchFor(22050, 8, true), m3 = musicFor(44100, 2);
            const Output o1 = playAt(*m1, f1, v), o2 = playAt(*s2, f2, v), o3 = playAt(*m3, f3, v);
            const size_t at2 = start(o2, first8, 8), at3 = start(o3, last2, 2);
            CHECK(sameFrames(out, 0, o1, 2) >= std::min(at2, o1.frames()) && at2 < out.frames(),
                  "pieces of %u, %.1fx: the first part is not a new music stretch's (%zu frames)", piece, v, at2);
            CHECK(at2 < out.frames() && at3 < out.frames() && sameFrames(out, at2, o2, 8) >= at3 - at2,
                  "pieces of %u, %.1fx: the part with 8 channels is not a new speech stretch's", piece, v);
            CHECK(at3 < out.frames() && sameFrames(out, at3, o3, 2) == o3.frames() &&
                      out.frames() - at3 == o3.frames(),
                  "pieces of %u, %.1fx: the last part is not a new music stretch's", piece, v);
        }

    // A stretch without a format (an automatic format not known yet), in
    // MUSIC mode: the first format, with a MusicStretch, is stretched from
    // its first frame by it.
    {
        Source src;
        src.unknownFirst = true;
        src.unknownReads = 2;
        src.segs.push_back(tone(44100, 2, 0.5, 220, true));
        Source known = src;
        known.unknownFirst = false;
        TimeStretch ts;
        CHECK(ts.init(192000, 8) == SoLoud::SO_NO_ERROR, "init");
        MusicStretch *m = new MusicStretch;
        CHECK(m->init(44100, 2, false) == SoLoud::SO_NO_ERROR, "init");
        delete ts.setMusic(m);
        ts.setMode(TimeStretch::MUSIC);
        CHECK(!ts.isConfigured() && ts.getMode() == TimeStretch::MUSIC, "without a format");
        const Output o = playAt(ts, src, 2);
        CHECK(ts.isConfigured() && ts.usesMusic(), "the format is not taken with the music algorithm");
        auto t = musicFor(44100, 2);
        const Output want = playAt(*t, known, 2);
        CHECK(o.frames() == want.frames() && sameFrames(o, 0, want, 2) == want.frames(),
              "%zu frames out, %zu from a stretch with the format from the start", o.frames(),
              want.frames());
    }
}

void caseMusicHeld() {
    double worst = 0;
    std::vector<float> buf((size_t)kBlock * kMax);
    for (int rate : {16000, 44100, 48000})
        for (double v : {0.4, 0.6, 0.8, 1.0, 1.1, 1.5, 2.5, 3.5, 6.0, 20.0})
            for (unsigned blocks : {3u, 9u, 30u, 31u, 47u}) {
                Starving s;
                s.src.segs.push_back(tone((float)rate, 1, (blocks * kBlock + 100.0) / rate, 150, false, true));
                auto ts = musicFor((float)rate, 1);
                s.ts = ts.get();
                s.speed = v;
                long after = -1;
                for (int k = 0; k < 100000; k++) {
                    const unsigned got = ts->read(buf.data(), kBlock, kBlock, v, Starving::read, &s);
                    if (after < 0 && s.said >= 0) after = 0;
                    if (after >= 0) after += got;
                    if (after >= 0 && got == 0 && ts->isEmpty()) break;
                }
                if (after < 0) {
                    CHECK(false, "%d Hz at %.2fx: the source never ran out", rate, v);
                    continue;
                }
                // The library is given whole source frames: the cut comes
                // within one of them, 1 / v output frames.
                const double off = (double)after - s.said;
                worst = std::max(worst, std::fabs(off) * std::min(1.0, v));
                CHECK(std::fabs(off) <= 1 + 1 / v, "%d Hz, %u blocks at %.2fx: %ld frames given after the source "
                      "ran out, heldOutputFrames() said %.1f", rate, blocks, v, after, s.said);
            }
    std::printf("    worst difference from what heldOutputFrames() said: %.2f source frames\n", worst);
}

void caseMusicGiven() {
    for (double speed : {0.5, 1.0, 1.5, 3.0, 7.0}) {
        Watched w;
        w.src.segs.push_back(tone(16000, 2, 1.5, 200, true));
        auto ts = musicFor(16000, 2);
        std::vector<float> buf((size_t)kBlock * kMax);
        w.ts = ts.get();
        w.dst = buf.data();
        w.stride = kBlock;
        w.channels = 2;
        long after = 0;
        for (int k = 0; k < 60; k++) {
            std::fill(buf.begin(), buf.end(), std::numeric_limits<float>::quiet_NaN());
            // Reads that end inside a piece of the MusicStretch's output.
            ts->read(buf.data(), 200 + (unsigned)(k * 97 % (kBlock - 200)), kBlock, speed, Watched::read, &w);
            after += ts->givenInRead() != 0;
        }
        CHECK(after == 0, "speed %.1f: givenInRead() is not 0 after %ld reads", speed, after);
        CHECK(w.calls > 0 && w.wrong == 0, "speed %.1f: %ld of %ld reads of the source see another givenInRead()",
              speed, w.wrong, w.calls);
        CHECK(w.middle > 0, "speed %.1f: the source is never read in the middle of a read()", speed);
    }
}

void caseMusicSnapshot() {
    long compared = 0, differ = 0, shiftsDiffer = 0, pending = 0, drains = 0, ends = 0;
    std::vector<float> buf((size_t)kBlock * kMax);
    // The moves of the position, in seconds, as the original's: a restore
    // counts the output still to give from the source frame heard at its
    // first frame, which the snapshot holds, so they may differ in the last
    // bits.
    auto sameShifts = [](const std::vector<double> &a, const std::vector<double> &b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); i++)
            if (!(std::fabs(a[i] - b[i]) <= 1e-12)) return false;
        return true;
    };
    for (int r = 0; r < 60; r++) {
        const int rate = kRates[1 + gRng() % 7];
        const unsigned ch = 1 + (unsigned)(gRng() % 3);
        Source src;
        src.segs.push_back(tone((float)rate, ch, uniform(0.4, 1.4), uniform(80, 400), true));
        src.gapEvery = r % 4 == 0 ? 13 : 0;
        MusicStretch *m = nullptr;
        auto ts = musicFor((float)rate, ch, false, &m);
        std::mt19937 g(r);
        auto speed = [](std::mt19937 &gg) {
            return gg() % 6 == 0 ? 1.0
                                 : std::exp(std::uniform_real_distribution<double>(std::log(0.1), std::log(8.0))(gg));
        };
        // A read, or a drain (switched off), of a random length, and what
        // it moves the position by.
        auto act = [&](TimeStretch &t, Source &s, std::mt19937 &gg, double &vv,
                       std::vector<std::vector<float>> *o, std::vector<double> *shifts) {
            if (gg() % 5 == 0) vv = speed(gg);
            const bool off = gg() % 8 == 0;
            const unsigned n = 1 + (unsigned)(gg() % kBlock);
            const unsigned got = off ? t.drain(buf.data(), n, kBlock)
                                     : t.read(buf.data(), n, kBlock, vv, Source::read, &s);
            if (o) {
                o->emplace_back(buf.begin(), buf.begin() + got);
                for (unsigned c = 1; c < ch; c++)
                    o->back().insert(o->back().end(), buf.begin() + (size_t)c * kBlock,
                                     buf.begin() + (size_t)c * kBlock + got);
            }
            if (shifts) shifts->push_back(t.takePositionShift());
        };
        double v = speed(g);
        const int before = 1 + (int)(g() % 80);
        // What these move the position by is not taken: the snapshot holds it.
        for (int k = 0; k < before; k++) act(*ts, src, g, v, nullptr, nullptr);
        if (r % 5 == 1) ts->drain(buf.data(), 1 + (unsigned)(g() % kBlock), kBlock);
        if (r % 5 == 2) {
            // The source has ended: what the stretch holds plays to its end.
            src.gapEvery = 0;
            for (int k = 0; k < 100000 && src.pos < src.segs[0].frames; k++)
                ts->read(buf.data(), kBlock, kBlock, v, Source::read, &src);
            ts->read(buf.data(), 1 + (unsigned)(g() % 64), kBlock, v, Source::read, &src);
            ends += !ts->isEmpty();
        }
        drains += m->isDraining();
        std::unique_ptr<SoLoud::FilterStateSnapshot> snap(ts->captureState());
        CHECK(snap && MusicStretch::isSnapshot(snap.get()), "captureState() gave no snapshot of the music algorithm");
        if (!snap) continue;
        std::unique_ptr<MusicStretchSnapshot> spare(m->newSnapshot());
        const bool refilled = spare && ts->captureStateInto(spare.get());
        const Source saved = src;
        const std::mt19937 gSaved = g;
        const double vSaved = v;
        std::vector<std::vector<float>> want;
        std::vector<double> wantShifts;
        for (int k = 0; k < 150; k++) act(*ts, src, g, v, &want, &wantShifts);
        // The move of the position the snapshot holds, not taken yet.
        {
            auto t3 = musicFor((float)rate, ch);
            CHECK(t3->restoreState(snap.get()), "restoreState() refused its own snapshot");
            pending += t3->takePositionShift() != 0;
        }
        for (int which = 0; which < 2; which++) {
            SoLoud::FilterStateSnapshot *from = which == 0 ? snap.get() : spare.get();
            if (which == 1 && !refilled) {
                CHECK(false, "captureStateInto() refused a snapshot from newSnapshot()");
                continue;
            }
            auto t2 = musicFor((float)rate, ch);
            CHECK(t2->restoreState(from), "restoreState() refused its own snapshot");
            Source s2 = saved;
            std::mt19937 g2 = gSaved;
            double v2 = vSaved;
            std::vector<std::vector<float>> got;
            std::vector<double> gotShifts;
            for (int k = 0; k < 150; k++) act(*t2, s2, g2, v2, &got, &gotShifts);
            compared++;
            differ += got != want;
            shiftsDiffer += !sameShifts(gotShifts, wantShifts);
        }
    }
    CHECK(differ == 0, "%ld of %ld restored stretches gave other samples", differ, compared);
    CHECK(shiftsDiffer == 0, "%ld of %ld restored stretches moved the position by other amounts", shiftsDiffer,
          compared);
    CHECK(pending > 10, "only %ld of 60 snapshots taken with a move of the position pending", pending);
    CHECK(drains > 0 && ends > 0, "snapshots while draining: %ld, after the end: %ld", drains, ends);

    // Taken between two pieces, part of the last output of the first given:
    // the rest of it and the next piece, the same samples and the same moves
    // of the position as from the original.
    for (int rate : {44100, 48000})
        for (double v : {0.6, 1.7, 3.0}) {
            Source src;
            src.segs.push_back(tone((float)rate, 2, 3.0, 220, true));
            src.gapEvery = 20;
            MusicStretch *m = nullptr;
            auto ts = musicFor((float)rate, 2, false, &m);
            for (int k = 0; k < 100000 && !(m->isIdle() && !m->isEmpty()); k++)
                ts->read(buf.data(), 7, kBlock, v, Source::read, &src);
            const unsigned held = (unsigned)m->heldOutputFrames(v);
            if (held >= 4) ts->read(buf.data(), held / 2, kBlock, v, Source::read, &src);
            if (!m->isIdle() || m->isEmpty()) {
                CHECK(false, "%d Hz, %.1fx: no piece ended with output still to give", rate, v);
                continue;
            }
            std::unique_ptr<SoLoud::FilterStateSnapshot> snap(ts->captureState());
            CHECK(snap != nullptr, "%d Hz, %.1fx: no snapshot between two pieces", rate, v);
            if (!snap) continue;
            const Source saved = src;
            auto play = [&](TimeStretch &t, Source &s, std::vector<float> &o, std::vector<double> &shifts) {
                for (int k = 0; k < 40; k++) {
                    const unsigned got = t.read(buf.data(), 97, kBlock, v, Source::read, &s);
                    for (unsigned c = 0; c < 2; c++)
                        o.insert(o.end(), buf.begin() + (size_t)c * kBlock, buf.begin() + (size_t)c * kBlock + got);
                    shifts.push_back(t.takePositionShift());
                }
            };
            std::vector<float> want, got;
            std::vector<double> wantShifts, gotShifts;
            play(*ts, src, want, wantShifts);
            auto t2 = musicFor((float)rate, 2);
            CHECK(t2->restoreState(snap.get()), "%d Hz, %.1fx: restoreState() refused its own snapshot", rate, v);
            Source s2 = saved;
            play(*t2, s2, got, gotShifts);
            CHECK(got == want, "%d Hz, %.1fx: restored between two pieces, other samples", rate, v);
            CHECK(sameShifts(gotShifts, wantShifts),
                  "%d Hz, %.1fx: restored between two pieces, other moves of the position", rate, v);
        }

    // The kinds of snapshot.
    {
        Source src;
        src.segs.push_back(tone(48000, 2, 1.0, 200, true));
        Source other = src;
        MusicStretch *m = nullptr;
        auto ts = musicFor(48000, 2, false, &m);
        auto sp = stretchFor(48000, 2);
        for (int k = 0; k < 20; k++) {
            ts->read(buf.data(), kBlock, kBlock, 1.3, Source::read, &src);
            sp->read(buf.data(), kBlock, kBlock, 1.3, Source::read, &other);
        }
        std::unique_ptr<SoLoud::FilterStateSnapshot> music(ts->captureState()), speech(sp->captureState());
        CHECK(music && speech && MusicStretch::isSnapshot(music.get()) &&
                  !MusicStretch::isSnapshot(speech.get()),
              "the kinds of the snapshots");
        CHECK(!ts->captureStateInto(speech.get()) && !sp->captureStateInto(music.get()),
              "a snapshot of the other algorithm refilled");
        CHECK(ts->fitsSnapshot(music.get()) && !ts->fitsSnapshot(speech.get()) &&
                  sp->fitsSnapshot(speech.get()) && !sp->fitsSnapshot(music.get()),
              "fitsSnapshot() across the algorithms");
        SoLoud::FilterStateSnapshot untagged;
        OtherSnapshot oth;
        CHECK(!ts->captureStateInto(&untagged) && !ts->captureStateInto(&oth) && oth.unchanged() &&
                  !ts->captureStateInto(nullptr) && !ts->fitsSnapshot(&oth) && !ts->fitsSnapshot(nullptr),
              "a snapshot of another type refilled or taken");
        // Where no MusicStretch fits it: refused, and the stretch emptied.
        auto plain = stretchFor(48000, 2);
        auto t44 = musicFor(44100, 2);
        Source a = other, b = other;
        for (int k = 0; k < 10; k++) {
            plain->read(buf.data(), kBlock, kBlock, 1.3, Source::read, &a);
            t44->read(buf.data(), kBlock, kBlock, 1.3, Source::read, &b);
        }
        CHECK(!plain->restoreState(music.get()) && plain->isEmpty() && !plain->usesMusic(),
              "a snapshot of the music algorithm restored without a MusicStretch");
        CHECK(!t44->restoreState(music.get()) && t44->isEmpty(),
              "a snapshot of 48 kHz restored with a MusicStretch for 44.1 kHz");
        // In SPEECH mode with a MusicStretch that fits: it goes on with the
        // music algorithm, in the mode it had.
        auto t = musicFor(48000, 2);
        t->setMode(TimeStretch::SPEECH);
        CHECK(!t->usesMusic() && t->restoreState(music.get()) && t->usesMusic() &&
                  t->getMode() == TimeStretch::MUSIC,
              "a snapshot of the music algorithm restored in SPEECH mode");
        // From newSnapshot(): an empty stretch.
        std::unique_ptr<MusicStretchSnapshot> blank(m->newSnapshot());
        CHECK(blank && m->fitsSnapshot(blank.get()) && ts->fitsSnapshot(blank.get()),
              "a snapshot from newSnapshot() does not fit");
        CHECK(blank && t->restoreState(blank.get()) && t->isEmpty() && t->usesMusic(),
              "a snapshot from newSnapshot() not an empty stretch");
        // A snapshot that does not hold together: refused, and the stretch
        // reset.
        std::unique_ptr<SoLoud::FilterStateSnapshot> badSnap(ts->captureState());
        MusicStretchSnapshot *bad = static_cast<MusicStretchSnapshot *>(badSnap.get());
        auto broken = [&](const char *what) {
            auto tb = musicFor(48000, 2);
            Source c = other;
            for (int k = 0; k < 10; k++) tb->read(buf.data(), kBlock, kBlock, 1.3, Source::read, &c);
            CHECK(!tb->restoreState(bad) && tb->isEmpty(), "a snapshot with %s restored", what);
        };
        const MusicStretchSnapshot keep = MusicStretchSnapshot();
        (void)keep;
        const unsigned frames = bad->mRingFrames;
        bad->mRingFrames = bad->mRingCapacity + 1;
        broken("more frames than room");
        bad->mRingFrames = frames;
        const double carry = bad->mCarry;
        bad->mCarry = std::nan("");
        broken("a NaN carry");
        bad->mCarry = carry;
        const int state = bad->mState;
        bad->mState = 9;
        broken("an unknown state");
        bad->mState = state;
        const unsigned bp = bad->mBreakpointCount;
        bad->mBreakpointCount = 1;
        broken("one breakpoint");
        bad->mBreakpointCount = bp;
        auto tg = musicFor(48000, 2);
        CHECK(tg->restoreState(bad), "the snapshot put back together refused");
    }

    // A snapshot of the speech algorithm with MUSIC set while it holds
    // audio: restored, it goes on as the original, change of algorithm
    // included.
    {
        Source src;
        src.segs.push_back(tone(44100, 1, 1.5, 180, true));
        auto ts = musicFor(44100, 1);
        ts->setMode(TimeStretch::SPEECH);
        ts->configure(44100, 1);
        for (int k = 0; k < 30; k++) ts->read(buf.data(), 300, kBlock, 1.4, Source::read, &src);
        ts->setMode(TimeStretch::MUSIC);
        CHECK(!ts->usesMusic() && !ts->isEmpty(), "the speech algorithm holds nothing");
        std::unique_ptr<SoLoud::FilterStateSnapshot> snap(ts->captureState());
        CHECK(snap && !MusicStretch::isSnapshot(snap.get()), "not a snapshot of the speech algorithm");
        const Source saved = src;
        const Output want = playAt(*ts, src, 1.4);
        auto t2 = musicFor(44100, 1);
        Source s2 = saved;
        CHECK(snap && t2->restoreState(snap.get()) && !t2->usesMusic() && t2->getMode() == TimeStretch::MUSIC,
              "restored");
        const Output got = playAt(*t2, s2, 1.4);
        CHECK(got.ch[0] == want.ch[0] && t2->usesMusic(), "the restored stretch gives other samples");
    }
}

void caseMusicAlloc() {
    Source src;
    src.segs.push_back(tone(44100, 2, 0.8, 200, true));
    src.segs.push_back(tone(22050, 8, 0.4, 300, true));  // no MusicStretch: the speech algorithm
    src.segs.push_back(tone(4000, 1, 0.3, 300, true));   // passes as it is
    src.segs.push_back(tone(44100, 2, 0.8, 300, true));
    src.gapEvery = 9;
    MusicStretch *m = nullptr;
    auto ts = musicFor(44100, 2, true, &m);
    std::unique_ptr<MusicStretchSnapshot> musicSpare(m->newSnapshot());
    std::unique_ptr<TimeStretchSnapshot> speechSpare(speechSnapshot(stretchFor(192000, 8)->captureState()));
    std::vector<float> buf((size_t)kBlock * kMax);
    gAllocs = gFrees = 0;
    gCount = true;
    int idle = 0;
    bool refilled = true, restored = true;
    SoLoud::FilterStateSnapshot *last = nullptr;
    for (int k = 0; k < 100000 && idle < 3; k++) {
        const double v = k % 50 < 10 ? 1.0 : 0.3 + (k % 9) * 0.6;
        unsigned got;
        if (k % 23 == 0)
            got = ts->drain(buf.data(), kBlock, kBlock);
        else
            got = ts->read(buf.data(), 1 + (unsigned)(k * 37 % kBlock), kBlock, v, Source::read, &src);
        if (k % 57 == 0) ts->setMode(k % 114 == 0 ? TimeStretch::SPEECH : TimeStretch::MUSIC);
        if (k % 31 == 0) {
            last = ts->usesMusic() ? (SoLoud::FilterStateSnapshot *)musicSpare.get() : speechSpare.get();
            refilled = refilled && ts->captureStateInto(last);
        }
        if (k % 97 == 0 && last) restored = restored && ts->restoreState(last);
        if (k % 211 == 0) ts->reset();
        idle = got == 0 && src.seg + 1 >= src.segs.size() ? idle + 1 : 0;
    }
    ts->configure(8000, 1);
    ts->configure(44100, 2);
    ts->setMode(TimeStretch::SPEECH);
    ts->setMode(TimeStretch::MUSIC);
    ts->configure(192000, 8);
    gCount = false;
    CHECK(refilled && restored, "a spare refused (refilled %d, restored %d)", refilled, restored);
    CHECK(gAllocs == 0 && gFrees == 0, "%ld allocations and %ld frees after init()", gAllocs, gFrees);
}

void caseMusicBad() {
    for (double v : {0.5, 1.0, 1.5, 3.0}) {
        const int rate = 44100;
        Segment s = tone((float)rate, 2, 1.6, 200);
        const unsigned at = rate / 2;
        for (unsigned i = at; i < at + 480; i++)
            for (unsigned c = 0; c < 2; c++) s.x[(size_t)c * s.frames + i] = std::nanf("");
        for (unsigned i = at + 480; i < at + 960; i++)
            for (unsigned c = 0; c < 2; c++) s.x[(size_t)c * s.frames + i] = (i % 2) ? INFINITY : -INFINITY;
        for (unsigned i = at + 960; i < at + 1000; i++)
            for (unsigned c = 0; c < 2; c++) s.x[(size_t)c * s.frames + i] = 1e30f;
        Source src;
        src.segs.push_back(s);
        auto ts = musicFor((float)rate, 2);
        const Output o = playAt(*ts, src, v);
        const double due = heardOut(s.frames, v, outputLatency((float)rate));
        CHECK(std::fabs(o.frames() - due) <= 2, "NaN and infinities, %.1fx: %zu frames out, %.0f due", v,
              o.frames(), due);
        bool finite = o.frames() > 0;
        double most = 0;
        for (size_t i = 0; i < o.frames() && finite; i++) {
            finite = std::isfinite(o.ch[0][i]) && std::isfinite(o.ch[1][i]);
            most = std::max(most, (double)std::max(std::fabs(o.ch[0][i]), std::fabs(o.ch[1][i])));
        }
        CHECK(finite && most < 2, "NaN and infinities, %.1fx: not finite, or %.3g", v, most);
    }
    // A speed that is not one plays at speed 1; speeds beyond the limits
    // at the limits.
    const double limit = MusicStretch::MAX_SPEED;
    const struct {
        double v, as;
    } speeds[] = {{(double)std::nanf(""), 1},
                  {0, 1},
                  {-1, 1},
                  {(double)INFINITY, 1},
                  {-(double)INFINITY, 1},
                  {1e-9, 1 / limit},
                  {1e-3, 1 / limit},
                  {1e3, limit},
                  {1e9, limit}};
    for (auto sp : speeds) {
        Source a, b;
        a.segs.push_back(tone(22050, 1, sp.as < 1 ? 0.03 : 0.5, 300, true));
        b = a;
        auto ta = musicFor(22050, 1), tb = musicFor(22050, 1);
        const Output oa = playAt(*ta, a, sp.v), ob = playAt(*tb, b, sp.as);
        CHECK(oa.frames() > 0 && oa.ch[0] == ob.ch[0], "speed %g: not played at %g (%zu frames, %zu)", sp.v,
              sp.as, oa.frames(), ob.frames());
    }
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
        {"music-formats", caseMusicFormats}, {"music-same", caseMusicSame},
        {"music-length", caseMusicLength},   {"music-onset", caseMusicOnset},
        {"music-pitch", caseMusicPitch},     {"music-high", caseMusicHigh},
        {"music-channels", caseMusicChannels}, {"music-end", caseMusicEnd},
        {"music-silence", caseMusicSilence},
        {"music-changes", caseMusicChanges}, {"music-drain", caseMusicDrain},
        {"music-switch", caseMusicSwitch},   {"music-gap", caseMusicGap},
        {"music-format", caseMusicFormat},   {"music-held", caseMusicHeld},
        {"music-given", caseMusicGiven},     {"music-snapshot", caseMusicSnapshot},
        {"music-alloc", caseMusicAlloc},     {"music-bad", caseMusicBad},
        {"music-heard", caseMusicHeard},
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
