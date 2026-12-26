// The threads that share a BufferStream:
//
//   * a feeder delivering data (addAudioDataStream()), under mDeliveryMutex;
//   * the stream's background decode thread, which decodes what a compressed
//     stream still holds once its data has ended (setDataIsEnded()) and then
//     checks the buffering: it unpauses the voices that can play again;
//   * the mixer (getAudio(), with SoLoud's audio mutex held), which pauses a
//     voice that has run out of data and reports it;
//   * control threads that play, stop, reset and read the stream.
//
// Scenarios (run one by naming it):
//
//   decode-reset  The decode thread parks right before a buffering check that
//                 will unpause a voice, and the stream is reset meanwhile: the
//                 reset holds sounds_mutex while it stops the thread and waits
//                 for it. Released, the thread must stop instead of waiting
//                 for that mutex, so the reset finishes.
//   group-unpause A voice paused by the user and unpaused through a voice
//                 group runs dry, and the mixer pauses it for buffering. The
//                 next delivery must resume it; a pause by the user while it
//                 buffers must still hold it.
//   advance-check A voice is just short of the end of the data delivered so
//                 far, and a delivery adds less than the stream needs ahead.
//                 While its buffering check reads the voice's position, a
//                 mix block (parked in a pull stream's voice) carries the
//                 voice past that end. The check must read the position the
//                 block leaves, and pause the voice to buffer.
//   stress        For 1.5 s each: a PRESERVED stream of raw PCM is fed in
//                 short bursts, so its voice keeps running dry and the mixer
//                 pauses it, while another thread plays and stops more voices
//                 of it and another reads its length and size; a RELEASED one
//                 is fed while it plays and its length and consumed time are
//                 read; and an MP3 stream is fed while a voice of it already
//                 mixes, so its first decode sets the format the mixer reads.
//                 Every buffering event must name a voice of the stream, and
//                 under ThreadSanitizer nothing may race.
//   stuck-decoder Once the input has ended, the decoder keeps reporting data
//                 that it never yields, or fails. The voice must still end
//                 after the audio decoded before.
//   play-during-delivery
//                 A delivery that brings the stream all the audio it needs
//                 ahead parks after its buffering check, which found no
//                 voice, and before it counts that audio in the stream's
//                 length; a play() is made meanwhile. Once the delivery has
//                 returned, the new voice must be playing, not paused to
//                 buffer with nothing left to wake it.
//   repeat-during-decode
//                 A repeating voice starts while the decode thread, parked,
//                 still has most of the sound to decode. Once it has decoded
//                 it, a pass must play the whole sound, also the last one of a
//                 voice that was told to stop repeating meanwhile.
//   released-drain
//                 The input ends with more in the decoder than a RELEASED
//                 buffer has room for. The decode thread must wait for the
//                 room the voice makes, and the voice play all of it.
//   late-format   The decoder gives its first audio to the decode thread, once
//                 the input has ended. The stream must take its format.
//
// A scenario that deadlocks cannot be cleaned up after: the run then prints
// its counts and exits with failure.
//
// The streams are driven through the exports Dart uses, on a real engine (the
// null backend). Barriers (device_lifecycle_test_hooks.h) park the threads at
// the points that matter.
//
//   ./test/common/buffer_stream_race_test.sh [--asan|--tsan] [scenario]
#include "audiobuffer/audiobuffer.h"
#include "audiobuffer/stream_decoder.h"
#include "bindings.h"
#include "device_lifecycle_test_hooks.h"
#include "enums.h"
#include "player.h"

#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

// The plugin's global player, from bindings.cpp.
extern "C" std::unique_ptr<Player> &player;

