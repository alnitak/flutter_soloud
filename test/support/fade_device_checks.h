// The anti-click fades on the real audio output of a platform, end to end
// through the FFI entry points that Dart calls, with the device backend
// (AAudio or OpenSL on Android, CoreAudio on iOS and macOS) driving the mixer
// at its own period, on its own thread, built with the plugin's flags. The
// host tests in test/common check the same fades with the null backend or
// mixing by hand; this checks what the device really gets. The mixer output is
// read back through the mixer capture (startMixerCapture).
//
// The sounds hold a constant level (mono WAVs made in memory), so the left
// channel of the output is the gain of the voice: a cut shows as a step of
// the whole level, a fade as a ramp of small steps that lasts the fade.
//
//   - stop() without a fade is a step: the capture would see a click;
//   - playWithFadeIn ramps up over the fade;
//   - stopWithFade ramps down over the fade and then ends the voice;
//   - setPauseWithFade ramps down, and the unpause ramps back up;
//   - a seek with a fade (seekFadeOut, seek once the fade is over,
//     seekFadeIn, as Dart's seek(fade:) does) ramps down and back up;
//   - a global filter fades in and out, a crossfade with the unfiltered
//     sound, and its removal once the fade out is over changes nothing;
//   - a pull stream whose data runs out fades out, pauses to buffer
//     (onBuffering true) and holds its position; when data comes it resumes
//     (onBuffering false) and fades in.
//
// Every check runs with lowLatency on (the Dart default) and off, and with the
// render-ahead ring. Include this header from one translation unit built with
// the engine sources (test/support/engine_sources.sh) and call
// fadedevice::run() from main().

#ifndef SOLOUD_TEST_FADE_DEVICE_CHECKS_H
#define SOLOUD_TEST_FADE_DEVICE_CHECKS_H

#include "engine_ffi.h"

#include "audiobuffer/metadata_ffi.h"
#include "player.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

// The plugin's global player (src/bindings.cpp), for the engine sample rate.
extern "C" std::unique_ptr<Player> &player;

extern "C" {
enum PlayerErrors loadMem(char *uniqueName, unsigned char *buffer, int length, int loadIntoMem,
                          unsigned int *hash);
void disposeSound(unsigned int soundHash);
enum PlayerErrors playWithFadeIn(unsigned int soundHash, unsigned int busId, float volume, float pan,
                                 bool paused, bool looping, double loopingStartAt, double loopingEndAt,
                                 int loopingStartOffsetAt, int loopingEndOffsetAt, float scale, double fadeIn,
                                 unsigned int *handle);
enum PlayerErrors stopWithFade(unsigned int handle, double fadeTime);
enum PlayerErrors setPauseWithFade(unsigned int handle, int pause, double fadeTime);
int getPause(unsigned int handle);
enum PlayerErrors seek(unsigned int handle, float time);
enum PlayerErrors seekFadeOut(unsigned int handle, double fadeTime);
double getFadeOutTimeLeft(unsigned int handle);
enum PlayerErrors seekFadeIn(unsigned int handle, double fadeTime);
double getPosition(unsigned int handle);
enum PlayerErrors addFilter(unsigned int soundHash, unsigned int busId, enum FilterType filterType, int position);
enum PlayerErrors addFilterWithFade(unsigned int soundHash, unsigned int busId, enum FilterType filterType,
                                    int customFilterId, int position, double fadeTime);
enum PlayerErrors fadeOutFilter(unsigned int soundHash, unsigned int busId, enum FilterType filterType,
                                int customFilterId, double fadeTime);
enum PlayerErrors getFilterFadeOutState(unsigned int soundHash, unsigned int busId, enum FilterType filterType,
                                        int customFilterId, int *state);
enum PlayerErrors removeFilter(unsigned int soundHash, unsigned int busId, enum FilterType filterType);
enum PlayerErrors setFilterParams(unsigned int handle, unsigned int busId, enum FilterType filterType,
                                  int attributeId, float value);
enum PlayerErrors setPullBufferStream(unsigned int *hash, unsigned int bufferSizeBytes,
                                      double bufferTriggerPosition, unsigned int sampleRate,
                                      unsigned int channels, int format, uint64_t audioSizeBytes,
                                      dartOnBufferingCallback_t onBufferingCallback,
                                      dartOnMetadataCallback_t onMetadataCallback,
                                      dartOnMoreDataIsNeededCallback_t onMoreDataIsNeededCallback,
                                      dartOnAudioDurationCallback_t onAudioDurationCallback);
enum PlayerErrors addPullBufferDataStream(unsigned int hash, const unsigned char *data, unsigned int aDataLen,
                                          uint64_t offset);
enum PlayerErrors startMixerCapture(int format, int sampleRate, int channels, int bufferSizeBytes,
                                    int notificationThresholdBytes, int chunkPCMFrames);
void stopMixerCapture();
unsigned char *getMixerCaptureBufferPointer();
int getMixerCaptureBufferSize();
int getMixerCaptureAvailableBytes();
int getMixerCaptureReadOffset();
void advanceMixerCaptureReadPosition(int bytes);
}

