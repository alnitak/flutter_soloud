// Tests the pauses set with schedulePause() on the buffer and pull streams,
// which also pause and resume by themselves to wait for data.
//
// Scenarios (run one by naming it):
//
//   holds         Neither new data nor the end of it resumes a voice that the
//                 pause has stopped, and the user can resume it.
//   waits         A voice that has to wait for data before the pause is due,
//                 twice, plays for as long as one that never waits, with and
//                 without the render-ahead ring, alone and in a group.
//   due-waiting   A pause that is due when the voice runs out of data, or that
//                 comes due while the filters of the voice still play, holds
//                 the voice when the data comes. So does one without a delay
//                 on a voice that waits.
//   cancelled     A pause or a resume by the user before it is due cancels it,
//                 also for a voice that waits for data afterwards.
//
// It links the plugin's own `bindings.cpp`, so the streams are driven through
// the exports Dart uses, and mixes a real engine on miniaudio's null backend
// by hand: no audio hardware is used.
//
//   ./test/common/schedule_pause_test.sh [--asan] [scenario]

#include "bindings.h"
#include "enums.h"
#include "player.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {

constexpr unsigned int kRate = 44100;
constexpr unsigned int kQuantum = 512;
constexpr int kFloat = 0;

int gAssertions = 0;
int gFailures = 0;
#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::printf("  FAIL [%s:%d] " format "\n", __FILE__, __LINE__, \
                    ##__VA_ARGS__); \
    } \
} while (0)

// ---- Engine ----------------------------------------------------------------

int64_t gEngineId = 7300;
// The waits for data reported, and those reported over.
int gWaits = 0;
int gWaitsOver = 0;

void onVoiceEnded(unsigned int, double) {}
void onFileLoaded(enum PlayerErrors *, char *, unsigned int *, uint64_t *) {}
void onStateChanged(enum PlayerStateEvents *state) { std::free(state); }
void onMoreData(uint64_t) {}
void onBuffering(bool isBuffering, unsigned int, double) {
    ++(isBuffering ? gWaits : gWaitsOver);
}

// Starts an engine the test mixes by hand, runs `scenario`, disposes it.
template <typename Scenario>
void withEngine(unsigned int renderAhead, Scenario scenario) {
    prepareEngineInit(gEngineId);
    const PlayerErrors error =
        initEngine(-1, kRate, kQuantum, 2, 1, 64, renderAhead);
    EXPECT(error == PlayerErrors::noError, "initEngine: %d", error);
    if (error != PlayerErrors::noError) return;
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, gEngineId);
    ++gEngineId;
    // The device mixes nothing while the engine is not marked ready, which
    // mix() does not look at: the test is the only mixer.
    player->soloud.mEngineReady.store(0);
    player->soloud.setPostClipScaler(1.0f);
    gWaits = gWaitsOver = 0;
    scenario();
    dispose();
}

// Mixes `seconds`, or reads them from the ring as the device does, and gives
// how many frames of them are not silent.
unsigned int hear(double seconds) {
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError, "stopAudioDevice");
    SoLoud::Soloud &engine = player->soloud;
    const unsigned int frames = static_cast<unsigned int>(seconds * kRate);
    unsigned int heard = 0;
    std::vector<float> out(kQuantum * 2);
    const auto count = [&](unsigned int n) {
        for (unsigned int i = 0; i < n; ++i)
            heard += std::fabs(out[2 * i]) > 1e-6f;
    };
    if (!engine.isRenderAheadEnabled()) {
        for (unsigned int done = 0; done < frames; done += kQuantum) {
            engine.mix(out.data(), kQuantum);
            count(kQuantum);
        }
        return heard;
    }
    // The ring is filled only by an engine that is ready, by this thread and
    // by its render worker, whichever comes first. It is left full, so the
    // worker has nothing to add to it once this returns.
    engine.mEngineReady.store(1);
    engine.renderRingTopUp_internal();
    bool full = true;
    for (unsigned int done = 0; done < frames; done += 64) {
        const unsigned int read = engine.mRenderRing.read(out.data(), 64);
        full = full && read == 64;
        count(read);
        engine.renderRingTopUp_internal();
    }
    engine.mEngineReady.store(0);
    EXPECT(full, "the ring ran out of frames");
    return heard;
}

// ---- Streams ---------------------------------------------------------------

enum Kind { kPreserved, kReleased, kPull };
constexpr Kind kKinds[] = {kPreserved, kReleased, kPull};
const char *const kNames[] = {"preserved", "released", "pull"};
constexpr unsigned int kRings[] = {0, 2048};