namespace {
using soloud_test::DeviceBarrier;

constexpr int64_t kEngineId = 4022;
constexpr unsigned int kSampleRate = 44100;
constexpr unsigned int kChannels = 2;
// setBufferStream() takes these as plain ints.
constexpr int kPreserved = 0;
constexpr int kReleased = 1;
constexpr int kPcmF32 = 0;
constexpr int kAuto = 4;

int gAssertions = 0;
int gFailures = 0;
#define EXPECT(cond, ...)                                                      \
    do {                                                                       \
        ++gAssertions;                                                         \
        if (!(cond)) {                                                         \
            ++gFailures;                                                       \
            std::printf("  FAIL: ");                                           \
            std::printf(__VA_ARGS__);                                          \
            std::printf("\n");                                                 \
        }                                                                      \
    } while (0)

struct BufferingEvent {
    bool isBuffering;
    unsigned int handle;
};
std::mutex gBufferingMutex;
std::vector<BufferingEvent> gBuffering;

void onBuffering(bool isBuffering, unsigned int handle, double time) {
    (void)time;
    std::lock_guard<std::mutex> lock(gBufferingMutex);
    gBuffering.push_back({isBuffering, handle});
}

void clearBufferingEvents() {
    std::lock_guard<std::mutex> lock(gBufferingMutex);
    gBuffering.clear();
}

std::atomic<unsigned int> gLastEnded{0};
void onVoiceEnded(unsigned int h, double) { gLastEnded.store(h); }
void onFileLoaded(enum PlayerErrors *e, char *n, unsigned int *h,
                  uint64_t *t) {
    (void)e; (void)n; (void)h; (void)t;
}
void onStateChanged(enum PlayerStateEvents *s) { std::free(s); }
void onMoreData(uint64_t offset) { (void)offset; }

std::vector<unsigned char> readFile(const char *path, size_t limit) {
    std::ifstream in(path, std::ios::binary);
    std::vector<unsigned char> data((std::istreambuf_iterator<char>(in)),
                                    std::istreambuf_iterator<char>());
    if (data.size() > limit) data.resize(limit);
    return data;
}

/// Runs [fn] on its own thread and waits up to [ms] for it to return. A
/// thread that does not return is left running: the caller then reports a
/// deadlock and ends the run.
bool returnsWithin(int ms, std::function<void()> fn) {
    auto done = std::make_shared<std::atomic<bool>>(false);
    std::thread([fn, done] {
        fn();
        done->store(true);
    }).detach();
    for (int i = 0; i < ms / 5 && !done->load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return done->load();
}

bool barrierReached(DeviceBarrier barrier, int ms) {
    return returnsWithin(ms, [barrier] { soloud_test::waitBarrierReached(barrier); });
}

[[noreturn]] void deadlocked(const char *what) {
    EXPECT(false, "%s", what);
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    std::fflush(stdout);
    _exit(1);
}

unsigned int playVoice(unsigned int hash) {
    unsigned int voice = 0;
    const PlayerErrors err = play(hash, 0, 0.05f, 0.0f, false, false, 0.0, 0.0,
                                  -1, -1, 1.0f, &voice);
    return err == PlayerErrors::noError ? voice : 0;
}

size_t bufferingStarts(unsigned int voice) {
    std::lock_guard<std::mutex> lock(gBufferingMutex);
    return std::count_if(gBuffering.begin(), gBuffering.end(),
                         [voice](const BufferingEvent &e) {
                             return e.isBuffering && e.handle == voice;
                         });
}

/// Waits up to [ms] for the mixer to pause [voice] for buffering more than
/// [before] times.
bool ranDry(unsigned int voice, size_t before, int ms) {
    for (int i = 0; i < ms / 10 && bufferingStarts(voice) <= before; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return bufferingStarts(voice) > before;
}

void deliverSeconds(unsigned int hash, double seconds) {
    const std::vector<float> pcm(
        static_cast<size_t>(seconds * kSampleRate) * kChannels, 0.01f);
    const PlayerErrors err = addAudioDataStream(
        hash, reinterpret_cast<const unsigned char *>(pcm.data()),
        static_cast<unsigned int>(pcm.size() * sizeof(float)));
    EXPECT(err == PlayerErrors::noError, "addAudioDataStream: %d", (int)err);
}

/// A full stream is ended automatically, even below the buffering threshold.
void fullWhileBuffering() {
    unsigned int hash = 0;
    const unsigned int capacity = kSampleRate * kChannels * sizeof(float) / 2;
    EXPECT(setBufferStream(&hash, capacity, kPreserved, 1.0, kSampleRate,
                           kChannels, kPcmF32, onBuffering, nullptr) == noError,
           "stream setup");
    const auto waiting = playVoice(hash);
    const auto paused = playVoice(hash);
    EXPECT(waiting && paused && getPause(waiting) && getPause(paused),
           "both voices should start buffering");
    EXPECT(setPause(paused, true) == noError, "user pause");
    const std::vector<float> pcm(kSampleRate * kChannels, 0.01f);
    EXPECT(addAudioDataStream(hash, reinterpret_cast<const unsigned char *>(pcm.data()),
                              pcm.size() * sizeof(float)) == pcmBufferFull,
           "oversized delivery should end the stream");
    EXPECT(getIsValidVoiceHandle(waiting) && !getPause(waiting),
           "an ended stream should play its remaining half second");
    EXPECT(getPause(paused), "a user pause should still hold");
    disposeSound(hash);
}

/// A user pause on a group must survive the next delivery to every member.
void groupPause() {
    unsigned int push = 0, pull = 0;
    EXPECT(setBufferStream(&push, 4u << 20, kPreserved, 0.5, kSampleRate,
                           kChannels, kPcmF32, onBuffering, nullptr) == noError,
           "push setup");
    EXPECT(setPullBufferStream(&pull, 2u << 20, 0.5, kSampleRate, kChannels,
                               kPcmF32, 16u << 20, onBuffering, nullptr,
                               onMoreData, nullptr) == noError, "pull setup");
    const std::vector<float> pcm(kSampleRate * kChannels, 0.01f);
    auto deliver = [&] {
        deliverSeconds(push, 1);
        EXPECT(addPullBufferDataStream(pull, reinterpret_cast<const unsigned char *>(pcm.data()),
                                       pcm.size() * sizeof(float), 0) == noError, "pull delivery");
    };
    deliver();
    const auto a = playVoice(push);
    const auto b = playVoice(pull);
    const auto group = createVoiceGroup();
    addVoiceToGroup(group, a);
    addVoiceToGroup(group, b);
    EXPECT(a && b && group && !getPause(a) && !getPause(b), "members should start playing");
    EXPECT(setPause(group, true) == noError && getPause(a) && getPause(b), "group pause");
    deliver();
    EXPECT(getPause(a), "delivery undid the group's pause of a buffer stream");
    EXPECT(getPause(b), "delivery undid the group's pause of a pull stream");
    setPause(group, false);
    EXPECT(!getPause(a) && !getPause(b), "group resume");
    destroyVoiceGroup(group);
    disposeSound(push);
    disposeSound(pull);
}

/// A voice resumed via its group should resume after a buffering pause too.
void groupUnpause() {
    std::printf("group-unpause: a voice unpaused through its group runs dry\n");
    clearBufferingEvents();
    unsigned int hash = 0;
    PlayerErrors err = setBufferStream(&hash, 64u << 20, kPreserved,
                                       /*bufferingTimeNeeds*/ 0.5, kSampleRate,
                                       kChannels, kPcmF32, onBuffering, nullptr);
    EXPECT(err == PlayerErrors::noError, "setBufferStream: %d", (int)err);
    deliverSeconds(hash, 1.0);
    const unsigned int voice = playVoice(hash);
    EXPECT(voice != 0, "the stream should play");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    setPause(voice, true);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const unsigned int group = createVoiceGroup();
    addVoiceToGroup(group, voice);
    setPause(group, false);
    EXPECT(getPause(voice) == 0, "the group should unpause the voice");

    EXPECT(ranDry(voice, 0, 3000), "the voice should run dry");
    deliverSeconds(hash, 0.6);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT(getPause(voice) == 0,
           "the delivery should resume the voice the mixer paused");
    EXPECT(getPosition(voice) > 1.05, "the voice should play on, at %.2f",
           getPosition(voice));

    // Paused by the user while it buffers: the user's pause holds.
    EXPECT(ranDry(voice, 1, 3000), "the voice should run dry again");
    setPause(voice, true);
    deliverSeconds(hash, 1.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT(getPause(voice) != 0,
           "a delivery should not resume a voice the user paused");
    setPause(voice, false);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    EXPECT(getPause(voice) == 0, "the user should resume the voice");

    destroyVoiceGroup(group);
    stop(voice);
    disposeSound(hash);
}

/// A delivery's buffering check pauses a voice that has reached the end of
/// the data delivered before, when what it adds is less than the stream
/// needs ahead. Here the voice is 0.5 ms short of that end, and a mix block
/// carries it past while the check reads its position: the mixer parks in
/// that block in a pull stream's voice (pullSamplesRead), with the audio
/// mutex held, and not the buffer mutex the delivery takes. The check must
/// read the position the block leaves, which waits for the block, and pause
/// the voice; read from before the block, the voice seems short of the end,
/// and plays on into the little it has.
void advanceDuringCheck() {
    std::printf("advance-check: a mix block carries the voice past the end of "
                "its data while a delivery's check reads its position\n");
    clearBufferingEvents();
    unsigned int hash = 0;
    PlayerErrors err = setBufferStream(&hash, 64u << 20, kPreserved,
                                       /*bufferingTimeNeeds*/ 2.0, kSampleRate,
                                       kChannels, kPcmF32, onBuffering, nullptr);
    EXPECT(err == PlayerErrors::noError, "setBufferStream: %d", (int)err);
    deliverSeconds(hash, 3.0);
    const unsigned int voice = playVoice(hash);
    EXPECT(voice != 0 && getPause(voice) == 0, "the stream should play");

    // The voice that parks the mixer: a pull stream with 2 s of raw floats.
    unsigned int pullHash = 0;
    err = setPullBufferStream(&pullHash, 1u << 20, 0.5, kSampleRate, kChannels,
                              kPcmF32, uint64_t(kSampleRate) * kChannels *
                                           sizeof(float) * 60,
                              nullptr, nullptr, onMoreData, nullptr);
    EXPECT(err == PlayerErrors::noError, "setPullBufferStream: %d", (int)err);
    const std::vector<float> pcm(size_t(kSampleRate) * kChannels * 2, 0.01f);
    err = addPullBufferDataStream(
        pullHash, reinterpret_cast<const unsigned char *>(pcm.data()),
        static_cast<unsigned int>(pcm.size() * sizeof(float)), 0);
    EXPECT(err == PlayerErrors::noError, "addPullBufferDataStream: %d",
           (int)err);
    const unsigned int pullVoice = playVoice(pullHash);
    EXPECT(pullVoice != 0, "the pull stream should play");

    // No block runs until the device starts again.
    EXPECT(stopAudioDevice(1) == PlayerErrors::noError, "device stop");
    const double end = 3.0;
    EXPECT(seek(voice, static_cast<float>(end - 0.0005)) ==
               PlayerErrors::noError,
           "seek");
    const double before = getPosition(voice);
    EXPECT(before < end && before > end - 0.01,
           "the voice should be just short of %.1f s, it is at %.4f s", end,
           before);

    // The delivery's check takes the voice's buffering pause and parks
    // before it reads the position.
    soloud_test::armBarrier(DeviceBarrier::bufferCheckReadingPosition);
    const std::vector<float> more(size_t(kSampleRate * 1.5) * kChannels, 0.01f);
    std::atomic<int> delivered{-1};
    std::thread delivery([hash, &more, &delivered] {
        delivered.store(static_cast<int>(addAudioDataStream(
            hash, reinterpret_cast<const unsigned char *>(more.data()),
            static_cast<unsigned int>(more.size() * sizeof(float)))));
    });
    if (!barrierReached(DeviceBarrier::bufferCheckReadingPosition, 3000))
        deadlocked("the delivery did not reach its buffering check");
    // The next block parks in the pull stream's voice.
    soloud_test::armBarrier(DeviceBarrier::pullSamplesRead);
    EXPECT(startAudioDevice() == PlayerErrors::noError, "device start");
    if (!barrierReached(DeviceBarrier::pullSamplesRead, 3000))
        deadlocked("the mixer did not mix the pull stream's voice");

    // The check reads the position while the block is parked. Read without
    // the audio mutex, it is the one from before the block, and the check
    // gets past it at once; read under the mutex, it waits for the block.
    // The block is released once the check is past the read, or after a
    // second, which leaves a read of the first kind ample time.
    soloud_test::armBarrier(DeviceBarrier::bufferCheckPositionRead);
    soloud_test::releaseBarrier(DeviceBarrier::bufferCheckReadingPosition);
    barrierReached(DeviceBarrier::bufferCheckPositionRead, 1000);
    soloud_test::releaseBarrier(DeviceBarrier::pullSamplesRead);
    if (!barrierReached(DeviceBarrier::bufferCheckPositionRead, 3000))
        deadlocked("the check did not read the position after the block");
    soloud_test::releaseBarrier(DeviceBarrier::bufferCheckPositionRead);
    delivery.join();
    EXPECT(delivered.load() == static_cast<int>(PlayerErrors::noError),
           "addAudioDataStream: %d", delivered.load());

    // The voice has 1.5 s to play before it would run dry by itself.
    EXPECT(getPause(voice) != 0,
           "the check should pause the voice to buffer, past the end at "
           "%.4f s with less than 2 s ahead; it plays on",
           getPosition(voice));
    EXPECT(bufferingStarts(voice) == 1,
           "the check should report the buffering once, %zu reports",
           bufferingStarts(voice));
    stop(voice);
    stop(pullVoice);
    disposeSound(hash);
    disposeSound(pullHash);
}

/// The final MP3 delivery decodes more than one chunk. Its last samples
/// are already buffered while the decode thread finishes its bookkeeping.
void playThroughFinalDecode() {
    const auto mp3 = readFile("example/assets/audio/explosion.mp3", 4096);
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 10u << 20, kPreserved, 10, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "stream setup");
    EXPECT(addAudioDataStream(hash, mp3.data(), mp3.size()) == noError,
           "MP3 delivery");
    const auto voice = playVoice(hash);
    EXPECT(voice && getPause(voice), "voice should wait for decoded audio");
    gLastEnded.store(0);
    const auto barrier = DeviceBarrier::bufferStreamBackgroundDecoded;
    soloud_test::armBarrier(barrier);
    EXPECT(setDataIsEnded(hash) == noError, "ending the input");
    if (!barrierReached(barrier, 3000)) deadlocked("no background chunk");
    const auto initialLength = getLength(hash);
    // About 186 ms in the initial chunk and 288 ms in the whole file.
    // The voice must not stop as soon as it reaches the initial count.
    for (int i = 0; i < 200 && gLastEnded.load() != voice &&
                        getPosition(voice) < 0.24; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT(getPosition(voice) >= 0.24, "lost the end of the MP3 at %.4f s",
           initialLength);
    soloud_test::releaseBarrier(barrier);
    for (int i = 0; i < 400 && gLastEnded.load() != voice; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT(getLength(hash) > 0.27 && gLastEnded.load() == voice,
           "the complete stream should play and end");
    disposeSound(hash);
}

/// Decodes any input to 0.1 s of PCM. Once the input has ended it reports
/// pending data forever and yields none, as a platform codec that stops
/// answering would, and returns [mError] from then on.
class StuckDecoder final : public IDecoderWrapper {
public:
    explicit StuckDecoder(DecoderError error) : mError(error) {}
    bool initializeDecoder(int, int) override { return true; }
    std::pair<std::vector<float>, DecoderError>
    decode(std::vector<unsigned char> &buffer, int *sampleRate, int *channels,
           size_t) override {
        ++passes;
        *sampleRate = static_cast<int>(kSampleRate);
        *channels = static_cast<int>(kChannels);
        if (buffer.empty())
            return {{}, mEnded ? mError : DecoderError::NoError};
        buffer.clear();
        return {std::vector<float>(kSampleRate / 10 * kChannels, 0.01f),
                DecoderError::NoError};
    }
    void setDataEnded() override { mEnded = true; }
    bool hasPendingData() const override { return mEnded; }

    std::atomic<int> passes{0};

private:
    const DecoderError mError;
    bool mEnded = false;
};

/// The input ends, and the decoder never yields its pending data, or
/// fails. The voice must end once it has played what was decoded, with the
/// decoder asked at most [maxPasses] times: a decoder without output is given
/// up on after 500 empty passes of 2 ms, one that fails at once. Counted in
/// passes, not in time: on a loaded runner a 2 ms wait can take ten times as
/// long, and 500 of them several seconds.
void stuckDecoderEnds(DecoderError error, const char *what, int maxPasses) {
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 1u << 20, kPreserved, 0.05, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "stream setup");
    ActiveSound *sound = player->findByHash(hash);
    if (sound == nullptr) {
        EXPECT(false, "no stream to give the decoder to");
        return;
    }
    auto decoder = std::make_unique<StuckDecoder>(error);
    StuckDecoder *stuck = decoder.get();
    static_cast<SoLoud::BufferStream *>(sound->sound.get())
        ->streamDecoder->useWrapperForTest(std::move(decoder));
    const std::vector<unsigned char> bytes(8192, 0x55);
    EXPECT(addAudioDataStream(hash, bytes.data(), bytes.size()) == noError,
           "%s: delivery", what);
    gLastEnded.store(0);
    const auto voice = playVoice(hash);
    EXPECT(voice != 0, "%s: play", what);
    const auto start = std::chrono::steady_clock::now();
    EXPECT(setDataIsEnded(hash) == noError, "%s: ending the input", what);
    // Only against a hang: the passes tell whether the drain gave up.
    const auto deadline = start + std::chrono::seconds(30);
    while (gLastEnded.load() != voice &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    const int passes = stuck->passes.load();
    std::printf("  %s: the voice ended %lld ms after the input (%d decode "
                "passes)\n",
                what, static_cast<long long>(ms), passes);
    EXPECT(gLastEnded.load() == voice,
           "%s: the voice did not end within 30 s (%d decode passes)", what,
           passes);
    EXPECT(passes <= maxPasses,
           "%s: the decoder was asked %d times, at most %d expected", what,
           passes, maxPasses);
    disposeSound(hash);
}

void stuckDecoder() {
    // The delivery's passes, then the drain's 500 empty ones.
    stuckDecoderEnds(DecoderError::NoError, "decoder without output", 510);
    // The delivery's passes, then the drain's first, which fails: a drain
    // that went on after the error would make 500 more.
    stuckDecoderEnds(DecoderError::CodecError, "failing decoder", 10);
}

/// Decodes any input to 0.1 s of PCM. Once the input has ended it has
/// [pending] more passes of 0.1 s each to give.
class PlentifulDecoder final : public IDecoderWrapper {
public:
    explicit PlentifulDecoder(int pending) : mPending(pending) {}
    bool initializeDecoder(int, int) override { return true; }
    std::pair<std::vector<float>, DecoderError>
    decode(std::vector<unsigned char> &buffer, int *sampleRate, int *channels,
           size_t) override {
        ++passes;
        *sampleRate = static_cast<int>(kSampleRate);
        *channels = static_cast<int>(kChannels);
        if (buffer.empty()) {
            if (mPending.load() == 0)
                return {{}, DecoderError::NoError};
            --mPending;
        }
        buffer.clear();
        return {std::vector<float>(kSampleRate / 10 * kChannels, 0.01f),
                DecoderError::NoError};
    }
    void setDataEnded() override { mEnded = true; }
    bool hasPendingData() const override { return mEnded && mPending.load() > 0; }

    std::atomic<int> passes{0};

private:
    std::atomic<int> mPending;
    std::atomic<bool> mEnded{false};
};

/// The input ends with far more pending in the decoder than a preserved
/// buffer has room for. A preserved buffer frees no room as it plays: once
/// it is full, what the drain decodes is dropped, and it must end there
/// rather than hold the voice until the decoder runs dry (20 s of audio
/// here, 200 passes of 20 ms). The voice must end once it has played the
/// 0.3 s the buffer holds, with the decoder asked a few times, not 200
/// (counted in passes, as in stuckDecoderEnds()).
void fullPreservedDrain() {
    std::printf("full-drain: the input ends with more pending than a "
                "preserved buffer holds\n");
    unsigned int hash = 0;
    const unsigned int capacity = kSampleRate * kChannels * sizeof(float) * 3 / 10;
    EXPECT(setBufferStream(&hash, capacity, kPreserved, 0.05, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "stream setup");
    ActiveSound *sound = player->findByHash(hash);
    if (sound == nullptr) {
        EXPECT(false, "no stream to give the decoder to");
        return;
    }
    auto decoder = std::make_unique<PlentifulDecoder>(200);
    PlentifulDecoder *plentiful = decoder.get();
    static_cast<SoLoud::BufferStream *>(sound->sound.get())
        ->streamDecoder->useWrapperForTest(std::move(decoder));
    const std::vector<unsigned char> bytes(8192, 0x55);
    EXPECT(addAudioDataStream(hash, bytes.data(), bytes.size()) == noError,
           "delivery");
    gLastEnded.store(0);
    const auto voice = playVoice(hash);
    EXPECT(voice != 0, "play");
    const auto start = std::chrono::steady_clock::now();
    EXPECT(setDataIsEnded(hash) == noError, "ending the input");
    // Only against a hang: the passes tell whether the drain ended.
    const auto deadline = start + std::chrono::seconds(30);
    while (gLastEnded.load() != voice &&
           std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - start)
                        .count();
    const int passes = plentiful->passes.load();
    std::printf("  the voice ended %lld ms after the input (%d decode passes)\n",
                static_cast<long long>(ms), passes);
    EXPECT(gLastEnded.load() == voice,
           "the voice did not end within 30 s (%d decode passes)", passes);
    EXPECT(passes <= 20,
           "the drain should end once the buffer is full, the decoder was "
           "asked %d times", passes);
    disposeSound(hash);
}

/// The input ends with more pending in the decoder than a released buffer has
/// room for. It frees room as it plays, so the drain waits for it: what it
/// has decoded and has no room for yet must play too, with nothing skipped.
void fullReleasedDrain() {
    std::printf("released-drain: the input ends with more pending than a "
                "released buffer holds\n");
    unsigned int hash = 0;
    // Two and a half of the decoder's blocks of 0.1 s.
    const unsigned int capacity = kSampleRate * kChannels * sizeof(float) / 4;
    EXPECT(setBufferStream(&hash, capacity, kReleased, 0.05, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "stream setup");
    ActiveSound *sound = player->findByHash(hash);
    if (sound == nullptr) {
        EXPECT(false, "no stream to give the decoder to");
        return;
    }
    static_cast<SoLoud::BufferStream *>(sound->sound.get())
        ->streamDecoder->useWrapperForTest(std::make_unique<PlentifulDecoder>(9));
    const std::vector<unsigned char> bytes(8192, 0x55);
    EXPECT(addAudioDataStream(hash, bytes.data(), bytes.size()) == noError,
           "delivery");

    // The test is the only mixer (see repeatDuringDecode()).
    SoLoud::Soloud &soloud = player->soloud;
    soloud.mEngineReady.store(0);
    const auto voice = playVoice(hash);
    EXPECT(voice != 0, "play");
    EXPECT(stopAudioDevice(1) == noError, "device stop");
    EXPECT(setDataIsEnded(hash) == noError, "ending the input");

    // At the pace of a device: the drain looks for room every 20 ms.
    constexpr unsigned int kBlock = 512;
    std::vector<float> out(kBlock * kChannels);
    unsigned int heard = 0;
    for (int i = 0; i < 400 && getIsValidVoiceHandle(voice); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(11));
        soloud.mix(out.data(), kBlock);
        for (unsigned int j = 0; j < kBlock; ++j)
            if (std::fabs(out[j * kChannels]) > 1e-5f) ++heard;
    }
    EXPECT(!getIsValidVoiceHandle(voice), "the voice should have ended");
    EXPECT(std::fabs(static_cast<double>(heard) / kSampleRate - 1.0) < 0.02,
           "1 s of audio was decoded, %.3f s of it played",
           static_cast<double>(heard) / kSampleRate);
    disposeSound(hash);
    soloud.mEngineReady.store(1);
}

/// Gives its audio, 0.5 s of it, only once the input has ended and it has been
/// asked three times, as a platform codec that has just started. The audio is
/// at half the rate the stream is set up with.
class LateDecoder final : public IDecoderWrapper {
public:
    static constexpr unsigned int kRate = kSampleRate / 2;
    bool initializeDecoder(int, int) override { return true; }
    std::pair<std::vector<float>, DecoderError>
    decode(std::vector<unsigned char> &buffer, int *sampleRate, int *channels,
           size_t) override {
        buffer.clear();
        if (!hasPendingData() || ++mAsked < 3)
            return {{}, DecoderError::NoError};
        mGiven = true;
        *sampleRate = static_cast<int>(kRate);
        *channels = static_cast<int>(kChannels);
        return {std::vector<float>(kRate / 2 * kChannels, 0.01f),
                DecoderError::NoError};
    }
    void setDataEnded() override { mEnded = true; }
    bool hasPendingData() const override { return mEnded && !mGiven; }

private:
    int mAsked = 0;
    std::atomic<bool> mGiven{false};
    std::atomic<bool> mEnded{false};
};

/// The first audio of the stream comes from the decode thread, after the
/// input has ended: the stream takes its format from it all the same, and so
/// does the voice that waits for it.
void lateFormat() {
    std::printf("late-format: the decoder answers only once the input has "
                "ended\n");
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 1u << 20, kPreserved, 0.05, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "stream setup");
    ActiveSound *sound = player->findByHash(hash);
    if (sound == nullptr) {
        EXPECT(false, "no stream to give the decoder to");
        return;
    }
    static_cast<SoLoud::BufferStream *>(sound->sound.get())
        ->streamDecoder->useWrapperForTest(std::make_unique<LateDecoder>());
    const std::vector<unsigned char> bytes(8192, 0x55);
    EXPECT(addAudioDataStream(hash, bytes.data(), bytes.size()) == noError,
           "delivery");
    gLastEnded.store(0);
    const auto voice = playVoice(hash);
    EXPECT(voice != 0, "play");
    EXPECT(setDataIsEnded(hash) == noError, "ending the input");
    double position = 0;
    for (int i = 0; i < 1000 && gLastEnded.load() != voice; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        position = std::max(position, getPosition(voice));
    }
    EXPECT(gLastEnded.load() == voice, "the voice should have ended");
    EXPECT(std::fabs(getLength(hash) - 0.5) < 0.001,
           "the sound lasts 0.5 s, not %.3f s", getLength(hash));
    EXPECT(position > 0.4 && position < 0.51,
           "the voice should play 0.5 s, it was at %.3f s at last", position);
    disposeSound(hash);
}

/// The decode thread parks right before a buffering check that will unpause
/// a voice, while a reset of the stream holds sounds_mutex and waits for the
/// thread to stop. The check pauses and unpauses voices through the Player,
/// which takes sounds_mutex: had the thread gone on to wait for it, neither
/// could finish.
void decodeThreadAgainstReset() {
    std::printf("decode-reset: the decode thread's buffering check while a "
                "reset waits for it\n");
    // Its first 4 KiB decode to 25438 samples (44.1 kHz stereo): more than
    // the 16384 setDataIsEnded() decodes itself, so the decode thread gets
    // the rest.
    const std::vector<unsigned char> mp3 =
        readFile("example/assets/audio/explosion.mp3", 4096);
    EXPECT(mp3.size() == 4096, "the MP3 asset should be readable from the "
                               "repository root (read %zu bytes)", mp3.size());
    if (mp3.size() != 4096) return;

    unsigned int hash = 0;
    PlayerErrors err = setBufferStream(&hash, 10 * 1024 * 1024, kPreserved,
                                       /*bufferingTimeNeeds*/ 10.0, kSampleRate,
                                       kChannels, kAuto, onBuffering, nullptr);
    EXPECT(err == PlayerErrors::noError, "setBufferStream: %d", (int)err);
    // Kept undecoded: the stream decodes once it holds more than 4 KiB.
    err = addAudioDataStream(hash, mp3.data(),
                             static_cast<unsigned int>(mp3.size()));
    EXPECT(err == PlayerErrors::noError, "addAudioDataStream: %d", (int)err);
    const unsigned int voice = playVoice(hash);
    EXPECT(voice != 0, "the stream should play");
    EXPECT(getPause(voice) != 0,
           "with nothing decoded, buffering should pause the voice");
    // Slow, so the first chunk outlasts the scenario once the voice plays.
    setRelativePlaySpeed(voice, 0.05f);

    soloud_test::armBarrier(DeviceBarrier::bufferStreamBackgroundDecoded);
    err = setDataIsEnded(hash);
    EXPECT(err == PlayerErrors::noError, "setDataIsEnded: %d", (int)err);
    if (!barrierReached(DeviceBarrier::bufferStreamBackgroundDecoded, 3000))
        deadlocked("the stream's decode thread never decoded a chunk; the "
                   "scenario needs it to");

    // setDataIsEnded() unpaused the voice. Pause it as the buffering does, so
    // the decode thread's check will unpause it again.
    player->setPause(voice, true, false);
    EXPECT(getPause(voice) != 0, "the voice should be paused");

    // The reset holds sounds_mutex while it stops and joins the decode thread.
    auto reset = std::make_shared<std::atomic<bool>>(false);
    std::thread([hash, reset] {
        resetBufferStream(hash);
        reset->store(true);
    }).detach();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT(!reset->load(), "the reset should wait for the parked decode thread");

    soloud_test::releaseBarrier(DeviceBarrier::bufferStreamBackgroundDecoded);
    for (int i = 0; i < 400 && !reset->load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!reset->load())
        deadlocked("the reset never finished: the decode thread's buffering "
                   "check waits for the sounds_mutex that the reset holds "
                   "while it waits for the thread");
    EXPECT(getPause(voice) != 0,
           "the stopped decode thread should not have unpaused the voice");
    stop(voice);
    disposeSound(hash);
}

/// Whether every buffering event names one of [voices].
int strangers(const std::vector<unsigned int> &voices) {
    std::lock_guard<std::mutex> lock(gBufferingMutex);
    int count = 0;
    for (const BufferingEvent &e : gBuffering)
        if (std::find(voices.begin(), voices.end(), e.handle) == voices.end())
            ++count;
    return count;
}

int pausesReported() {
    std::lock_guard<std::mutex> lock(gBufferingMutex);
    int count = 0;
    for (const BufferingEvent &e : gBuffering) count += e.isBuffering;
    return count;
}

/// A PRESERVED stream of raw PCM fed 30 ms every 40 ms: its voice keeps
/// running dry and the mixer pauses it, while another thread plays and stops
/// more voices of it (adding to and removing from the sound's handle list)
/// and another reads its length and size.
void stressPreserved() {
    std::printf("stress: a PRESERVED stream's voices run dry while voices of "
                "it are played and stopped\n");
    unsigned int hash = 0;
    PlayerErrors err = setBufferStream(&hash, 32 * 1024 * 1024, kPreserved,
                                       /*bufferingTimeNeeds*/ 0.02, kSampleRate,
                                       kChannels, kPcmF32, onBuffering, nullptr);
    EXPECT(err == PlayerErrors::noError, "setBufferStream: %d", (int)err);
    const std::vector<float> burst(kSampleRate * kChannels * 30 / 1000, 0.001f);
    const auto feed = [&] {
        return addAudioDataStream(
            hash, reinterpret_cast<const unsigned char *>(burst.data()),
            static_cast<unsigned int>(burst.size() * sizeof(float)));
    };
    EXPECT(feed() == PlayerErrors::noError, "the first delivery");
    std::mutex playedMutex;
    std::vector<unsigned int> played;
    const unsigned int first = playVoice(hash);
    EXPECT(first != 0, "the stream should play");
    played.push_back(first);
    clearBufferingEvents();

    std::atomic<bool> running{true};
    std::atomic<int> feedErrors{0};
    std::thread feeder([&] {
        while (running.load()) {
            if (feed() != PlayerErrors::noError) ++feedErrors;
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
    });
    std::thread player([&] {
        while (running.load()) {
            const unsigned int voice = playVoice(hash);
            if (voice != 0) {
                {
                    std::lock_guard<std::mutex> lock(playedMutex);
                    played.push_back(voice);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                stop(voice);
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    });
    std::thread reader([&] {
        while (running.load()) {
            unsigned int size = 0;
            (void)getLength(hash);
            (void)getBufferSize(hash, &size);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    running.store(false);
    feeder.join();
    player.join();
    reader.join();

    EXPECT(feedErrors.load() == 0, "%d deliveries failed", feedErrors.load());
    EXPECT(pausesReported() > 0, "the voice should have been paused for "
                                 "buffering");
    {
        std::lock_guard<std::mutex> lock(playedMutex);
        const int unknown = strangers(played);
        EXPECT(unknown == 0, "%d buffering event(s) named a voice the stream "
                             "never played", unknown);
    }
    stop(first);
    disposeSound(hash);
}

/// A RELEASED stream of raw PCM fed 30 ms every 40 ms while its voice plays:
/// the mixer counts what it consumes as deliveries count what they add, and
/// another thread reads the length and the consumed time.
void stressReleased() {
    std::printf("stress: a RELEASED stream is fed, played and read at once\n");
    unsigned int hash = 0;
    PlayerErrors err = setBufferStream(&hash, 32 * 1024 * 1024, kReleased,
                                       /*bufferingTimeNeeds*/ 0.02, kSampleRate,
                                       kChannels, kPcmF32, onBuffering, nullptr);
    EXPECT(err == PlayerErrors::noError, "setBufferStream: %d", (int)err);
    const std::vector<float> burst(kSampleRate * kChannels * 30 / 1000, 0.001f);
    const auto feed = [&] {
        return addAudioDataStream(
            hash, reinterpret_cast<const unsigned char *>(burst.data()),
            static_cast<unsigned int>(burst.size() * sizeof(float)));
    };
    EXPECT(feed() == PlayerErrors::noError, "the first delivery");
    const unsigned int voice = playVoice(hash);
    EXPECT(voice != 0, "the stream should play");

    std::atomic<bool> running{true};
    std::atomic<int> feedErrors{0};
    std::thread feeder([&] {
        while (running.load()) {
            if (feed() != PlayerErrors::noError) ++feedErrors;
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
        }
    });
    std::thread reader([&] {
        while (running.load()) {
            float consumed = 0.0f;
            (void)getLength(hash);
            (void)getStreamTimeConsumed(hash, &consumed);
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    });
    // 1.5 s, in which the feeder delivers about 1.1 s of audio on an idle
    // machine. On a loaded one (a sanitizer build on a CI runner) the feeder
    // and the mixer get less done in that time: go on, within reason, until
    // the voice has consumed what the check below asks for.
    const auto started = std::chrono::steady_clock::now();
    const auto consumedSoFar = [&] {
        float seconds = 0.0f;
        (void)getStreamTimeConsumed(hash, &seconds);
        return seconds;
    };
    std::this_thread::sleep_for(std::chrono::milliseconds(1500));
    while (consumedSoFar() <= 0.5f &&
           std::chrono::steady_clock::now() - started < std::chrono::seconds(30))
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const double ran = std::chrono::duration<double>(
                           std::chrono::steady_clock::now() - started)
                           .count();
    running.store(false);
    feeder.join();
    reader.join();

    EXPECT(feedErrors.load() == 0, "%d deliveries failed", feedErrors.load());
    float consumed = 0.0f;
    EXPECT(getStreamTimeConsumed(hash, &consumed) == PlayerErrors::noError &&
               consumed > 0.5f,
           "the voice should have consumed most of what it was fed in %.1f s, "
           "consumed %.3f s",
           ran, consumed);
    stop(voice);
    disposeSound(hash);
}

/// An MP3 stream whose voice mixes before any data has arrived: its first
/// decode then sets the format the mixer reads.
void stressFirstDecode() {
    std::printf("stress: an MP3 stream's first decode while its voice mixes\n");
    const std::vector<unsigned char> mp3 =
        readFile("example/assets/audio/explosion.mp3", 256 * 1024);
    EXPECT(mp3.size() > 16 * 1024, "the MP3 asset should be readable from the "
                                   "repository root");
    unsigned int hash = 0;
    PlayerErrors err = setBufferStream(&hash, 32 * 1024 * 1024, kPreserved,
                                       /*bufferingTimeNeeds*/ 0.0, kSampleRate,
                                       kChannels, kAuto, onBuffering, nullptr);
    EXPECT(err == PlayerErrors::noError, "setBufferStream: %d", (int)err);
    const unsigned int voice = playVoice(hash);
    EXPECT(voice != 0, "the stream should play");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    for (size_t offset = 0; offset < mp3.size(); offset += 8192) {
        const size_t len = std::min<size_t>(8192, mp3.size() - offset);
        err = addAudioDataStream(hash, mp3.data() + offset,
                                 static_cast<unsigned int>(len));
        EXPECT(err == PlayerErrors::noError, "delivery at %zu: %d", offset,
               (int)err);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    EXPECT(getLength(hash) > 0.0, "the stream should hold decoded audio");
    stop(voice);
    disposeSound(hash);
}

/// The mixer's voice-ended callback removes the voice under sounds_mutex.
/// A feeder stalled decoding a different stream must not delay it.
void endDuringDecode() {
    const auto mp3 = readFile("example/assets/audio/explosion.mp3", 128 * 1024);
    unsigned int hash = 0, tone = 0;
    EXPECT(setBufferStream(&hash, 32u << 20, kPreserved, 0, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "setup for decode");
    EXPECT(loadWaveform(0, false, 1, 1, &tone) == noError, "load waveform");
    const auto voice = playVoice(tone);
    EXPECT(voice != 0, "waveform must play");
    const auto barrier = DeviceBarrier::bufferStreamDecoding;
    soloud_test::armBarrier(barrier);
    PlayerErrors result = noError;
    std::thread feeder([&] {
        result = addAudioDataStream(hash, mp3.data(), static_cast<unsigned int>(mp3.size()));
    });
    if (!barrierReached(barrier, 5000)) deadlocked("decode never reached");
    scheduleStop(voice, 0.05);
    for (int i = 0; i < 200 && gLastEnded.load() != voice; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    EXPECT(gLastEnded.load() == voice, "voice-ended callback waited for a stream decode");
    soloud_test::releaseBarrier(barrier);
    feeder.join();
    EXPECT(result == noError && getLength(hash) > 0, "MP3 should decode");
    disposeSound(tone);
    disposeSound(hash);
}

/// A play() made while a delivery is between its buffering check and the
/// count of what it added: it must not read the stream's length before the
/// count, and the new voice must not stay paused to buffer.
void playDuringDelivery() {
    std::printf("play-during-delivery: a play between a delivery's check and its count\n");
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 64u << 20, kPreserved, 0.5, kSampleRate,
                           kChannels, kPcmF32, onBuffering, nullptr) == noError,
           "stream setup");
    soloud_test::armBarrier(DeviceBarrier::bufferStreamChecked);
    std::thread delivery([hash] { deliverSeconds(hash, 1.0); });
    if (!barrierReached(DeviceBarrier::bufferStreamChecked, 5000))
        deadlocked("the delivery never reached its count");
    // The play is parked as it enters play(), then at its read of the
    // stream's length.
    soloud_test::armBarrier(DeviceBarrier::playerOperationPinned);
    soloud_test::armBarrier(DeviceBarrier::bufferCheckLengthRead);
    auto voice = std::make_shared<std::atomic<unsigned int>>(0);
    auto played = std::make_shared<std::atomic<bool>>(false);
    std::thread([hash, voice, played] {
        voice->store(playVoice(hash));
        played->store(true);
    }).detach();
    if (!barrierReached(DeviceBarrier::playerOperationPinned, 5000))
        deadlocked("the play never started");
    soloud_test::releaseBarrier(DeviceBarrier::playerOperationPinned);
    // From there it reads the length at once, unless it waits for the
    // delivery's count: sounds_mutex, which the delivery holds there.
    const bool readBeforeCount =
        barrierReached(DeviceBarrier::bufferCheckLengthRead, 1000);
    EXPECT(!readBeforeCount,
           "the play read the stream's length between the delivery's check "
           "and its count");
    // A play that read it goes on first: the count comes after its read.
    if (readBeforeCount)
        soloud_test::releaseBarrier(DeviceBarrier::bufferCheckLengthRead);
    soloud_test::releaseBarrier(DeviceBarrier::bufferStreamChecked);
    if (!readBeforeCount) {
        if (!barrierReached(DeviceBarrier::bufferCheckLengthRead, 5000))
            deadlocked("the play never read the length");
        soloud_test::releaseBarrier(DeviceBarrier::bufferCheckLengthRead);
    }
    delivery.join();
    for (int i = 0; i < 1000 && !played->load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    if (!played->load())
        deadlocked("the play never returned");
    const unsigned int v = voice->load();
    EXPECT(v != 0 && getIsValidVoiceHandle(v), "the play made no voice");
    EXPECT(!getPause(v), "the new voice is paused to buffer with a second of audio ahead");
    disposeSound(hash);
}

/// A voice with repeatEvery started right after setDataIsEnded(), with most
/// of the sound still in the decoder. Its passes must play the whole sound
/// once that is decoded, not what the buffer held when the voice started.
/// With [stops] the voice is told to stop repeating before that: it ends
/// with its first pass.
void repeatDuringDecode(bool stops) {
    std::printf("repeat-during-decode: a repeating voice started while the "
                "end of its sound is decoded%s\n",
                stops ? ", and told to stop repeating" : "");
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 64u << 20, kPreserved, 0, kSampleRate,
                           kChannels, kAuto, onBuffering, nullptr) == noError,
           "stream setup");
    ActiveSound *sound = player->findByHash(hash);
    if (sound == nullptr) {
        EXPECT(false, "no stream to give the decoder to");
        return;
    }
    // 0.1 s with the delivery, and 0.9 s once the input has ended.
    static_cast<SoLoud::BufferStream *>(sound->sound.get())
        ->streamDecoder->useWrapperForTest(std::make_unique<PlentifulDecoder>(9));
    const std::vector<unsigned char> bytes(8192, 0x55);
    EXPECT(addAudioDataStream(hash, bytes.data(), bytes.size()) == noError,
           "delivery");

    // The device mixes nothing while the engine is not marked ready (see
    // Soloud::mEngineReady), which mix() does not look at: from here the test
    // is the only mixer.
    SoLoud::Soloud &soloud = player->soloud;
    soloud.mEngineReady.store(0);
    constexpr unsigned int kBlock = 512;
    std::vector<float> out(kBlock * kChannels);
    unsigned int mixed = 0, last = 0;
    const auto mixBlock = [&] {
        soloud.mix(out.data(), kBlock);
        for (unsigned int i = 0; i < kBlock; ++i)
            if (std::fabs(out[i * kChannels]) > 1e-4f) last = mixed + i + 1;
        mixed += kBlock;
    };

    const auto barrier = DeviceBarrier::bufferStreamBackgroundDecoded;
    soloud_test::armBarrier(barrier);
    EXPECT(setDataIsEnded(hash) == noError, "ending the input");
    if (!barrierReached(barrier, 3000)) deadlocked("no background chunk");
    // The second pass starts after 10 s: the test hears the first one.
    unsigned int voice = 0;
    EXPECT(playRepeating(hash, false, 0.0, 0.0, 10.0, 0, 0.5f, 0.0f, 1.0f,
                         &voice) == noError && voice != 0,
           "a repeating play");
    EXPECT(stopAudioDevice(1) == noError, "device stop");
    mixBlock();
    if (stops) stopRepeating(voice);
    soloud_test::releaseBarrier(barrier);
    for (int i = 0; i < 1000 && getLength(hash) < 0.99; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    const double length = getLength(hash);
    EXPECT(length > 0.99, "the sound should last 1 s, it lasts %.3f s", length);

    while (mixed < 2 * kSampleRate) mixBlock();
    const double heard = static_cast<double>(last) / kSampleRate;
    EXPECT(std::fabs(heard - length) < 0.03,
           "a pass plays %.3f s of a sound of %.3f s", heard, length);
    EXPECT((getIsValidVoiceHandle(voice) == 0) == stops, "the voice %s",
           stops ? "should have ended" : "should still repeat");
    stop(voice);
    disposeSound(hash);
    soloud.mEngineReady.store(1);
}

/// Stops [voice] from this thread while a delivery is parked at
/// bufferingPauseTaken, holding the audio mutex: its end is queued, as the
/// mixer queues one, and is dispatched on the delivery's thread as it
/// releases the mutex. Then lets the delivery go on and waits for it.
void endAtPauseTake(std::thread &delivery, unsigned int voice) {
    if (!barrierReached(DeviceBarrier::bufferingPauseTaken, 5000))
        deadlocked("the delivery's check never took a buffering pause");
    SoLoud::Soloud &soloud = player->soloud;
    const int slot = soloud.getVoiceFromHandle_internal(voice);
    EXPECT(slot >= 0, "the voice is gone before the check");
    if (slot >= 0) soloud.stopVoice_internal(static_cast<unsigned int>(slot));
    soloud_test::releaseBarrier(DeviceBarrier::bufferingPauseTaken);
    delivery.join();
    EXPECT(!getIsValidVoiceHandle(voice), "the stopped voice still plays");
}

/// A voice that ends as a delivery's check takes its buffering pause: the
/// end is dispatched on the delivery's thread when the check releases the
/// audio mutex, and its removeHandle() takes the voice out of the sound's
/// list. The check must not go on through its index into that list. With
/// one voice and too little data, it would write past the end of the list
/// (a container overflow under ASan); with two, the second would go
/// unchecked, paused for want of the data that has come.
void endDuringCheck() {
    std::printf("end-in-check: a voice ends as a delivery's check takes its "
                "buffering pause\n");
    unsigned int hash = 0;
    EXPECT(setBufferStream(&hash, 64u << 20, kPreserved, 0.5, kSampleRate,
                           kChannels, kPcmF32, onBuffering, nullptr) == noError,
           "stream setup");
    const unsigned int alone = playVoice(hash);
    EXPECT(alone != 0 && getPause(alone), "the voice should wait for data");
    soloud_test::armBarrier(DeviceBarrier::bufferingPauseTaken);
    std::thread short_([hash] { deliverSeconds(hash, 0.1); });
    endAtPauseTake(short_, alone);

    const unsigned int ending = playVoice(hash);
    const unsigned int waiting = playVoice(hash);
    EXPECT(ending != 0 && waiting != 0 && getPause(ending) && getPause(waiting),
           "both voices should wait for data");
    soloud_test::armBarrier(DeviceBarrier::bufferingPauseTaken);
    std::thread enough([hash] { deliverSeconds(hash, 1.0); });
    endAtPauseTake(enough, ending);
    EXPECT(getIsValidVoiceHandle(waiting) && !getPause(waiting),
           "the other voice still waits, with a second of audio ahead");
    disposeSound(hash);
}

void stress() {
    stressPreserved();
    stressReleased();
    stressFirstDecode();
}
} // namespace

int main(int argc, char **argv) {
    const std::string only = argc > 1 ? argv[1] : "";
    const auto want = [&](const char *name) { return only.empty() || only == name; };

    setAudioDeviceIdleTimeout(600000);
    prepareEngineInit(kEngineId);
    if (initEngine(-1, kSampleRate, 2048, kChannels, 1, 0, 0) !=
        PlayerErrors::noError) {
        std::printf("engine did not start\n");
        return 2;
    }
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, kEngineId);

    if (want("decode-reset")) decodeThreadAgainstReset();
    if (want("decode-tail")) playThroughFinalDecode();
    if (want("group-unpause")) groupUnpause();
    if (want("group-pause")) groupPause();
    if (want("full")) fullWhileBuffering();
    if (want("advance-check")) advanceDuringCheck();
    if (want("end-during-decode")) endDuringDecode();
    if (want("stuck-decoder")) stuckDecoder();
    if (want("full-drain")) fullPreservedDrain();
    if (want("released-drain")) fullReleasedDrain();
    if (want("late-format")) lateFormat();
    if (want("play-during-delivery")) playDuringDelivery();
    if (want("repeat-during-decode"))
        for (bool stops : {false, true}) repeatDuringDecode(stops);
    if (want("end-in-check")) endDuringCheck();
    if (want("stress")) stress();

    dispose();
    std::printf("\n%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures ? 1 : 0;
}