namespace fadedevice {

using namespace enginetest;

/// The fade of every case, in seconds.
constexpr double kFade = 0.05;
/// The level of the sounds, and the volume of their voices.
constexpr float kAmplitude = 0.5f;
constexpr float kVolume = 0.2f;
/// The rate of the sounds.
constexpr unsigned int kSoundRate = 44100;
/// WaveShaperFilter's AMOUNT parameter, and the amount that changes the level.
constexpr int kShaperAmount = 1;
constexpr float kShaperValue = 0.5f;

/// The engine's sample rate, read after each init.
inline unsigned int gRate = 44100;
/// How far behind the mixer the capture is: with the render-ahead ring the
/// mixer works up to the ring's depth ahead of the device, and the state the
/// API reports (positions, fades done) is the mixer's, while the capture
/// takes the frames the device reads. 0 without the ring.
inline unsigned int gLagFrames = 0;

inline unsigned int fadeFrames(double seconds = kFade) {
    return static_cast<unsigned int>(seconds * gRate + 0.5);
}
inline double lagSeconds() { return static_cast<double>(gLagFrames) / gRate; }

/// A mono 32-bit float WAV of [frames] frames at [value].
inline std::vector<unsigned char> constantWav(float value, unsigned int frames) {
    std::vector<unsigned char> data(44 + frames * 4);
    auto put = [&](size_t offset, unsigned int v, int count) {
        for (int i = 0; i < count; ++i) data[offset + i] = (v >> (8 * i)) & 255;
    };
    std::memcpy(data.data(), "RIFF", 4);
    put(4, static_cast<unsigned int>(data.size() - 8), 4);
    std::memcpy(data.data() + 8, "WAVEfmt ", 8);
    put(16, 16, 4);
    put(20, 3, 2); // IEEE float
    put(22, 1, 2);
    put(24, kSoundRate, 4);
    put(28, kSoundRate * 4, 4);
    put(32, 4, 2);
    put(34, 32, 2);
    std::memcpy(data.data() + 36, "data", 4);
    put(40, frames * 4, 4);
    for (unsigned int i = 0; i < frames; ++i) std::memcpy(data.data() + 44 + i * 4, &value, 4);
    return data;
}

inline unsigned int loadWav(const char *name, const std::vector<unsigned char> &wav) {
    std::vector<char> path(name, name + std::strlen(name) + 1);
    std::vector<unsigned char> bytes = wav;
    unsigned int hash = 0;
    if (loadMem(path.data(), bytes.data(), static_cast<int>(bytes.size()), 1, &hash) != noError) return 0;
    return hash;
}

/// Reads the left channel of the mixer output from its start on, through the
/// capture's ring, on a thread of its own.
class Recorder {
  public:
    Recorder() {
        // 32-bit float, at the engine's rate and channels; the notification
        // threshold is the whole ring, so nothing but this reads it.
        mRunning = startMixerCapture(0, 0, 0, kRingBytes, kRingBytes, 0) == noError;
        if (mRunning) mThread = std::thread([this] { loop(); });
    }
    ~Recorder() { finish(); }