unsigned int newStream(Kind kind) {
    unsigned int hash = 0;
    const PlayerErrors error =
        kind == kPull
            ? setPullBufferStream(&hash, 4u << 20, 0.5, kRate, 1, kFloat,
                                  60ull * kRate * 4, onBuffering, nullptr,
                                  onMoreData, nullptr)
            : setBufferStream(&hash, 64u << 20, kind,
                              /*bufferingTimeNeeds*/ 0.1, kRate, 1, kFloat,
                              onBuffering, nullptr);
    EXPECT(error == PlayerErrors::noError, "new stream: %d", error);
    return hash;
}

// Delivers `seconds` of a constant sound: it is silent only where the voice
// does not play.
void deliver(Kind kind, unsigned int hash, double seconds) {
    const std::vector<float> data(static_cast<size_t>(seconds * kRate), 0.1f);
    const auto *bytes = reinterpret_cast<const unsigned char *>(data.data());
    const unsigned int size = static_cast<unsigned int>(data.size() * 4);
    const PlayerErrors error =
        kind == kPull ? addPullBufferDataStream(hash, bytes, size, UINT64_MAX)
                      : addAudioDataStream(hash, bytes, size);
    EXPECT(error == PlayerErrors::noError, "delivery: %d", error);
}

unsigned int playStream(unsigned int hash) {
    unsigned int h = 0;
    const PlayerErrors error =
        play(hash, 0, 1.0f, 0.0f, false, false, 0, 0, -1, -1, 1.0f, &h);
    EXPECT(error == PlayerErrors::noError, "play: %d", error);
    return h;
}

// A stream that holds `seconds`, 0.1 s of which its voice `h` has played.
unsigned int playing(Kind kind, double seconds, unsigned int &h) {
    const unsigned int hash = newStream(kind);
    deliver(kind, hash, seconds);
    h = playStream(hash);
    hear(0.1);
    EXPECT(!getPause(h), "%s: the voice should play", kNames[kind]);
    return hash;
}

// ---- Scenarios -------------------------------------------------------------

void holds(unsigned int ring) {
    for (Kind kind : kKinds) withEngine(ring, [&] {
        unsigned int h = 0;
        const unsigned int hash = playing(kind, 2, h);
        schedulePause(h, 0.3f);
        hear(0.2);
        EXPECT(!getPause(h), "%s, ring %u: paused too early", kNames[kind], ring);
        hear(0.3);
        EXPECT(getPause(h), "%s, ring %u: not paused", kNames[kind], ring);

        deliver(kind, hash, 0.5);
        EXPECT(getPause(h), "%s, ring %u: resumed by data", kNames[kind], ring);
        EXPECT(hear(0.2) == 0, "%s, ring %u: heard while paused", kNames[kind],
               ring);
        // A pull stream ends by itself, with the last of its data.
        if (kind != kPull) {
            setDataIsEnded(hash);
            EXPECT(getPause(h), "%s, ring %u: resumed by the end of the data",
                   kNames[kind], ring);
        }
        setPause(h, false);
        EXPECT(hear(0.3) > 0.2 * kRate, "%s, ring %u: the user should resume it",
               kNames[kind], ring);
    });
}

void waits(unsigned int ring) {
    for (Kind kind : kKinds)
        for (bool group : {false, true}) {
            // The frames heard from the call on, without and with waits.
            unsigned int heard[2] = {0, 0};
            for (int waiting = 0; waiting < 2; ++waiting)
                withEngine(ring, [&] {
                    unsigned int h = 0;
                    const unsigned int hash =
                        playing(kind, waiting ? 0.6 : 4, h);
                    unsigned int target = h;
                    if (group) {
                        target = createVoiceGroup();
                        addVoiceToGroup(target, h);
                    }
                    schedulePause(target, 1.3f);
                    unsigned int frames = 0;
                    if (waiting) {
                        // It runs out of data 0.5 s after the call, and again
                        // 0.55 s later: a pull stream waits for 0.5 s of it.
                        for (double more : {0.55, 3.0}) {
                            frames += hear(1);
                            EXPECT(getPause(h), "%s, ring %u: no wait for data",
                                   kNames[kind], ring);
                            deliver(kind, hash, more);
                            EXPECT(!getPause(h),
                                   "%s, ring %u: not resumed by data",
                                   kNames[kind], ring);
                        }
                        EXPECT(gWaits == 2 && gWaitsOver == 2,
                               "%s, ring %u: %d waits, %d over", kNames[kind],
                               ring, gWaits, gWaitsOver);
                    }
                    frames += hear(2);
                    EXPECT(getPause(h), "%s, ring %u, %s%s: the pause is lost",
                           kNames[kind], ring, group ? "in a group, " : "",
                           waiting ? "with waits" : "without waits");
                    heard[waiting] = frames;
                });
            // The pause comes with a block. Two of them, at most, count as
            // played at each wait: the one the data does not fill, and the
            // one that finds none.
            EXPECT(std::abs(static_cast<int>(heard[1]) -
                            static_cast<int>(heard[0])) <= 5 * (int)kQuantum,
                   "%s, ring %u%s: %u frames heard with waits, %u without",
                   kNames[kind], ring, group ? ", in a group" : "", heard[1],
                   heard[0]);
        }
}

void dueWhileWaiting(unsigned int ring) {
    for (Kind kind : kKinds) {
        // As the data runs out: it can be met just before or just after.
        for (float due : {0.48f, 0.5f, 0.502f}) withEngine(ring, [&] {
            unsigned int h = 0;
            const unsigned int hash = playing(kind, 0.6, h);
            schedulePause(h, due);
            hear(1);
            EXPECT(getPause(h), "%s, ring %u: neither due nor out of data",
                   kNames[kind], ring);
            deliver(kind, hash, 2);
            const unsigned int more = hear(1);
            EXPECT(getPause(h) && more <= 0.06 * kRate,
                   "%s, ring %u, due after %g s: %u frames heard past the end "
                   "of the data, %s", kNames[kind], ring, due, more,
                   getPause(h) ? "paused" : "playing");
        });
        // While the pitch shift plays what it holds, 0.1 s, once the data has
        // run out.
        withEngine(ring, [&] {
            const unsigned int hash = newStream(kind);
            EXPECT(addFilter(hash, 0, PitchShiftFilter, -1) ==
                       PlayerErrors::noError, "addFilter");
            deliver(kind, hash, 0.6);
            const unsigned int h = playStream(hash);
            hear(0.1);
            schedulePause(h, 0.55f);
            hear(1);
            const int over = gWaitsOver;
            deliver(kind, hash, 2);
            EXPECT(getPause(h), "%s, ring %u: due while the filter still "
                   "played, resumed by data", kNames[kind], ring);
            EXPECT(gWaitsOver == over + 1, "%s, ring %u: the end of the wait "
                   "reported %d times", kNames[kind], ring, gWaitsOver - over);
            EXPECT(hear(0.3) == 0, "%s, ring %u: heard while paused",
                   kNames[kind], ring);
        });
        // Without a delay.
        withEngine(ring, [&] {
            unsigned int h = 0;
            const unsigned int hash = playing(kind, 0.6, h);
            hear(1);
            EXPECT(gWaits == 1 && getPause(h), "%s, ring %u: %d waits for data",
                   kNames[kind], ring, gWaits);
            schedulePause(h, 0.0f);
            deliver(kind, hash, 2);
            EXPECT(getPause(h), "%s, ring %u: paused at once while it waited, "
                   "resumed by data", kNames[kind], ring);
            EXPECT(gWaitsOver == 1, "%s, ring %u: the end of the wait reported "
                   "%d times", kNames[kind], ring, gWaitsOver);
            EXPECT(hear(0.3) == 0, "%s, ring %u: heard while paused",
                   kNames[kind], ring);
        });
    }
}

void cancelled(unsigned int ring) {
    for (Kind kind : kKinds)
        for (bool pauses : {false, true}) withEngine(ring, [&] {
            unsigned int h = 0;
            const unsigned int hash = playing(kind, 0.8, h);
            schedulePause(h, 1.0f);
            hear(0.1);
            if (pauses) setPause(h, true);
            setPause(h, false);
            hear(1);
            EXPECT(getPause(h), "%s, ring %u: no wait for data", kNames[kind],
                   ring);
            deliver(kind, hash, 3);
            hear(2);
            EXPECT(!getPause(h), "%s, ring %u, %s: the pause still came",
                   kNames[kind], ring,
                   pauses ? "paused and resumed" : "resumed");
        });
}

}  // namespace

int main(int argc, char **argv) {
    struct Scenario {
        const char *name;
        void (*run)(unsigned int ring);
    };
    const Scenario scenarios[] = {{"holds", holds},
                                  {"waits", waits},
                                  {"due-waiting", dueWhileWaiting},
                                  {"cancelled", cancelled}};
    int ran = 0;
    for (const Scenario &scenario : scenarios) {
        if (argc > 1 && std::strcmp(argv[1], scenario.name) != 0) continue;
        std::printf("%s\n", scenario.name);
        for (unsigned int ring : kRings) scenario.run(ring);
        ++ran;
    }
    if (ran == 0) {
        std::printf("no scenario named %s\n", argv[1]);
        return 1;
    }
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