    bool ok() const { return mRunning || !mLeft.empty(); }

    size_t frames() {
        std::lock_guard<std::mutex> lock(mMutex);
        return mLeft.size();
    }

    /// Waits up to [ms] for [count] more frames.
    bool more(size_t count, int ms = 4000) {
        const size_t wanted = frames() + count;
        for (int waited = 0; waited < ms; waited += 2) {
            if (frames() >= wanted) return true;
            sleepMs(2);
        }
        return frames() >= wanted;
    }

    std::vector<float> finish() {
        if (mThread.joinable()) {
            mStop = true;
            mThread.join();
            stopMixerCapture();
        }
        mRunning = false;
        std::lock_guard<std::mutex> lock(mMutex);
        return mLeft;
    }

  private:
    static constexpr int kRingBytes = 1 << 21;

    void loop() {
        while (!mStop) {
            drain();
            sleepMs(1);
        }
        drain();
    }

    void drain() {
        int available = getMixerCaptureAvailableBytes();
        available -= available % 8;
        const int size = getMixerCaptureBufferSize();
        const unsigned char *ring = getMixerCaptureBufferPointer();
        if (available <= 0 || size <= 0 || ring == nullptr) return;
        const int offset = getMixerCaptureReadOffset();
        std::vector<unsigned char> bytes(available);
        const int first = std::min(available, size - offset);
        std::memcpy(bytes.data(), ring + offset, first);
        std::memcpy(bytes.data() + first, ring, available - first);
        advanceMixerCaptureReadPosition(available);
        std::lock_guard<std::mutex> lock(mMutex);
        for (int i = 0; i + 8 <= available; i += 8) {
            float left;
            std::memcpy(&left, bytes.data() + i, 4);
            mLeft.push_back(left);
        }
    }

    std::thread mThread;
    std::atomic<bool> mStop{false};
    bool mRunning = false;
    std::mutex mMutex;
    std::vector<float> mLeft;
};

inline double mean(const std::vector<float> &out, size_t from, size_t count) {
    if (out.empty()) return 0;
    from = std::min(from, out.size() - 1);
    count = std::min(count, out.size() - from);
    double sum = 0;
    for (size_t i = from; i < from + count; ++i) sum += out[i];
    return count == 0 ? 0 : sum / count;
}
inline double head(const std::vector<float> &out) { return mean(out, 0, 256); }
inline double tail(const std::vector<float> &out) {
    return mean(out, out.size() > 256 ? out.size() - 256 : 0, 256);
}

/// The largest change between two samples in a row.
inline double largestStep(const std::vector<float> &out) {
    double step = 0;
    for (size_t i = 1; i < out.size(); ++i) step = std::max(step, std::fabs(double(out[i]) - out[i - 1]));
    return step;
}

/// Where the largest step of [out] is, and the samples around it in % of
/// [reference].
inline std::string whereIsTheStep(const std::vector<float> &out, double reference) {
    size_t at = 1;
    for (size_t i = 2; i < out.size(); ++i)
        if (std::fabs(double(out[i]) - out[i - 1]) > std::fabs(double(out[at]) - out[at - 1])) at = i;
    char text[256];
    int n = std::snprintf(text, sizeof text, "at frame %zu of %zu, in %% of the level:", at, out.size());
    for (size_t i = at >= 4 ? at - 4 : 0; i < std::min(out.size(), at + 4) && n < 200; ++i)
        n += std::snprintf(text + n, sizeof text - n, " %.1f", reference != 0 ? out[i] / reference * 100 : 0.0);
    return text;
}

/// The frames of [out] between the levels [from] and [to]: those of a fade.
inline size_t rampFrames(const std::vector<float> &out, double from, double to) {
    const double low = std::min(from, to), high = std::max(from, to);
    const double margin = (high - low) * 0.01;
    size_t n = 0;
    for (float s : out) n += s > low + margin && s < high - margin;
    return n;
}

/// The output level now.
inline double level() {
    Recorder r;
    r.more(2048);
    return tail(r.finish());
}

/// Expects [out] to go from the level [from] to [to] in a linear ramp of
/// [seconds]. [slope]: the largest step allowed, in steps of the ramp (the
/// first output step of a voice that starts is two: the resampler's first
/// sample is a zero).
inline void expectRamp(const char *what, const std::vector<float> &out, double from, double to,
                       double seconds = kFade, double slope = 2) {
    const double change = std::fabs(to - from);
    const unsigned int frames = fadeFrames(seconds);
    ET_CHECK(!out.empty(), "%s: the output was read (%zu frames)", what, out.size());
    ET_CHECK(std::fabs(head(out) - from) < change * 0.02, "%s: starts at %.4f (%.4f)", what, from, head(out));
    ET_CHECK(std::fabs(tail(out) - to) < change * 0.02, "%s: ends at %.4f (%.4f)", what, to, tail(out));
    ET_CHECK(largestStep(out) < change * slope / frames, "%s: no step larger than %.1f of the ramp (%.2f, %s)",
             what, slope, largestStep(out) / (change / frames), whereIsTheStep(out, std::max(from, to)).c_str());
    const size_t ramp = rampFrames(out, from, to);
    ET_CHECK(ramp >= frames * 0.9 && ramp <= frames + 16, "%s: the ramp lasts the fade, %u frames (%zu)", what,
             frames, ramp);
}

/// Waits up to [ms] for [done].
template <typename F> bool waitFor(F done, int ms = 3000) {
    for (int waited = 0; waited < ms; waited += 2) {
        if (done()) return true;
        sleepMs(2);
    }
    return done();
}

// ---- the pull stream's callbacks

inline std::mutex gStreamMutex;
inline std::deque<uint64_t> gRequests;
inline std::vector<bool> gBuffering;

inline void onMoreData(uint64_t offset) {
    std::lock_guard<std::mutex> lock(gStreamMutex);
    gRequests.push_back(offset);
}
inline void onBuffering(bool isBuffering, unsigned int, double) {
    std::lock_guard<std::mutex> lock(gStreamMutex);
    gBuffering.push_back(isBuffering);
}
inline std::vector<bool> buffering() {
    std::lock_guard<std::mutex> lock(gStreamMutex);
    return gBuffering;
}
inline bool hasRequest() {
    std::lock_guard<std::mutex> lock(gStreamMutex);
    return !gRequests.empty();
}

// ---- the cases

struct Sounds {
    unsigned int level = 0;
    unsigned int silence = 0;
};

inline unsigned int playLevel(const Sounds &s, double fadeIn = 0) {
    unsigned int h = 0;
    const PlayerErrors e =
        playWithFadeIn(s.level, 0, kVolume, 0, false, true, 0, 0, -1, -1, 1, fadeIn, &h);
    return e == noError ? h : 0;
}

/// Plays the sound of constant level, returns its output level, and checks
/// that a stop without a fade is a cut: what the fades must avoid, and what
/// the capture must be able to tell from a fade. Without the ring it is a
/// step of the whole level; with it, a stop the ring takes back from what it
/// has mixed is joined to it by a crossfade of RETRO_REWRITE_CROSSFADE_FRAMES
/// (32) frames.
inline double stopWithoutFade(const Sounds &s) {
    std::printf("[case] stop() without a fade\n");
    const unsigned int h = playLevel(s);
    ET_CHECK(h != 0, "play");
    sleepMs(300);
    const double L = level();
    ET_CHECK(L > 0.01, "the sound is heard (level %.4f)", L);
    Recorder r;
    r.more(4096);
    stop(h);
    r.more(8192);
    const std::vector<float> out = r.finish();
    ET_CHECK(std::fabs(head(out) - L) < L * 0.02 && std::fabs(tail(out)) < L * 0.02,
             "from the level to silence (%.4f -> %.4f)", head(out), tail(out));
    const size_t ramp = rampFrames(out, L, 0);
    ET_CHECK(ramp <= 64 && largestStep(out) > L / 40, "a cut: over %zu frames, with a step of %.1f%% of the level",
             ramp, largestStep(out) / L * 100);
    return L;
}

inline void playFadeIn(const Sounds &s, double L) {
    std::printf("[case] play with fadeIn\n");
    Recorder r;
    r.more(4096);
    const unsigned int h = playLevel(s, kFade);
    ET_CHECK(h != 0, "playWithFadeIn");
    r.more(fadeFrames() + 8192);
    expectRamp("fadeIn", r.finish(), 0, L, kFade, 3);
    stop(h);
}

inline void stopFadeOut(const Sounds &s, double L) {
    std::printf("[case] stop with fadeOut\n");
    const unsigned int h = playLevel(s);
    sleepMs(300);
    Recorder r;
    r.more(4096);
    ET_CHECK(stopWithFade(h, kFade) == noError, "stopWithFade");
    r.more(fadeFrames() + 8192);
    expectRamp("fadeOut", r.finish(), L, 0);
    ET_CHECK(waitFor([&] { return getIsValidVoiceHandle(h) == 0; }, 1000), "the voice ends after the fade");
}

inline void pauseFade(const Sounds &s, double L) {
    std::printf("[case] pause and unpause with a fade\n");
    const unsigned int h = playLevel(s);
    sleepMs(300);
    {
        Recorder r;
        r.more(4096);
        ET_CHECK(setPauseWithFade(h, 1, kFade) == noError, "setPauseWithFade(pause)");
        r.more(fadeFrames() + 8192);
        expectRamp("pause", r.finish(), L, 0);
    }
    ET_CHECK(getPause(h) == 1, "paused after the fade");
    const double position = getPosition(h);
    sleepMs(200);
    ET_CHECK(std::fabs(getPosition(h) - position) < 1e-6, "the position holds while paused (%.4f -> %.4f)", position,
             getPosition(h));
    {
        Recorder r;
        r.more(4096);
        ET_CHECK(setPauseWithFade(h, 0, kFade) == noError, "setPauseWithFade(unpause)");
        r.more(fadeFrames() + 8192);
        expectRamp("unpause", r.finish(), 0, L);
    }
    ET_CHECK(getPause(h) == 0, "playing again");
    stop(h);
}

inline void seekFade(const Sounds &s, double L) {
    std::printf("[case] seek with a fade\n");
    const unsigned int h = playLevel(s);
    sleepMs(300);
    {
        Recorder r;
        r.more(4096);
        ET_CHECK(seekFadeOut(h, kFade) == noError, "seekFadeOut");
        ET_CHECK(waitFor([&] { return getFadeOutTimeLeft(h) == 0; }, 1000), "the fade out ends");
        r.more(2048 + gLagFrames);
        expectRamp("seek fade out", r.finish(), L, 0);
    }
    {
        Recorder r;
        r.more(4096);
        ET_CHECK(seek(h, 1.5f) == noError, "seek");
        ET_CHECK(seekFadeIn(h, kFade) == noError, "seekFadeIn");
        r.more(fadeFrames() + 8192);
        expectRamp("seek fade in", r.finish(), 0, L);
    }
    const double position = getPosition(h);
    ET_CHECK(position > 1.5 && position < 1.9, "the voice plays from the seek (%.3f s)", position);
    stop(h);
}

inline void filterFade(const Sounds &s) {
    std::printf("[case] a global filter fades in and out\n");
    const FilterType shaper = WaveShaperFilter;
    const unsigned int h = playLevel(s);
    sleepMs(300);
    const double dry = level();
    // Added silenced, with the amount that changes the level set meanwhile:
    // its fade in then starts from the unfiltered sound with that amount.
    ET_CHECK(addFilter(0, 0, shaper, -1) == noError, "addFilter");
    ET_CHECK(fadeOutFilter(0, 0, shaper, -1, 0) == noError, "fadeOutFilter(0) silences it");
    ET_CHECK(setFilterParams(0, 0, shaper, kShaperAmount, kShaperValue) == noError, "setFilterParams");
    sleepMs(100);
    ET_CHECK(std::fabs(level() - dry) < dry * 0.02, "a silenced filter is not heard");
    double wet = dry;
    {
        Recorder r;
        r.more(4096);
        ET_CHECK(addFilterWithFade(0, 0, shaper, -1, -1, kFade) == noError, "addFilterWithFade");
        r.more(fadeFrames() + 8192);
        const std::vector<float> out = r.finish();
        wet = tail(out);
        ET_CHECK(std::fabs(wet - dry) > dry * 0.3, "the filter is heard (%.4f -> %.4f)", dry, wet);
        expectRamp("filter fade in", out, dry, wet);
    }
    {
        Recorder r;
        r.more(4096);
        ET_CHECK(fadeOutFilter(0, 0, shaper, -1, kFade) == noError, "fadeOutFilter");
        int state = 0;
        ET_CHECK(waitFor([&] {
                     getFilterFadeOutState(0, 0, shaper, -1, &state);
                     return state == 2;
                 }, 2000),
                 "the fade out ends (state %d)", state);
        ET_CHECK(removeFilter(0, 0, shaper) == noError, "removeFilter");
        r.more(8192);
        expectRamp("filter fade out and removal", r.finish(), wet, dry);
    }
    stop(h);
}

inline void pullStreamGap(double L) {
    std::printf("[case] a pull stream that runs out of data\n");
    {
        std::lock_guard<std::mutex> lock(gStreamMutex);
        gRequests.clear();
        gBuffering.clear();
    }
    // Four seconds of mono float PCM at the level, in a buffer of one.
    const unsigned int total = kSoundRate * 4;
    std::vector<float> samples(total, kAmplitude);
    const unsigned char *bytes = reinterpret_cast<const unsigned char *>(samples.data());
    unsigned int hash = 0;
    ET_CHECK(setPullBufferStream(&hash, kSoundRate * 4, 0.75, kSoundRate, 1, 0 /* f32le */, total * 4ull,
                                 onBuffering, nullptr, onMoreData, nullptr) == noError,
             "setPullBufferStream");
    auto feed = [&](unsigned int fromFrame, unsigned int frames) {
        frames = std::min(frames, total - fromFrame);
        addPullBufferDataStream(hash, bytes + fromFrame * 4ull, frames * 4, fromFrame * 4ull);
    };
    // Only the first request is answered, with 0.7 s.
    const unsigned int first = kSoundRate * 7 / 10;
    ET_CHECK(waitFor(hasRequest, 2000), "the stream asks for data");
    feed(0, first);
    unsigned int h = 0;
    ET_CHECK(play(hash, 0, kVolume, 0, false, false, 0, 0, -1, -1, 1, &h) == noError, "play");
    // Recorded once its start (a step: it has no fade in) has been heard.
    ET_CHECK(waitFor([&] { return getPosition(h) > 0.1 + lagSeconds(); }), "the stream plays");
    Recorder r;
    r.more(2048);
    const double end = static_cast<double>(first) / kSoundRate;
    ET_CHECK(waitFor([&] { return getPosition(h) >= end - 0.001; }), "the stream plays its data");
    ET_CHECK(waitFor([&] { return getPause(h) == 1; }), "it pauses to buffer");
    r.more(4096 + gLagFrames);
    const double held = getPosition(h);
    ET_CHECK(std::fabs(held - end) < 2.0 / kSoundRate, "the position holds where the data ends (%.5f, %.5f)", end,
             held);
    std::vector<bool> b = buffering();
    ET_CHECK(b.size() == 1 && b[0], "onBuffering(true) (%zu calls)", b.size());

    // Half a second: what the stream needs to resume.
    feed(first, kSoundRate / 2);
    ET_CHECK(waitFor([&] { return getPause(h) == 0; }), "it resumes when data comes");
    r.more(8192);
    const std::vector<float> out = r.finish();
    b = buffering();
    ET_CHECK(b.size() == 2 && b[0] && !b[1], "onBuffering(true), then onBuffering(false) (%zu calls)", b.size());
    ET_CHECK(std::fabs(head(out) - L) < L * 0.02 && std::fabs(tail(out) - L) < L * 0.02,
             "the level before and after the gap (%.4f, %.4f of %.4f)", head(out), tail(out), L);
    const double lowest = *std::min_element(out.begin(), out.end());
    ET_CHECK(std::fabs(lowest) < L * 0.001, "silence in the gap (%.5f)", lowest);
    // The gap fades last 5 ms or more.
    ET_CHECK(largestStep(out) < L / 50, "no click around the gap (largest step %.3f of the level, %s)",
             largestStep(out) / L, whereIsTheStep(out, L).c_str());
    stop(h);
    disposeSound(hash);
}

struct Config {
    const char *name;
    bool lowLatency;
    unsigned int devicePeriodFrames;
    unsigned int renderAheadFrames;
};

inline void runConfig(const Config &c) {
    std::printf("=== %s\n", c.name);
    gState.clear();
    prepareEngineInit(-1);
    setDartEventCallback(onVoiceEnded, onFileLoaded, onStateChanged, -1);
    const PlayerErrors e =
        initEngine(-1, 44100, 2048, 2, c.lowLatency ? 1 : 0, c.devicePeriodFrames, c.renderAheadFrames);
    ET_CHECK(e == noError, "init (%d)", static_cast<int>(e));
    if (e != noError) return;
    gRate = player->soloud.getBackendSamplerate();
    gLagFrames = c.renderAheadFrames > 0 ? c.renderAheadFrames + c.devicePeriodFrames : 0;
    std::printf("  engine at %u Hz, buffer %u frames\n", gRate, player->soloud.getBackendBufferSize());

    Sounds s;
    s.level = loadWav("fade_device_level.wav", constantWav(kAmplitude, kSoundRate * 3));
    s.silence = loadWav("fade_device_silence.wav", constantWav(0, kSoundRate / 10));
    ET_CHECK(s.level != 0 && s.silence != 0, "the sounds load");
    // A silent voice keeps the device mixing while the voices under test are
    // paused or wait for data.
    unsigned int keeper = 0;
    play(s.silence, 0, 1, 0, false, true, 0, 0, -1, -1, 1, &keeper);
    ET_CHECK(keeper != 0 && waitDeviceState(audioDeviceStarted), "the device plays");

    const double L = stopWithoutFade(s);
    if (L > 0.01) {
        playFadeIn(s, L);
        stopFadeOut(s, L);
        pauseFade(s, L);
        seekFade(s, L);
        filterFade(s);
        pullStreamGap(L);
    }
    stopAll();
    disposeAllSound();
    dispose();
    ET_CHECK(!isInited(), "deinit");
}

/// Runs every case in every configuration; returns main()'s exit code.
inline int run(int argc, char **argv) {
    parseArgs(argc, argv);
    const Config configs[] = {
        {"lowLatency on", true, 0, 0},
        {"lowLatency off", false, 0, 0},
        {"render-ahead ring (period 512, 4096 frames ahead)", true, 512, 4096},
    };
    for (const Config &c : configs) runConfig(c);
    return finish("fade device");
}

} // namespace fadedevice

#endif // SOLOUD_TEST_FADE_DEVICE_CHECKS_H
