// Standalone native tests for the declick gain of a voice
// (AudioSourceInstance::mDeclickGain, a flutter_soloud local patch in the
// SoLoud core) and for what fades a voice with it: Soloud::stopWithFade
// (out, then the mixer ends the voice), Soloud::setPauseWithFade (out, then
// the mixer pauses it; in when it resumes) and the two halves of a seek with
// a fade, Soloud::fadeOutAndHold and Soloud::fadeIn. Mixed through the
// engine with the null backend. Soloud::stopAllWithFade and
// Soloud::stopAudioSourceWithFade give the fade of stopWithFade to every
// voice, or to the voices of one sound.
//
// A constant (DC) source makes the output equal to the gain of its voice,
// so the fade can be read sample by sample: sample n of a fade of N samples
// from the level L is L * (1 - (n + 1) / N), whatever the size of the mix
// buffer, and the output is silent from sample N on.
//
//   duration    the fade lasts exactly its length with mix buffers of 512,
//               1024 and 2048 samples and with mix calls that are not a
//               whole buffer; lengths of one sample and of several buffers;
//   channels    every channel of a stereo source fades;
//   volume      the fade is not in the volume: getVolume() reads what the
//               user set, and a setVolume() or a fadeVolume() during the
//               fade neither cancels it nor makes it step;
//   voice_limit with more voices than the active voice limit, a voice that
//               fades out keeps its place in the mix until its fade is
//               over, and one that is not mixed is ended at once;
//   not_mixed   a voice that stops being mixed during its fade (paused, or
//               its bus is paused) is ended at the next mix, not kept;
//   bus         a voice that plays through a bus fades as long, and the fade
//               of the voice of a bus fades everything the bus plays;
//   pause       a pause with a fade ramps to silence and then pauses, and
//               getPause() is true from the call on; a resume with a fade
//               ramps up from silence, or turns a fade back; a pause or a
//               resume without a fade acts at once; a voice that is not
//               heard is paused at once; a stop keeps its end;
//   hold        the fade out before a seek leaves the voice playing in
//               silence, and the fade in brings it back; a hold that nobody
//               ends gives the voice back by itself; fades turned back do
//               not step; paused voices, voices fading to a pause or a
//               stop;
//   gap         a source that fades its gaps (a stream, mFadesGaps): when
//               its data runs out before its end the last frames it gave
//               fade to silence, and the first ones after the gap fade in.
//               Not at its start, not at its real end, and not for a source
//               that does not ask for it;
//   virtual     a voice that the active voice limit took out of the mix
//               while it played fades in when it comes back; one that was
//               never mixed, or that was paused, does not;
//   block       the mixer reads a source a block of 512 frames at a time,
//               and a pause, a seek or the voice limit can act in the
//               middle of one: a resumed voice goes on from the frame it
//               stopped at, with no hole; a seek is heard from the next
//               sample; and the fade in of each starts with the sound, not
//               over what is left of the block;
//   stop_all    stopAllWithFade fades every voice as stopWithFade fades
//               one, sample for sample, and stopAudioSourceWithFade only
//               the voices of its sound; a voice that is not heard ends at
//               once; a fade of 0 stops at once; a bus fades with what it
//               plays; a stop that is already nearer is kept;
//   scheduled   a stop scheduled with a fade (scheduleStopAt, scheduleStop):
//               the voice fades to silence over the fade time and the fade
//               ends on the stop, to the sample, with every size of mix
//               buffer; a stop nearer than the fade leaves it the time
//               there is; the fade is not the volume; it waits with the
//               stop while the voice is paused; a stop scheduled again
//               during the fade does not step; buses and voice groups.
//   fade_in     a voice that starts with a fade in (playScheduled and
//               play3dScheduled with aFadeIn, or fadeIn() on a voice created
//               paused, which is how play() gets one): it starts from
//               silence and reaches its level over the fade time, counted
//               from its first sample, also when it starts later or in the
//               middle of a buffer; the fade is not the volume; a voice
//               created paused fades in when it is resumed; buses.
//
// No audio device and no assets are used.
//
//   ./test/common/declick_test.sh [--asan] [--strict] [case]

#include "soloud.h"
#include "soloud_bus.h"
#include "soloud_queue.h"

#include "../support/c_tests_checks.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace {

constexpr unsigned int kRate = 44100;
constexpr float kDc = 0.5f;

class DcInstance : public SoLoud::AudioSourceInstance {
 public:
  unsigned int getAudio(float *buf, unsigned int n,
                        unsigned int bufSize) override {
    for (unsigned int c = 0; c < mChannels; c++)
      for (unsigned int i = 0; i < n; i++) buf[c * bufSize + i] = kDc;
    return n;
  }
  bool hasEnded() override { return false; }
};

class DcSource : public SoLoud::AudioSource {
 public:
  explicit DcSource(unsigned int channels = 1) {
    mChannels = channels;
    mBaseSamplerate = (float)kRate;
  }
  ~DcSource() override { stop(); }
  SoLoud::AudioSourceInstance *createInstance() override {
    return new DcInstance();
  }
};

/// A constant source whose data arrives from outside, as a stream's does:
/// it gives the frames it has and comes up short when they run out. It has
/// ended only when its data was said to be complete.
struct GapFeed {
  unsigned long long available = 0;
  bool complete = false;
  // Reads answered with silence that is counted as read, as a stream does
  // while a seek waits (it must not come up short then).
  unsigned int silentReads = 0;
};

class GapInstance : public SoLoud::AudioSourceInstance {
 public:
  GapInstance(GapFeed *feed, bool fadesGaps) : mFeed(feed) {
    mFadesGaps = fadesGaps;
  }
  unsigned int getAudio(float *buf, unsigned int n,
                        unsigned int bufSize) override {
    if (mFeed->silentReads > 0) {
      mFeed->silentReads--;
      for (unsigned int c = 0; c < mChannels; c++)
        for (unsigned int i = 0; i < n; i++) buf[c * bufSize + i] = 0;
      mGapSilence = true;
      return n;
    }
    const unsigned long long left =
        mFeed->available > mPos ? mFeed->available - mPos : 0;
    const unsigned int given = (unsigned int)std::min<unsigned long long>(n, left);
    for (unsigned int c = 0; c < mChannels; c++) {
      for (unsigned int i = 0; i < given; i++) buf[c * bufSize + i] = kDc;
      for (unsigned int i = given; i < n; i++) buf[c * bufSize + i] = 0;
    }
    mPos += given;
    return given;
  }
  bool hasEnded() override {
    return mFeed->complete && mPos >= mFeed->available;
  }

 private:
  GapFeed *mFeed;
  unsigned long long mPos = 0;
};

class GapSource : public SoLoud::AudioSource {
 public:
  GapFeed feed;
  bool fadesGaps;
  explicit GapSource(bool fades = true, unsigned int channels = 1,
                     float rate = (float)kRate)
      : fadesGaps(fades) {
    mChannels = channels;
    mBaseSamplerate = rate;
  }
  ~GapSource() override { stop(); }
  SoLoud::AudioSourceInstance *createInstance() override {
    return new GapInstance(&feed, fadesGaps);
  }
};

/// A source that counts its frames: frame n (from 1) has the value
/// n * kCountStep, so the output tells which frame is heard.
constexpr float kCountStep = 1e-5f;

class CountInstance : public SoLoud::AudioSourceInstance {
 public:
  unsigned int getAudio(float *buf, unsigned int n,
                        unsigned int bufSize) override {
    for (unsigned int c = 0; c < mChannels; c++)
      for (unsigned int i = 0; i < n; i++)
        buf[c * bufSize + i] = (float)(mPos + i + 1) * kCountStep;
    mPos += n;
    return n;
  }
  bool hasEnded() override { return false; }
  SoLoud::result seek(double aSeconds, float *, unsigned int) override {
    mPos = (unsigned long long)std::llround(aSeconds * kRate);
    mStreamPosition = aSeconds;
    return SoLoud::SO_NO_ERROR;
  }

 private:
  unsigned long long mPos = 0;
};

class CountSource : public SoLoud::AudioSource {
 public:
  CountSource() {
    mChannels = 1;
    mBaseSamplerate = (float)kRate;
  }
  ~CountSource() override { stop(); }
  SoLoud::AudioSourceInstance *createInstance() override {
    return new CountInstance();
  }
};

struct Engine {
  SoLoud::Soloud s;
  unsigned int channels;
  unsigned int block;
  explicit Engine(unsigned int bufferSize = 512, unsigned int ch = 1)
      : channels(ch), block(bufferSize) {
    s.init(0, SoLoud::Soloud::NULLDRIVER, kRate, bufferSize, ch);
  }
  ~Engine() { s.deinit(); }
  /// Mixes [calls] times [size] samples (a whole buffer by default) and
  /// returns channel [c].
  std::vector<float> mix(unsigned int calls, unsigned int c = 0,
                         unsigned int size = 0) {
    if (size == 0) size = block;
    std::vector<float> out;
    std::vector<float> buf(size * channels);
    for (unsigned int n = 0; n < calls; n++) {
      s.mix(buf.data(), size);
      for (unsigned int i = 0; i < size; i++)
        out.push_back(buf[i * channels + c]);
    }
    return out;
  }
};

/// Plays [src] and mixes until its level is steady; returns that level.
float start(Engine &e, DcSource &src, SoLoud::handle &h, float volume = 1.0f) {
  h = e.s.play(src, volume);
  return e.mix(4).back();
}

/// The largest distance of [out] from a linear fade of [fadeSamples] samples
/// from [level] to silence that starts with its first sample.
double fadeError(const std::vector<float> &out, float level,
                 unsigned int fadeSamples) {
  double err = 0;
  for (size_t n = 0; n < out.size(); n++) {
    const double want =
        n + 1 >= fadeSamples ? 0.0 : level * (1.0 - (n + 1.0) / fadeSamples);
    err = std::max(err, std::fabs(out[n] - want));
  }
  return err;
}

/// The largest distance of [out] from a linear fade of [fadeSamples] samples
/// from silence to [level] that starts with its first sample.
///
/// [from] is 1 for a voice that comes back into the mix (a resume): the
/// resampler gives a voice that enters the mix an empty history, and its
/// first sample is a zero whatever the gain. The fade is not late for that.
double fadeInError(const std::vector<float> &out, float level,
                   unsigned int fadeSamples, size_t from = 0) {
  double err = 0;
  for (size_t n = from; n < out.size(); n++) {
    const double want =
        n + 1 >= fadeSamples ? level : level * (n + 1.0) / fadeSamples;
    err = std::max(err, std::fabs(out[n] - want));
  }
  return err;
}

double maxStep(const std::vector<float> &v, float before) {
  double m = 0;
  float last = before;
  for (float x : v) {
    m = std::max(m, (double)std::fabs(x - last));
    last = x;
  }
  return m;
}

void duration() {
  struct Case {
    unsigned int bufferSize, mixSize, fadeSamples;
  };
  const Case cases[] = {
      {512, 512, 882},    // 20 ms: ends inside the second buffer
      {1024, 1024, 882},  // inside the first
      {2048, 2048, 882},
      {2048, 2048, 441},
      {512, 512, 5000},   // several buffers
      {512, 512, 512},    // exactly one
      {512, 512, 1},
      {1024, 300, 882},   // mix calls smaller than the buffer
      {2048, 441, 2000},
  };
  for (const Case &c : cases) {
    Engine e(c.bufferSize);
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.stopWithFade(h, (double)c.fadeSamples / kRate);
    CHECK(e.s.isValidVoiceHandle(h), "%u/%u/%u: alive at the start of the fade",
          c.bufferSize, c.mixSize, c.fadeSamples);
    const unsigned int calls = c.fadeSamples / c.mixSize + 1;
    std::vector<float> out = e.mix(calls, 0, c.mixSize);
    const double err = fadeError(out, L, c.fadeSamples);
    CHECK(err <= 1e-5,
          "buffer %u, mix %u: a fade of %u samples is off its line by %g",
          c.bufferSize, c.mixSize, c.fadeSamples, err);
    // The mixer ends the voice at the first mix after the fade.
    out = e.mix(1, 0, c.mixSize);
    CHECK(!e.s.isValidVoiceHandle(h),
          "buffer %u, mix %u, fade %u: the voice did not end after its fade",
          c.bufferSize, c.mixSize, c.fadeSamples);
    CHECK(maxStep(out, 0) == 0, "buffer %u, mix %u, fade %u: sound after it",
          c.bufferSize, c.mixSize, c.fadeSamples);
  }
}

void channels() {
  const unsigned int fadeSamples = 700;
  for (unsigned int c = 0; c < 2; c++) {
    Engine e(512, 2);
    DcSource stereo(2);
    SoLoud::handle h = e.s.play(stereo, 1.0f);
    const float L = e.mix(4, c).back();
    e.s.stopWithFade(h, (double)fadeSamples / kRate);
    const std::vector<float> out = e.mix(3, c);
    CHECK(L > 0.1f, "channel %u is silent", c);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "channel %u of a stereo source is off the fade by %g", c,
          fadeError(out, L, fadeSamples));
  }
}

void volume() {
  const unsigned int fadeSamples = 4000;
  // getVolume() does not see the fade.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h, 0.8f);
    e.s.stopWithFade(h, (double)fadeSamples / kRate);
    e.mix(4);
    CHECK(std::fabs(e.s.getVolume(h) - 0.8f) < 1e-6f,
          "the fade moved the volume to %g", e.s.getVolume(h));
  }
  // setVolume() during the fade: the level follows it, the fade goes on.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.stopWithFade(h, (double)fadeSamples / kRate);
    std::vector<float> out = e.mix(2);
    e.s.setVolume(h, 0.5f);
    std::vector<float> more = e.mix(fadeSamples / 512 + 1 - 2);
    const float atChange = out.back();
    out.insert(out.end(), more.begin(), more.end());
    CHECK(e.s.isValidVoiceHandle(h) == false || out.back() == 0,
          "the fade did not reach silence");
    // The volume change is ramped over one buffer, on top of the fade.
    CHECK(maxStep(out, L) <= L / fadeSamples + 0.5 * atChange / 512 + 1e-6,
          "setVolume during the fade stepped by %g", maxStep(out, L));
    // After that buffer the output is the fade at half the level.
    const std::vector<float> tail(out.begin() + 3 * 512, out.end());
    double err = 0;
    for (size_t n = 0; n < tail.size(); n++) {
      const size_t i = n + 3 * 512;
      const double want =
          i + 1 >= fadeSamples ? 0.0 : 0.5 * L * (1.0 - (i + 1.0) / fadeSamples);
      err = std::max(err, std::fabs(tail[n] - want));
    }
    CHECK(err <= 1e-5, "after setVolume the fade is off its line by %g", err);
    e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(h),
          "setVolume during the fade kept the voice alive");
  }
  // A volume fade that started before, or starts during, the fade out.
  for (int during = 0; during < 2; during++) {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    if (!during) e.s.fadeVolume(h, 2.0f, 1.0);
    e.s.stopWithFade(h, (double)fadeSamples / kRate);
    std::vector<float> out = e.mix(2);
    if (during) e.s.fadeVolume(h, 2.0f, 1.0);
    std::vector<float> more = e.mix(fadeSamples / 512 + 1 - 2);
    out.insert(out.end(), more.begin(), more.end());
    CHECK(out.back() == 0, "fadeVolume %s the fade: it did not reach silence",
          during ? "during" : "before");
    // Both ramps are slow: 2 * L / second and L / fadeSamples.
    CHECK(maxStep(out, L) <= L / fadeSamples + 2.0 * L / kRate + 1e-6,
          "fadeVolume %s the fade stepped by %g", during ? "during" : "before",
          maxStep(out, L));
    e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(h),
          "fadeVolume %s the fade kept the voice alive",
          during ? "during" : "before");
  }
}

void voiceLimit() {
  const unsigned int fadeSamples = 3000;
  // Four voices are mixed, two quieter ones are not. A voice that faded
  // with its volume became the quietest half way and left the mix there.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(4);
    SoLoud::handle loud[4], quiet[2];
    // Volumes that keep the sum of the voices below the clipper.
    for (SoLoud::handle &h : loud) h = e.s.play(src, 0.4f);
    for (SoLoud::handle &h : quiet) h = e.s.play(src, 0.2f);
    const float all = e.mix(4).back();
    const float L = all / 4;
    e.s.stopWithFade(loud[0], (double)fadeSamples / kRate);
    std::vector<float> out = e.mix(fadeSamples / 512);  // inside the fade
    double err = 0;
    for (size_t n = 0; n < out.size(); n++) {
      const double want = 3.0 * L + L * (1.0 - (n + 1.0) / fadeSamples);
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(err <= 1e-5,
          "the voice that fades left the mix: off its line by %g", err);
    e.mix(2);
    CHECK(!e.s.isValidVoiceHandle(loud[0]), "the voice did not end");
    for (int i = 1; i < 4; i++)
      CHECK(e.s.isValidVoiceHandle(loud[i]), "loud voice %d ended", i);
    for (SoLoud::handle h : quiet)
      CHECK(e.s.isValidVoiceHandle(h), "a quiet voice ended");
  }
  // A voice beyond the limit is not heard: no fade to wait for.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(4);
    SoLoud::handle loud[4];
    for (SoLoud::handle &h : loud) h = e.s.play(src, 0.4f);
    SoLoud::handle quiet = e.s.play(src, 0.2f);
    const float all = e.mix(4).back();
    e.s.stopWithFade(quiet, 1.0);
    std::vector<float> out = e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(quiet),
          "a voice beyond the active voice limit waits for its fade");
    CHECK(maxStep(out, all) <= 1e-6, "the mix changed by %g",
          maxStep(out, all));
  }
}

void notMixed() {
  // Paused during the fade.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.stopWithFade(h, 1.0);
    e.mix(2);
    CHECK(e.s.isValidVoiceHandle(h), "alive during the fade");
    e.s.setPause(h, true);
    e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(h),
          "a voice paused during its fade out is kept");
  }
  // Its bus paused during the fade.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    SoLoud::handle busHandle = e.s.play(bus);
    SoLoud::handle h = bus.play(src, 1.0f);
    e.mix(4);
    e.s.stopWithFade(h, 1.0);
    e.mix(2);
    CHECK(e.s.isValidVoiceHandle(h), "under a bus: alive during the fade");
    e.s.setPause(busHandle, true);
    e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(h),
          "a voice whose bus is paused during its fade out is kept");
    e.s.stop(busHandle);
  }
  // A voice whose volume was set to 0 while it played is not heard: it
  // ends at once. (The volume of the channels it is not mixed into stays
  // as it was at its start, and must not count.)
  for (unsigned int channels : {1u, 2u}) {
    Engine e(512, channels);
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.setVolume(h, 0.0f);
    e.mix(4);
    e.s.stopWithFade(h, 1.0);
    CHECK(!e.s.isValidVoiceHandle(h),
          "%u channels: a voice set to volume 0 waits for its fade out",
          channels);
  }
  // A fade that is over ends the voice even if a later stop was scheduled
  // meanwhile.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.stopWithFade(h, 600.0 / kRate);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 5.0);
    e.mix(3);
    CHECK(!e.s.isValidVoiceHandle(h),
          "a stop scheduled later kept a faded voice alive");
  }
}

void bus() {
  const unsigned int fadeSamples = 1500;
  // A voice under a bus: the bus is mixed in blocks of 512 samples, ahead of
  // the output, so the fade starts up to a block after the call. It is as
  // long and as straight.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    e.s.play(bus);
    SoLoud::handle h = bus.play(src, 1.0f);
    SoLoud::handle other = bus.play(src, 1.0f);
    const float L = e.mix(6).back() / 2;
    e.s.stopWithFade(h, (double)fadeSamples / kRate);
    const std::vector<float> out = e.mix(6);
    size_t first = 0;
    while (first < out.size() && out[first] >= 2 * L - 1e-6) first++;
    CHECK(first <= 512, "the fade starts %zu samples after the call", first);
    double err = 0;
    for (size_t n = first; n < out.size(); n++) {
      const size_t i = n - first;
      const double want =
          L + (i + 1 >= fadeSamples ? 0.0 : L * (1.0 - (i + 1.0) / fadeSamples));
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(err <= 1e-5, "under a bus the fade is off its line by %g", err);
    CHECK(!e.s.isValidVoiceHandle(h), "under a bus the voice did not end");
    CHECK(e.s.isValidVoiceHandle(other), "the other voice of the bus ended");
  }
  // The voice of the bus itself: everything the bus plays fades.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    SoLoud::handle busHandle = e.s.play(bus);
    bus.play(src, 1.0f);
    bus.play(src, 1.0f);
    const float L = e.mix(6).back();
    e.s.stopWithFade(busHandle, (double)fadeSamples / kRate);
    const std::vector<float> out = e.mix(fadeSamples / 512 + 1);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "the fade of a bus is off its line by %g",
          fadeError(out, L, fadeSamples));
    e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(busHandle), "the bus voice did not end");
  }
}


void pauseWithFade() {
  const unsigned int fadeSamples = 1500;
  const double fade = (double)fadeSamples / kRate;
  const unsigned int longSamples = 4000;
  const double longFade = (double)longSamples / kRate;

  // Pause: the output ramps to silence and then the voice is paused.
  // Resume: it ramps back from silence.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.setPauseWithFade(h, true, fade);
    CHECK(e.s.getPause(h), "getPause() is false after a pause with a fade");
    CHECK(e.s.getFadeOutTimeLeft(h) > 0, "no fade out is running");
    std::vector<float> out = e.mix(fadeSamples / 512 + 1);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "the fade to the pause is off its line by %g",
          fadeError(out, L, fadeSamples));
    e.mix(1);
    const double position = e.s.getStreamPosition(h);
    out = e.mix(2);
    CHECK(e.s.getStreamPosition(h) == position,
          "the voice plays on after its fade: it was not paused");
    CHECK(maxStep(out, 0) == 0, "a paused voice sounds");
    CHECK(e.s.isValidVoiceHandle(h), "the pause ended the voice");
    CHECK(e.s.getPause(h), "getPause() is false after the fade");
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "a fade out is still running");
    CHECK(std::fabs(e.s.getVolume(h) - 1.0f) < 1e-6f,
          "the fade moved the volume to %g", e.s.getVolume(h));

    e.s.setPauseWithFade(h, false, fade);
    CHECK(!e.s.getPause(h), "getPause() is true after a resume with a fade");
    out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples, 1) <= 1e-5,
          "the fade of the resume is off its line by %g",
          fadeInError(out, L, fadeSamples, 1));
    CHECK(e.s.getStreamPosition(h) > position, "the voice did not resume");
  }
  // A voice paused without a fade resumes with one.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.setPause(h, true);
    e.mix(2);
    e.s.setPauseWithFade(h, false, fade);
    const std::vector<float> out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples, 1) <= 1e-5,
          "after a pause without a fade, the fade in is off its line by %g",
          fadeInError(out, L, fadeSamples, 1));
  }
  // A resume without a fade after a pause with one: full level at once.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.setPauseWithFade(h, true, fade);
    e.mix(6);
    e.s.setPause(h, false);
    // From its second sample: see fadeInError().
    std::vector<float> out = e.mix(2);
    out.erase(out.begin());
    CHECK(maxStep(out, L) <= 1e-6,
          "a resume without a fade is off the level by %g", maxStep(out, L));
  }
  // A resume with a fade during the fade to the pause: the fade turns back
  // from where it is, and the voice is never paused.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    const double position = e.s.getStreamPosition(h);
    e.s.setPauseWithFade(h, true, longFade);
    std::vector<float> out = e.mix(2);
    e.s.setPauseWithFade(h, false, longFade);
    CHECK(!e.s.getPause(h), "getPause() is true after the resume");
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "the fade out is still running");
    const std::vector<float> more = e.mix(4);
    out.insert(out.end(), more.begin(), more.end());
    CHECK(maxStep(out, L) <= L / longSamples + 1e-6,
          "a fade turned back stepped by %g", maxStep(out, L));
    const float lowest = *std::min_element(out.begin(), out.end());
    CHECK(std::fabs(lowest - L * (1.0 - 1024.0 / longSamples)) <= 1e-4,
          "the fade turned back at %g of the level", lowest / L);
    CHECK(std::fabs(out.back() - L) <= 1e-6, "the level did not come back");
    CHECK(e.s.getStreamPosition(h) >=
              position + (out.size() - 1) / (double)kRate,
          "the voice was paused on the way");
  }
  // A resume without a fade during the fade: full level at once.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.setPauseWithFade(h, true, longFade);
    e.mix(2);
    e.s.setPause(h, false);
    CHECK(!e.s.getPause(h), "getPause() is true after the resume");
    const std::vector<float> out = e.mix(4);
    CHECK(maxStep(out, L) <= 1e-6,
          "a resume without a fade during the fade is off the level by %g",
          maxStep(out, L));
  }
  // A pause without a fade during the fade: paused at once. Resumed, it is
  // at its level.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.setPauseWithFade(h, true, longFade);
    e.mix(2);
    e.s.setPause(h, true);
    const double position = e.s.getStreamPosition(h);
    std::vector<float> out = e.mix(2);
    CHECK(maxStep(out, 0) == 0, "a voice paused at once sounds");
    CHECK(e.s.getStreamPosition(h) == position, "it plays on");
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "its fade out is still running");
    e.s.setPause(h, false);
    out = e.mix(2);
    out.erase(out.begin());
    CHECK(maxStep(out, L) <= 1e-6, "resumed, it is off the level by %g",
          maxStep(out, L));
  }
  // Paused so, or in the middle of the fade out of a seek, it has nothing
  // left to fade from the call on, not from the next mix: with the device
  // stopped no mix comes, and a seek would wait for the fade. The fade in of
  // that seek is heard when the voice is resumed.
  for (int seeking = 0; seeking < 2; seeking++) {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    if (seeking)
      e.s.fadeOutAndHold(h, longFade);
    else
      e.s.setPauseWithFade(h, true, longFade);
    e.mix(2);
    CHECK(e.s.getFadeOutTimeLeft(h) > 0, "no fade out is running (%d)",
          seeking);
    e.s.setPause(h, true);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0,
          "paused at once, it still has %g s to fade (%d)",
          e.s.getFadeOutTimeLeft(h), seeking);
    e.s.fadeIn(h, fade);
    e.s.setPause(h, false);
    const std::vector<float> out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples) <= 1e-5,
          "moved and resumed, its fade in is off its line by %g (%d)",
          fadeInError(out, L, fadeSamples), seeking);
  }
  // A second pause keeps the nearest end.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.setPauseWithFade(h, true, fade);
    e.s.setPauseWithFade(h, true, 1.0);
    CHECK(e.s.getFadeOutTimeLeft(h) <= fade + 1e-9,
          "a longer fade postponed the pause to %g s",
          e.s.getFadeOutTimeLeft(h));
    SoLoud::handle other;
    start(e, src, other);
    e.s.setPauseWithFade(other, true, 1.0);
    e.s.setPauseWithFade(other, true, fade);
    CHECK(e.s.getFadeOutTimeLeft(other) <= fade + 1e-9,
          "a shorter fade did not bring the pause nearer: %g s",
          e.s.getFadeOutTimeLeft(other));
  }
  // A voice that is not heard is paused at once: one played at volume 0,
  // and one set to it while it played.
  for (int setLater = 0; setLater < 2; setLater++) {
    Engine e(512, 2);
    DcSource src;
    SoLoud::handle h = e.s.play(src, setLater ? 1.0f : 0.0f);
    e.mix(4);
    e.s.setVolume(h, 0.0f);
    e.mix(4);
    e.s.setPauseWithFade(h, true, 1.0);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "a silent voice fades (%d)",
          setLater);
    const double position = e.s.getStreamPosition(h);
    e.mix(2);
    CHECK(e.s.getPause(h) && e.s.getStreamPosition(h) == position,
          "a silent voice was not paused at once (%d)", setLater);
  }
  // A voice beyond the active voice limit is not mixed: paused at the next
  // mix.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(4);
    SoLoud::handle loud[4];
    for (SoLoud::handle &h : loud) h = e.s.play(src, 0.4f);
    SoLoud::handle quiet = e.s.play(src, 0.2f);
    const float all = e.mix(4).back();
    e.s.setPauseWithFade(quiet, true, 1.0);
    const std::vector<float> out = e.mix(1);
    CHECK(e.s.getFadeOutTimeLeft(quiet) == 0 && e.s.getPause(quiet),
          "a voice beyond the active voice limit waits for its fade");
    CHECK(maxStep(out, all) <= 1e-6, "the mix changed by %g",
          maxStep(out, all));
  }
  // A stop keeps its end: a pause does not take a voice back from it.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.setPauseWithFade(h, true, longFade);
    e.s.stopWithFade(h, 1000.0 / kRate);
    e.mix(3);
    CHECK(!e.s.isValidVoiceHandle(h), "a pause that was fading kept a stop");
    start(e, src, h);
    e.s.stopWithFade(h, 1000.0 / kRate);
    e.s.setPauseWithFade(h, true, longFade);
    CHECK(!e.s.getPause(h), "a voice that is being stopped reads as paused");
    e.mix(1);
    e.s.setPauseWithFade(h, false, longFade);
    e.mix(2);
    CHECK(!e.s.isValidVoiceHandle(h),
          "a pause or a resume with a fade kept a voice that was stopping");
  }
  // A voice group.
  {
    Engine e;
    DcSource src;
    SoLoud::handle a = e.s.play(src, 0.5f);
    SoLoud::handle b = e.s.play(src, 0.5f);
    const float L = e.mix(4).back();
    const SoLoud::handle group = e.s.createVoiceGroup();
    e.s.addVoiceToGroup(group, a);
    e.s.addVoiceToGroup(group, b);
    e.s.setPauseWithFade(group, true, fade);
    CHECK(e.s.getPause(a) && e.s.getPause(b), "a voice of the group is not");
    std::vector<float> out = e.mix(fadeSamples / 512 + 1);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "the fade of a group is off its line by %g",
          fadeError(out, L, fadeSamples));
    e.mix(1);
    CHECK(e.s.getFadeOutTimeLeft(group) == 0, "the group still fades");
    e.s.setPauseWithFade(group, false, fade);
    out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples, 1) <= 1e-5,
          "the fade in of a group is off its line by %g",
          fadeInError(out, L, fadeSamples, 1));
    e.s.destroyVoiceGroup(group);
  }
  // The voice of a bus, as a pause menu does: everything the bus plays
  // fades, stays where it is while the bus is paused, and fades back in.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    SoLoud::handle busHandle = e.s.play(bus);
    SoLoud::handle a = bus.play(src, 0.5f);
    bus.play(src, 0.5f);
    const float L = e.mix(6).back();
    e.s.setPauseWithFade(busHandle, true, fade);
    CHECK(e.s.getPause(busHandle), "a bus that fades to its pause reads as "
                                   "playing");
    std::vector<float> out = e.mix(fadeSamples / 512 + 1);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "the fade of a bus is off its line by %g",
          fadeError(out, L, fadeSamples));
    e.mix(1);
    CHECK(e.s.getFadeOutTimeLeft(busHandle) == 0, "the bus still fades");
    const double position = e.s.getStreamPosition(a);
    e.mix(4);
    CHECK(e.s.getStreamPosition(a) == position,
          "a voice of a paused bus moves on");
    e.s.setPauseWithFade(busHandle, false, fade);
    CHECK(!e.s.getPause(busHandle), "a bus that is resumed reads as paused");
    out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples, 1) <= 1e-5,
          "the fade in of a bus is off its line by %g",
          fadeInError(out, L, fadeSamples, 1));
    e.s.stop(busHandle);
  }
  // A voice under a bus: the bus is mixed in blocks of 512 samples, ahead of
  // the output, so the fade starts up to a block after the call. The other
  // voice of the bus plays on.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    SoLoud::handle busHandle = e.s.play(bus);
    SoLoud::handle h = bus.play(src, 1.0f);
    bus.play(src, 1.0f);
    const float L = e.mix(6).back() / 2;
    e.s.setPauseWithFade(h, true, fade);
    std::vector<float> out = e.mix(fadeSamples / 512 + 3);
    size_t first = 0;
    while (first < out.size() && out[first] >= 2 * L - 1e-6) first++;
    CHECK(first <= 512, "the fade starts %zu samples after the call", first);
    double err = 0;
    for (size_t n = first; n < out.size(); n++) {
      const size_t i = n - first;
      const double want =
          L + (i + 1 >= fadeSamples ? 0.0 : L * (1.0 - (i + 1.0) / fadeSamples));
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(err <= 1e-5, "under a bus the fade to a pause is off its line by %g",
          err);
    CHECK(e.s.getPause(h) && e.s.getFadeOutTimeLeft(h) == 0,
          "under a bus the voice is not paused");
    e.s.setPauseWithFade(h, false, fade);
    out = e.mix(fadeSamples / 512 + 4);
    CHECK(std::fabs(out.back() - 2 * L) <= 1e-5,
          "under a bus the voice did not come back: %g of %g", out.back(),
          2 * L);
    // One sample may step: the first of a voice that goes back in the mix is
    // 0 (see fadeInError).
    double step = 0;
    for (size_t n = 1; n < out.size(); n++)
      step = std::max(step, (double)std::fabs(out[n] - out[n - 1]));
    CHECK(step <= 2.0 * L / fadeSamples + 1e-6,
          "under a bus the fade in stepped by %g", step);
    e.s.stop(busHandle);
  }
}

void hold() {
  const unsigned int fadeSamples = 1500;
  const double fade = (double)fadeSamples / kRate;
  const unsigned int longSamples = 4000;
  const double longFade = (double)longSamples / kRate;
  const unsigned int holdSamples = (unsigned int)(
      SoLoud::AudioSourceInstance::DECLICK_HOLD_TIME * kRate);
  const unsigned int releaseSamples = (unsigned int)(
      SoLoud::AudioSourceInstance::DECLICK_RELEASE_TIME * kRate);

  // Out, silence while the voice plays on, and back in.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.fadeOutAndHold(h, fade);
    CHECK(!e.s.getPause(h), "a held voice reads as paused");
    CHECK(e.s.getFadeOutTimeLeft(h) > 0, "no fade out is running");
    std::vector<float> out = e.mix(fadeSamples / 512 + 1);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "the fade out is off its line by %g",
          fadeError(out, L, fadeSamples));
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "the fade out is not over");
    const double position = e.s.getStreamPosition(h);
    out = e.mix(4);
    CHECK(maxStep(out, 0) == 0, "a held voice sounds");
    CHECK(e.s.getStreamPosition(h) > position, "a held voice does not play");
    e.s.fadeIn(h, fade);
    out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples) <= 1e-5,
          "the fade in is off its line by %g",
          fadeInError(out, L, fadeSamples));
    CHECK(std::fabs(e.s.getVolume(h) - 1.0f) < 1e-6f,
          "the fades moved the volume to %g", e.s.getVolume(h));
  }
  // Nobody fades the voice back in: it comes back by itself.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.fadeOutAndHold(h, fade);
    const std::vector<float> out =
        e.mix((fadeSamples + holdSamples + releaseSamples) / 512 + 2);
    bool silent = true;
    for (size_t n = fadeSamples; n < fadeSamples + holdSamples; n++)
      if (out[n] != 0) silent = false;
    CHECK(silent, "the voice sounds during its hold");
    CHECK(out[fadeSamples + holdSamples] > 0,
          "the voice does not come back after %u samples of hold",
          holdSamples);
    CHECK(maxStep(std::vector<float>(out.begin() + fadeSamples, out.end()),
                  0) <= L / releaseSamples + 1e-6,
          "coming back, it stepped");
    CHECK(std::fabs(out.back() - L) <= 1e-6,
          "it did not come back to its level: %g of %g", out.back(), L);
  }
  // A fade in before silence is reached turns the fade back.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.fadeOutAndHold(h, longFade);
    std::vector<float> out = e.mix(2);
    e.s.fadeIn(h, longFade);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "the fade out is still running");
    const std::vector<float> more = e.mix(4);
    out.insert(out.end(), more.begin(), more.end());
    CHECK(maxStep(out, L) <= L / longSamples + 1e-6,
          "a fade out turned back stepped by %g", maxStep(out, L));
    CHECK(std::fabs(out.back() - L) <= 1e-6, "the level did not come back");
  }
  // A fade out during the fade in turns it back, from where it is.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.fadeOutAndHold(h, fade);
    e.mix(4);
    e.s.fadeIn(h, longFade);
    std::vector<float> out = e.mix(2);
    e.s.fadeOutAndHold(h, longFade);
    const double left = e.s.getFadeOutTimeLeft(h);
    CHECK(std::fabs(left - 1024.0 / kRate) <= 2.0 / kRate,
          "from a quarter of the level, the fade out takes %g s", left);
    const std::vector<float> more = e.mix(3);
    out.insert(out.end(), more.begin(), more.end());
    CHECK(maxStep(out, 0) <= L / longSamples + 1e-6,
          "a fade in turned back stepped by %g", maxStep(out, 0));
    CHECK(out.back() == 0, "it did not reach silence");
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "the fade out is not over");
  }
  // A second hold while the voice is held waits again from then.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.fadeOutAndHold(h, fade);
    e.mix(3 + holdSamples / 512 / 2);
    e.s.fadeOutAndHold(h, fade);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "a held voice fades again");
    const std::vector<float> out = e.mix(holdSamples / 512 * 3 / 4);
    CHECK(maxStep(out, 0) == 0,
          "the second hold did not start the wait again");
  }
  // A paused voice has nothing to fade out; the fade in is set for when it
  // resumes, with or without a fade of its own.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.setPause(h, true);
    e.mix(1);
    e.s.fadeOutAndHold(h, fade);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "a paused voice fades out");
    e.s.fadeIn(h, fade);
    std::vector<float> out = e.mix(2);
    CHECK(maxStep(out, 0) == 0, "a paused voice sounds");
    e.s.setPause(h, false);
    out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples, 1) <= 1e-5,
          "resumed after a seek, the fade in is off its line by %g",
          fadeInError(out, L, fadeSamples, 1));
  }
  // A voice fading to its pause: the pause is kept, with the nearest end,
  // and the fade in leaves it alone until the voice is paused.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.setPauseWithFade(h, true, longFade);
    e.s.fadeOutAndHold(h, fade);
    CHECK(e.s.getPause(h), "the hold took the pause away");
    CHECK(e.s.getFadeOutTimeLeft(h) > 0 &&
              e.s.getFadeOutTimeLeft(h) <= fade + 1e-9,
          "the pause ends in %g s, the seek asked for %g",
          e.s.getFadeOutTimeLeft(h), fade);
    e.s.fadeIn(h, fade);
    CHECK(e.s.getPause(h) && e.s.getFadeOutTimeLeft(h) > 0,
          "the fade in took the pause away");
    e.mix(fadeSamples / 512 + 2);
    const double position = e.s.getStreamPosition(h);
    const std::vector<float> out = e.mix(2);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0 && e.s.getPause(h) &&
              e.s.getStreamPosition(h) == position && maxStep(out, 0) == 0,
          "the voice was not paused at the end of its fade");
  }
  // A stop, or a pause, of a voice held in silence has nothing to fade.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.fadeOutAndHold(h, fade);
    e.mix(4);
    e.s.stopWithFade(h, 1.0);
    e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(h), "a held voice waits for its stop");

    start(e, src, h);
    e.s.fadeOutAndHold(h, fade);
    e.mix(4);
    e.s.setPauseWithFade(h, true, 1.0);
    const double position = e.s.getStreamPosition(h);
    e.mix(2);
    CHECK(e.s.getPause(h) && e.s.getStreamPosition(h) == position,
          "a held voice waits for its pause");
    e.s.setPauseWithFade(h, false, fade);
    const std::vector<float> out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples, 1) <= 1e-5,
          "resumed, the fade in is off its line by %g",
          fadeInError(out, L, fadeSamples, 1));
  }
  // A voice that is being stopped is left to end.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.stopWithFade(h, 1000.0 / kRate);
    e.s.fadeOutAndHold(h, longFade);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "a stopping voice is held");
    e.mix(1);
    e.s.fadeIn(h, longFade);
    e.mix(2);
    CHECK(!e.s.isValidVoiceHandle(h),
          "the halves of a seek kept a voice that was stopping");
  }
  // The seek itself says when the voice has ended: the mix can end it after
  // the caller has last looked. A voice group without voices has none to move,
  // which is not an error.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    const SoLoud::handle group = e.s.createVoiceGroup();
    e.s.addVoiceToGroup(group, h);
    CHECK(e.s.seek(h, 1) == SoLoud::SO_NO_ERROR, "a voice was not moved");
    CHECK(e.s.seek(group, 2) == SoLoud::SO_NO_ERROR, "a group was not moved");
    e.s.stop(h);
    CHECK(e.s.seek(h, 3) == SoLoud::INVALID_PARAMETER,
          "a voice that has ended reads as moved");
    CHECK(e.s.seek(group, 3) == SoLoud::SO_NO_ERROR,
          "a group whose voices have ended cannot be moved");
    e.s.destroyVoiceGroup(group);
  }
  // A voice that is not heard is left alone, and plays on at its gain.
  for (int setLater = 0; setLater < 2; setLater++) {
    Engine e(512, 2);
    DcSource src;
    SoLoud::handle h = e.s.play(src, setLater ? 1.0f : 0.0f);
    e.mix(4);
    e.s.setVolume(h, 0.0f);
    e.mix(4);
    e.s.fadeOutAndHold(h, fade);
    CHECK(e.s.getFadeOutTimeLeft(h) == 0, "a silent voice fades out (%d)",
          setLater);
    e.s.fadeIn(h, fade);
    e.s.setVolume(h, 1.0f);
    const std::vector<float> out = e.mix(3);
    CHECK(out.back() > 0.1f, "a voice that was silent stays silent");
  }
  // A voice group.
  {
    Engine e;
    DcSource src;
    SoLoud::handle a = e.s.play(src, 0.5f);
    SoLoud::handle b = e.s.play(src, 0.5f);
    const float L = e.mix(4).back();
    const SoLoud::handle group = e.s.createVoiceGroup();
    e.s.addVoiceToGroup(group, a);
    e.s.addVoiceToGroup(group, b);
    e.s.fadeOutAndHold(group, fade);
    CHECK(e.s.getFadeOutTimeLeft(group) > 0, "the group does not fade");
    std::vector<float> out = e.mix(fadeSamples / 512 + 1);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "the fade out of a group is off its line by %g",
          fadeError(out, L, fadeSamples));
    CHECK(e.s.getFadeOutTimeLeft(group) == 0, "the group still fades");
    e.s.fadeIn(group, fade);
    out = e.mix(fadeSamples / 512 + 2);
    CHECK(fadeInError(out, L, fadeSamples) <= 1e-5,
          "the fade in of a group is off its line by %g",
          fadeInError(out, L, fadeSamples));
    e.s.destroyVoiceGroup(group);
  }
}

/// The first index from [from] on where [out] leaves [level], or its size.
size_t leaves(const std::vector<float> &out, float level, size_t from = 0) {
  size_t n = from;
  while (n < out.size() && std::fabs(out[n] - level) <= 1e-6) n++;
  return n;
}

void gap() {
  // The frames of a gap fade at the rate of these tests.
  const unsigned int N = (unsigned int)(
      SoLoud::AudioSourceInstance::GAP_FADE_TIME * kRate + 0.5);

  // The data runs out in the middle of a block: the last frames fade out.
  // More data arrives: it fades in.
  for (unsigned int channels : {1u, 2u}) {
    Engine e(512, channels);
    GapSource src(true, channels);
    src.feed.available = 4 * 512 + 300;
    e.s.play(src);
    std::vector<float> out = e.mix(8, channels - 1);
    // The level of the voice: a stereo source keeps it, a mono one in a
    // mono engine too.
    const float L = out[1024];
    CHECK(L > 0.1f, "%u channels: the voice is not heard (%g)", channels, L);
    const size_t down = leaves(out, L, 1024);
    CHECK(down < out.size(), "%u channels: the data never ran out", channels);
    double err = 0;
    for (size_t n = down; n < out.size(); n++) {
      const size_t i = n - down;
      const double want = i < N ? L * (double)(N - i) / (N + 1) : 0.0;
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(err <= 1e-5,
          "%u channels: the fade before the gap is off its line by %g",
          channels, err);
    CHECK(std::fabs(out.back()) <= 1e-7, "%u channels: the gap is not silent",
          channels);

    src.feed.available += 8 * 512;
    out = e.mix(4, channels - 1);
    const size_t up = leaves(out, 0.0f);
    CHECK(up < 512, "%u channels: the data came back %zu samples late",
          channels, up);
    err = 0;
    for (size_t n = up; n < out.size(); n++) {
      const size_t i = n - up;
      const double want = i < N ? L * (double)(i + 1) / (N + 1) : L;
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(err <= 1e-5,
          "%u channels: the fade after the gap is off its line by %g",
          channels, err);
  }

  // Three frames are left when the data runs out: they are what fades.
  {
    Engine e;
    GapSource src;
    src.feed.available = 4 * 512 + 3;
    e.s.play(src);
    const std::vector<float> out = e.mix(6);
    const float L = out[1024];
    const size_t down = leaves(out, L, 1024);
    CHECK(down + 4 < out.size(), "the data never ran out");
    if (down + 4 < out.size()) {
      CHECK(std::fabs(out[down] - L * 3 / 4) <= 1e-6 &&
                std::fabs(out[down + 1] - L * 2 / 4) <= 1e-6 &&
                std::fabs(out[down + 2] - L * 1 / 4) <= 1e-6 &&
                std::fabs(out[down + 3]) <= 1e-7,
            "the last three frames are %g %g %g %g of the level",
            out[down] / L, out[down + 1] / L, out[down + 2] / L,
            out[down + 3] / L);
    }
  }

  // The data runs out at the end of a block: nothing told the source that
  // those were its last frames, so they are not touched (no fade out can be
  // made). What comes after the gap still fades in.
  {
    Engine e;
    GapSource src;
    src.feed.available = 4 * 512;
    e.s.play(src);
    std::vector<float> out = e.mix(6);
    const float L = out[1024];
    const size_t down = leaves(out, L, 1024);
    CHECK(down < out.size() && std::fabs(out[down]) <= 1e-7,
          "a block that was whole was changed: %g after the level",
          down < out.size() ? out[down] : -1.0f);
    src.feed.available += 8 * 512;
    out = e.mix(4);
    const size_t up = leaves(out, 0.0f);
    double err = 0;
    for (size_t n = up; n < out.size(); n++) {
      const size_t i = n - up;
      const double want = i < N ? L * (double)(i + 1) / (N + 1) : L;
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(up < 512 && err <= 1e-5,
          "the fade after a gap at the end of a block is off its line by %g",
          err);
  }

  // The first data of a voice that started with none is not faded in: it is
  // the start of the sound.
  {
    Engine e;
    GapSource src;
    e.s.play(src);
    std::vector<float> out = e.mix(3);
    CHECK(maxStep(out, 0.0f) <= 1e-7, "a voice with no data is heard");
    src.feed.available = 8 * 512;
    out = e.mix(3);
    const size_t up = leaves(out, 0.0f);
    CHECK(up + 1 < out.size() && out[up + 1] == out.back() && out.back() > 0.1f,
          "the start of the sound is faded in: %g then %g of %g",
          up < out.size() ? out[up] : -1.0f,
          up + 1 < out.size() ? out[up + 1] : -1.0f, out.back());
  }

  // The real end of the data is not a gap: the last frames keep their
  // level.
  {
    Engine e;
    GapSource src;
    src.feed.available = 4 * 512 + 300;
    src.feed.complete = true;
    SoLoud::handle h = e.s.play(src);
    const std::vector<float> out = e.mix(8);
    const float L = out[1024];
    const size_t down = leaves(out, L, 1024);
    CHECK(down < out.size() && std::fabs(out[down]) <= 1e-7,
          "the end of the sound is faded: %g after the level",
          down < out.size() ? out[down] : -1.0f);
    CHECK(!e.s.isValidVoiceHandle(h), "the voice did not end");
  }

  // A source that does not ask for it is left as it is.
  {
    Engine e;
    GapSource src(false);
    src.feed.available = 4 * 512 + 300;
    e.s.play(src);
    std::vector<float> out = e.mix(8);
    const float L = out[1024];
    const size_t down = leaves(out, L, 1024);
    CHECK(down < out.size() && std::fabs(out[down]) <= 1e-7,
          "a source that does not fade its gaps was faded out");
    src.feed.available += 8 * 512;
    out = e.mix(4);
    const size_t up = leaves(out, 0.0f);
    CHECK(up + 1 < out.size() && out[up + 1] == out.back(),
          "a source that does not fade its gaps was faded in");
  }

  // Data that arrives a little at a time, less than the voice plays: every
  // block ends in a gap. The fades follow one another and nothing steps by
  // more than a fade of 100 frames does.
  {
    Engine e;
    GapSource src;
    src.feed.available = 4 * 512 + 300;
    e.s.play(src);
    std::vector<float> out = e.mix(8);
    const float L = out[1024];
    double step = 0;
    float last = 0;
    float highest = 0;
    for (int i = 0; i < 12; i++) {
      src.feed.available += 100;
      out = e.mix(1);
      step = std::max(step, maxStep(out, last));
      last = out.back();
      for (float x : out) highest = std::max(highest, x);
    }
    CHECK(step <= L / 101 + 1e-6,
          "data that trickles in steps by %g of the level", step / L);
    CHECK(highest > 0 && highest <= L + 1e-6,
          "data that trickles in reaches %g of the level", highest / L);
  }

  // Half the rate: the fade lasts as long, so twice the output samples.
  {
    Engine e;
    GapSource src(true, 1, kRate / 2.0f);
    src.feed.available = 4 * 512 + 300;
    e.s.play(src);
    std::vector<float> out = e.mix(16);
    const float L = out[1024];
    const size_t down = leaves(out, L, 1024);
    size_t silent = down;
    while (silent < out.size() && std::fabs(out[silent]) > 1e-7) silent++;
    CHECK(silent < out.size() && silent - down >= 2 * (N / 2) - 4 &&
              silent - down <= 2 * (N / 2) + 4,
          "at half the rate the fade lasts %zu samples, not about %u",
          silent - down, 2 * (N / 2));
    CHECK(maxStep(std::vector<float>(out.begin() + down, out.end()), L) <=
              L / (N / 2) + 1e-6,
          "at half the rate the fade steps");
  }

  // Silence that the source gives in place of its audio and counts as read
  // (mGapSilence) is a gap too: nothing can fade what came before it, but
  // what follows fades in, from its first frame.
  {
    Engine e;
    GapSource src;
    src.feed.available = 100 * 512;
    e.s.play(src);
    std::vector<float> out = e.mix(4);
    const float L = out.back();
    src.feed.silentReads = 3;
    out = e.mix(8);
    const size_t down = leaves(out, L);
    const size_t up = leaves(out, 0.0f, down);
    CHECK(down < out.size() && up < out.size() && up - down == 3 * 512,
          "the silence lasts %zu samples, not %u", up - down, 3 * 512);
    double err = 0;
    for (size_t n = up; n < out.size(); n++) {
      const size_t i = n - up;
      const double want = i < N ? L * (double)(i + 1) / (N + 1) : L;
      err = std::max(err, std::fabs(out[n] - want));
    }
    CHECK(err <= 1e-5,
          "the fade after silence counted as read is off its line by %g", err);
  }

  // Four times the rate: the fade in is longer than one read of the source
  // and goes on over the next ones, without starting again.
  {
    Engine e;
    GapSource src(true, 1, kRate * 4.0f);
    src.feed.available = 40 * 512 + 300;
    e.s.play(src);
    std::vector<float> out = e.mix(16);
    const float L = out[1024];
    CHECK(std::fabs(out.back()) <= 1e-7, "the data never ran out");
    src.feed.available += 200 * 512;
    out = e.mix(4);
    const size_t up = leaves(out, 0.0f);
    size_t full = up;
    while (full < out.size() && out[full] < L - 1e-6) full++;
    bool rises = true;
    for (size_t n = up + 1; n < out.size(); n++)
      if (out[n] < out[n - 1] - 1e-6) rises = false;
    CHECK(rises, "at four times the rate the fade in goes back down");
    CHECK(full < out.size() && full - up >= N - 4 && full - up <= N + 4,
          "at four times the rate the fade in lasts %zu samples, not about %u",
          full - up, N);
  }
}

void virtualVoices() {
  const unsigned int N = (unsigned int)(
      SoLoud::AudioSourceInstance::VIRTUAL_FADE_TIME * kRate);

  // Two places in the mix. A louder voice takes the place of the quieter of
  // two, which is cut; when the louder one ends, the quieter comes back and
  // fades in.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(2);
    e.s.play(src, 0.4f);
    SoLoud::handle b = e.s.play(src, 0.3f);
    const float unit = e.mix(4).back() / 0.7f;  // the output of volume 1
    SoLoud::handle c = e.s.play(src, 0.5f);
    std::vector<float> out = e.mix(4);
    CHECK(std::fabs(out.back() - unit * 0.9f) <= 1e-5,
          "the quieter voice was not taken out of the mix: %g of %g",
          out.back(), unit * 0.9f);
    e.s.stop(c);
    out = e.mix(4);
    std::vector<float> back(out.size());
    for (size_t n = 0; n < out.size(); n++) back[n] = out[n] - unit * 0.4f;
    CHECK(fadeInError(back, unit * 0.3f, N, 1) <= 1e-5,
          "the voice that comes back is off the line of its fade in by %g "
          "(its second sample is %g of its level)",
          fadeInError(back, unit * 0.3f, N, 1), back[1] / (unit * 0.3f));
    CHECK(e.s.isValidVoiceHandle(b), "the voice that came back ended");

    // And again: every time it comes back.
    c = e.s.play(src, 0.5f);
    e.mix(4);
    e.s.stop(c);
    out = e.mix(4);
    for (size_t n = 0; n < out.size(); n++) back[n] = out[n] - unit * 0.4f;
    CHECK(fadeInError(back, unit * 0.3f, N, 1) <= 1e-5,
          "the second time it is off the line of its fade in by %g",
          fadeInError(back, unit * 0.3f, N, 1));
  }

  // A voice that never had a place starts at its level when it gets one:
  // that is the start of the sound.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(1);
    SoLoud::handle a = e.s.play(src, 0.5f);
    const float unit = e.mix(4).back() / 0.5f;
    e.s.play(src, 0.3f);
    e.mix(4);
    e.s.stop(a);
    const std::vector<float> out = e.mix(2);
    CHECK(std::fabs(out[1] - unit * 0.3f) <= 1e-5,
          "a voice that starts when it gets a place fades in: %g of its level",
          out[1] / (unit * 0.3f));
  }

  // A voice that was taken out of the mix and then paused: its resume has
  // no fade, as that of any paused voice.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(1);
    SoLoud::handle b = e.s.play(src, 0.3f);
    const float unit = e.mix(4).back() / 0.3f;
    SoLoud::handle c = e.s.play(src, 0.5f);
    e.mix(4);
    e.s.setPause(b, true);
    e.s.stop(c);
    e.mix(2);
    e.s.setPause(b, false);
    const std::vector<float> out = e.mix(2);
    CHECK(std::fabs(out[1] - unit * 0.3f) <= 1e-5,
          "the resume of a voice that had left the mix fades in: %g of its "
          "level", out[1] / (unit * 0.3f));
  }

  // A voice held in silence for a seek stays silent when it comes back: the
  // fade in is the caller's.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(1);
    SoLoud::handle b = e.s.play(src, 0.3f);
    const float unit = e.mix(4).back() / 0.3f;
    SoLoud::handle c = e.s.play(src, 0.5f);
    e.mix(4);
    e.s.fadeOutAndHold(b, 0.02);
    e.mix(1);
    e.s.stop(c);
    std::vector<float> out = e.mix(4);
    CHECK(maxStep(out, 0.0f) <= 1e-7,
          "a held voice that comes back into the mix is heard (%g)",
          maxStep(out, 0.0f));
    e.s.fadeIn(b, 0.0);
    out = e.mix(2);
    CHECK(std::fabs(out.back() - unit * 0.3f) <= 1e-5,
          "the held voice did not come back: %g of its level",
          out.back() / (unit * 0.3f));
  }
}

}  // namespace

/// Plays [src], mixes two blocks and [in] samples more (a whole block when
/// [in] is 0): the voice is then [in] frames into a block it has read.
/// Returns the output.
std::vector<float> playInto(Engine &e, SoLoud::AudioSource &src,
                            SoLoud::handle &h, unsigned int in,
                            float volume = 1.0f) {
  h = e.s.play(src, volume);
  std::vector<float> out = e.mix(2);
  const std::vector<float> part = e.mix(1, 0, in);
  out.insert(out.end(), part.begin(), part.end());
  return out;
}

/// The largest distance, in frames, of [out] from a count that is at frame
/// [first] with sample [from] and fades in over [fadeSamples] samples from
/// the first sample of [out] (0: no fade). [unit] is the output of a frame.
double countError(const std::vector<float> &out, double unit, double first,
                  unsigned int fadeSamples = 0, size_t from = 0) {
  double err = 0;
  for (size_t n = from; n < out.size(); n++) {
    const double gain =
        fadeSamples == 0 || n + 1 >= fadeSamples ? 1.0
                                                  : (n + 1.0) / fadeSamples;
    const double want = (first + (double)(n - from)) * gain;
    err = std::max(err, std::fabs(out[n] / unit - want));
  }
  return err;
}

void block() {
  const unsigned int N = (unsigned int)(0.01 * kRate);
  // A quarter of a frame: a hole, or the audio of another place, is off by
  // hundreds.
  const double tol = 0.25;

  for (unsigned int in : {0u, 1u, 300u, 511u}) {
    // A paused voice goes on from the frame it stopped at.
    {
      Engine e;
      CountSource src;
      SoLoud::handle h;
      const std::vector<float> out = playInto(e, src, h, in);
      const double unit = (out[900] - out[600]) / 300.0;
      const double heard = out.back() / unit;
      e.s.setPause(h, true);
      e.mix(3);
      e.s.setPause(h, false);
      const std::vector<float> back = e.mix(2);
      CHECK(countError(back, unit, heard + 1) <= tol,
            "%u frames into a block: a resumed voice is %g frames off the "
            "frame after the one it stopped at (%g): it plays %g %g %g",
            in, countError(back, unit, heard + 1), heard, back[0] / unit,
            back[1] / unit, back[2] / unit);
    }

    // And with a fade: the fade in starts with the sound. The voice played
    // on, silent, to the end of the mix call its fade out ended in.
    {
      Engine e;
      CountSource src;
      SoLoud::handle h;
      const std::vector<float> out = playInto(e, src, h, in);
      const double unit = (out[900] - out[600]) / 300.0;
      const double heard = out.back() / unit;
      e.s.setPauseWithFade(h, true, 0.01);
      e.mix(3);
      e.s.setPauseWithFade(h, false, 0.01);
      const std::vector<float> back = e.mix(3);
      CHECK(countError(back, unit, heard + e.block + 1, N) <= tol,
            "%u frames into a block: a voice resumed with a fade is %g "
            "frames off its fade in (sample 100 is frame %g at %g of its "
            "level)",
            in, countError(back, unit, heard + e.block + 1, N),
            back[100] / unit / (101.0 / N),
            back[100] / unit / (heard + e.block + 101));
    }

    // A paused voice whose channel another voice needed lost the rest of
    // its block: it starts the next one when it resumes, with no hole. Its
    // first sample is the empty history of its new channel.
    {
      Engine e;
      CountSource src;
      DcSource other;
      e.s.setMaxActiveVoiceCount(1);
      SoLoud::handle h;
      const std::vector<float> out = playInto(e, src, h, in);
      const double unit = (out[900] - out[600]) / 300.0;
      e.s.setPause(h, true);
      const SoLoud::handle o = e.s.play(other, 0.5f);
      e.mix(2);
      e.s.stop(o);
      e.mix(1);
      e.s.setPause(h, false);
      const std::vector<float> back = e.mix(2);
      const double next = 3.0 * e.block + 1;  // three blocks were read
      CHECK(countError(back, unit, next, 0, 1) <= tol,
            "%u frames into a block: a voice that lost its channel while "
            "paused is %g frames off the start of its next block: it plays "
            "%g %g %g",
            in, countError(back, unit, next, 0, 1), back[1] / unit,
            back[2] / unit, back[3] / unit);
    }

    // A seek is heard from the second sample on. The first is the frame
    // the voice was at (the resampler is one frame behind its source), not
    // one from the end of the block, which it would never have played yet.
    {
      Engine e;
      CountSource src;
      SoLoud::handle h;
      const std::vector<float> out = playInto(e, src, h, in);
      const double unit = (out[900] - out[600]) / 300.0;
      const double heard = out.back() / unit;
      const double to = 20000;
      e.s.seek(h, to / kRate);
      const std::vector<float> back = e.mix(2);
      CHECK(std::fabs(back[0] / unit - (heard + 1)) <= tol,
            "%u frames into a block: the first sample after a seek is frame "
            "%g, the voice was at frame %g",
            in, back[0] / unit, heard + 1);
      CHECK(countError(back, unit, to + 1, 0, 1) <= tol,
            "%u frames into a block: after a seek the voice is %g frames "
            "off its new place: it plays %g %g %g",
            in, countError(back, unit, to + 1, 0, 1), back[1] / unit,
            back[2] / unit, back[3] / unit);
    }

    // A paused voice that is moved starts from silence at its new place
    // when it resumes: nothing of the block it had is heard.
    {
      Engine e;
      CountSource src;
      SoLoud::handle h;
      const std::vector<float> out = playInto(e, src, h, in);
      const double unit = (out[900] - out[600]) / 300.0;
      const double to = 20000;
      e.s.setPause(h, true);
      e.mix(2);
      e.s.seek(h, to / kRate);
      e.s.setPause(h, false);
      const std::vector<float> back = e.mix(2);
      CHECK(std::fabs(back[0]) <= 1e-9 &&
                countError(back, unit, to + 1, 0, 1) <= tol,
            "%u frames into a block: a paused voice that was moved resumes "
            "%g frames off its new place: it plays %g %g %g",
            in, countError(back, unit, to + 1, 0, 1), back[0] / unit,
            back[1] / unit, back[2] / unit);
    }

    // A seek with a fade: only the new place fades in.
    {
      Engine e;
      CountSource src;
      SoLoud::handle h;
      const std::vector<float> out = playInto(e, src, h, in);
      const double unit = (out[900] - out[600]) / 300.0;
      const double to = 20000;
      e.s.fadeOutAndHold(h, 0.01);
      e.mix(1);
      e.s.seek(h, to / kRate);
      e.s.fadeIn(h, 0.01);
      const std::vector<float> back = e.mix(3);
      double err = 0;
      for (size_t n = 1; n < back.size(); n++) {
        const double gain = n + 1 >= N ? 1.0 : (n + 1.0) / N;
        err = std::max(err, std::fabs(back[n] / unit - (to + n) * gain));
      }
      CHECK(err <= tol,
            "%u frames into a block: after a seek with a fade the voice is "
            "%g frames off the fade in of its new place (sample 100 is "
            "frame %g)",
            in, err, back[100] / unit / (101.0 / N));
    }

    // A voice that the voice limit took out of the mix fades in from its
    // first sample when it comes back.
    {
      Engine e;
      DcSource src;
      e.s.setMaxActiveVoiceCount(1);
      SoLoud::handle b;
      const float level = playInto(e, src, b, in, 0.3f).back();
      const SoLoud::handle c = e.s.play(src, 0.5f);
      e.mix(2);
      e.s.stop(c);
      const std::vector<float> back = e.mix(2);
      const unsigned int V = (unsigned int)(
          SoLoud::AudioSourceInstance::VIRTUAL_FADE_TIME * kRate);
      CHECK(fadeInError(back, level, V, 1) <= 1e-5,
            "%u frames into a block: the voice that comes back into the "
            "mix is off the line of its fade in by %g (sample 100 is at "
            "%g of its level)",
            in, fadeInError(back, level, V, 1), back[100] / level);
    }
  }

  // The channel a new voice takes is that of a voice that loses nothing
  // with it (one paused at the end of its block), before that of one paused
  // in the middle of a block, which goes on from its frame.
  {
    Engine e;
    CountSource src;
    DcSource other;
    e.s.setMaxActiveVoiceCount(2);
    SoLoud::handle h;
    const std::vector<float> out = playInto(e, src, h, 300);
    const double unit = (out[900] - out[600]) / 300.0;
    const double heard = out.back() / unit;
    e.s.setPause(h, true);
    const SoLoud::handle atBlockEnd = e.s.play(other, 0.5f);
    e.mix(2);
    e.s.setPause(atBlockEnd, true);
    e.mix(1);
    const SoLoud::handle third = e.s.play(other, 0.5f);
    e.mix(2);
    e.s.stop(third);
    e.mix(1);
    e.s.setPause(h, false);
    const std::vector<float> back = e.mix(2);
    CHECK(countError(back, unit, heard + 1) <= tol,
          "a new voice took the channel of the voice paused in the middle "
          "of a block: resumed, it is %g frames off the frame after the "
          "one it stopped at (%g): it plays %g %g %g",
          countError(back, unit, heard + 1), heard, back[0] / unit,
          back[1] / unit, back[2] / unit);
  }

  // Two voices that start together while two paused ones hold both
  // channels each take one of them.
  {
    Engine e;
    DcSource src;
    e.s.setMaxActiveVoiceCount(2);
    SoLoud::handle a, b;
    const float unit = playInto(e, src, a, 300, 0.2f).back() / 0.2f;
    b = e.s.play(src, 0.2f);
    e.mix(1, 0, 300);
    e.s.setPause(a, true);
    e.s.setPause(b, true);
    e.mix(1);
    e.s.play(src, 0.3f);
    e.s.play(src, 0.4f);
    const std::vector<float> both = e.mix(4);
    CHECK(std::fabs(both.back() - unit * 0.7f) <= 1e-5,
          "two voices that take the channels of two paused ones are not "
          "both heard: %g of %g",
          both.back(), unit * 0.7f);
    e.s.setPause(a, false);
    e.s.setPause(b, false);
    e.mix(1);
    CHECK(e.s.getActiveVoiceCount() == 2,
          "%u voices are mixed with two channels", e.s.getActiveVoiceCount());
  }
}

void stopAll() {
  const unsigned int fadeSamples = 1500;
  const double fade = (double)fadeSamples / kRate;
  const unsigned int calls = fadeSamples / 512 + 1;

  // Every voice fades over the same samples, then the mixer ends them.
  {
    Engine e;
    DcSource a, b;
    const SoLoud::handle h1 = e.s.play(a, 1.0f);
    const SoLoud::handle h2 = e.s.play(b, 0.5f);
    const SoLoud::handle h3 = e.s.play(a, 0.25f);
    const float L = e.mix(4).back();
    e.s.stopAllWithFade(fade);
    CHECK(e.s.isValidVoiceHandle(h1) && e.s.isValidVoiceHandle(h2) &&
              e.s.isValidVoiceHandle(h3),
          "stopAllWithFade: a voice ended at the start of the fade");
    std::vector<float> out = e.mix(calls);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "stopAllWithFade: three voices are off the fade by %g",
          fadeError(out, L, fadeSamples));
    out = e.mix(1);
    CHECK(e.s.getVoiceCount() == 0,
          "stopAllWithFade: %u voices are left after the fade",
          e.s.getVoiceCount());
    CHECK(maxStep(out, 0) == 0, "stopAllWithFade: sound after the fade");
  }
  // It is stopWithFade() on each voice: the same samples.
  {
    Engine one, each;
    DcSource a, b;
    one.s.play(a, 1.0f);
    one.s.play(b, 0.3f);
    const SoLoud::handle h1 = each.s.play(a, 1.0f);
    const SoLoud::handle h2 = each.s.play(b, 0.3f);
    one.mix(4);
    each.mix(4);
    one.s.stopAllWithFade(fade);
    each.s.stopWithFade(h1, fade);
    each.s.stopWithFade(h2, fade);
    const std::vector<float> x = one.mix(calls + 1);
    const std::vector<float> y = each.mix(calls + 1);
    double diff = 0;
    for (size_t n = 0; n < x.size(); n++)
      diff = std::max(diff, (double)std::fabs(x[n] - y[n]));
    CHECK(diff == 0, "stopAllWithFade differs from stopWithFade by %g", diff);
  }
  // A voice that is not heard has nothing to fade: it ends at once.
  {
    Engine e;
    DcSource a;
    const SoLoud::handle heard = e.s.play(a, 1.0f);
    const SoLoud::handle paused = e.s.play(a, 1.0f, 0.0f, true);
    const SoLoud::handle silent = e.s.play(a, 0.0f);
    const float L = e.mix(4).back();
    e.s.stopAllWithFade(fade);
    CHECK(!e.s.isValidVoiceHandle(paused),
          "stopAllWithFade: a paused voice waits for a fade");
    CHECK(!e.s.isValidVoiceHandle(silent),
          "stopAllWithFade: a voice at volume 0 waits for a fade");
    CHECK(e.s.isValidVoiceHandle(heard),
          "stopAllWithFade: the voice that is heard was cut");
    const std::vector<float> out = e.mix(calls);
    CHECK(fadeError(out, L, fadeSamples) <= 1e-5,
          "stopAllWithFade: the heard voice is off the fade by %g",
          fadeError(out, L, fadeSamples));
  }
  // No fade: stopAll().
  for (double t : {0.0, -1.0}) {
    Engine e;
    DcSource a;
    e.s.play(a, 1.0f);
    e.s.play(a, 1.0f);
    e.mix(4);
    e.s.stopAllWithFade(t);
    CHECK(e.s.getVoiceCount() == 0,
          "stopAllWithFade(%g) left %u voices", t, e.s.getVoiceCount());
    CHECK(maxStep(e.mix(1), 0) == 0, "stopAllWithFade(%g): sound after it", t);
  }
  // A bus and the voices that play through it all fade: the output goes to
  // silence without a step, and nothing is left.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    const SoLoud::handle busHandle = e.s.play(bus);
    bus.play(src, 1.0f);
    bus.play(src, 1.0f);
    e.s.play(src, 0.5f);
    const float L = e.mix(6).back();
    e.s.stopAllWithFade(fade);
    const std::vector<float> out = e.mix(calls + 2);
    // The steepest part: the bus and its voices fade together.
    CHECK(maxStep(out, L) <= 2.5 * L / fadeSamples,
          "stopAllWithFade with a bus: a step of %g (level %g)",
          maxStep(out, L), L);
    CHECK(out.back() == 0, "stopAllWithFade with a bus: %g at the end",
          out.back());
    CHECK(!e.s.isValidVoiceHandle(busHandle) && e.s.getVoiceCount() == 0,
          "stopAllWithFade with a bus: %u voices are left",
          e.s.getVoiceCount());
  }
  // A voice that is already ending sooner keeps its end.
  {
    Engine e;
    DcSource a;
    const SoLoud::handle soon = e.s.play(a, 1.0f);
    const float L = e.mix(4).back();
    e.s.stopWithFade(soon, 300.0 / kRate);
    e.s.stopAllWithFade(fade);
    const std::vector<float> out = e.mix(2);
    CHECK(fadeError(out, L, 300) <= 1e-5,
          "stopAllWithFade made a nearer stop later (off by %g)",
          fadeError(out, L, 300));
  }

  // stopAudioSourceWithFade: the voices of that sound, and only them.
  {
    Engine e;
    DcSource a, b;
    const SoLoud::handle a1 = e.s.play(a, 1.0f);
    const SoLoud::handle a2 = e.s.play(a, 0.5f);
    const SoLoud::handle other = e.s.play(b, 0.25f);
    const float L = e.mix(4).back();
    const float Lb = L * 0.25f / 1.75f;
    e.s.stopAudioSourceWithFade(a, fade);
    CHECK(e.s.isValidVoiceHandle(a1) && e.s.isValidVoiceHandle(a2),
          "stopAudioSourceWithFade: a voice ended at the start of the fade");
    std::vector<float> out = e.mix(calls);
    for (float &x : out) x -= Lb;
    CHECK(fadeError(out, L - Lb, fadeSamples) <= 1e-5,
          "stopAudioSourceWithFade: the sound is off the fade by %g",
          fadeError(out, L - Lb, fadeSamples));
    out = e.mix(1);
    CHECK(!e.s.isValidVoiceHandle(a1) && !e.s.isValidVoiceHandle(a2),
          "stopAudioSourceWithFade: its voices did not end after the fade");
    CHECK(e.s.isValidVoiceHandle(other),
          "stopAudioSourceWithFade ended a voice of another sound");
    CHECK(std::fabs(out.back() - Lb) <= 1e-6 && maxStep(out, Lb) <= 1e-6,
          "stopAudioSourceWithFade: the other sound moved (%g, was %g)",
          out.back(), Lb);
    // The sound can be played again.
    const SoLoud::handle again = e.s.play(a, 1.0f);
    e.mix(2);
    CHECK(e.s.isValidVoiceHandle(again),
          "the sound cannot be played after stopAudioSourceWithFade");
  }
  // A voice of the sound that is not heard ends at once.
  {
    Engine e;
    DcSource a;
    const SoLoud::handle heard = e.s.play(a, 1.0f);
    const SoLoud::handle paused = e.s.play(a, 1.0f, 0.0f, true);
    e.mix(4);
    e.s.stopAudioSourceWithFade(a, fade);
    CHECK(!e.s.isValidVoiceHandle(paused),
          "stopAudioSourceWithFade: a paused voice waits for a fade");
    CHECK(e.s.isValidVoiceHandle(heard),
          "stopAudioSourceWithFade: the voice that is heard was cut");
  }
  // No fade: stopAudioSource().
  for (double t : {0.0, -1.0}) {
    Engine e;
    DcSource a, b;
    const SoLoud::handle ha = e.s.play(a, 1.0f);
    const SoLoud::handle hb = e.s.play(b, 1.0f);
    e.mix(4);
    e.s.stopAudioSourceWithFade(a, t);
    CHECK(!e.s.isValidVoiceHandle(ha),
          "stopAudioSourceWithFade(%g) did not stop at once", t);
    CHECK(e.s.isValidVoiceHandle(hb),
          "stopAudioSourceWithFade(%g) stopped another sound", t);
  }
  // A sound that never played, and one with no voice left: nothing to do.
  {
    Engine e;
    DcSource never, played, other;
    const SoLoud::handle h = e.s.play(played, 1.0f);
    const SoLoud::handle keep = e.s.play(other, 1.0f);
    e.mix(2);
    e.s.stop(h);
    e.s.stopAudioSourceWithFade(never, fade);
    e.s.stopAudioSourceWithFade(played, fade);
    e.mix(calls + 1);
    CHECK(e.s.isValidVoiceHandle(keep),
          "stopAudioSourceWithFade of a sound without voices stopped "
          "another one");
  }
  // An instance that waits in a queue has no gain of its own to fade: it
  // is taken out, as stopAudioSource() does.
  {
    Engine e;
    SoLoud::Queue queue;
    DcSource a;
    queue.setParams((float)kRate, 1);
    e.s.play(queue);
    queue.play(a);
    queue.play(a);
    e.mix(2);
    e.s.stopAudioSourceWithFade(a, fade);
    CHECK(queue.getQueueCount() == 0,
          "stopAudioSourceWithFade left %u instances in a queue",
          queue.getQueueCount());
    e.mix(2);
  }
}

/// The largest distance of [out] from a voice of level [level] that is
/// stopped [stopSamples] samples after the first of [out], with a linear
/// fade over the last [fadeSamples] of them. The fade reaches silence on
/// the last sample before the stop; without one that sample is at [level].
double scheduledError(const std::vector<float> &out, float level,
                      long long stopSamples, long long fadeSamples) {
  double err = 0;
  for (size_t n = 0; n < out.size(); n++) {
    // The samples after this one, before the stop.
    const long long r = stopSamples - 1 - (long long)n;
    double want = level;
    if (r < 0)
      want = 0;
    else if (r < fadeSamples)
      want = level * (double)r / (double)fadeSamples;
    err = std::max(err, std::fabs(out[n] - want));
  }
  return err;
}

void scheduled() {
  struct Case {
    unsigned int bufferSize, mixSize, stopSamples, fadeSamples;
  };
  const Case cases[] = {
      {512, 512, 3000, 882},    // the fade spans two buffers
      {1024, 1024, 3000, 882},
      {2048, 2048, 3000, 882},  // inside one buffer
      {2048, 2048, 5000, 441},
      {512, 512, 6000, 3000},   // several buffers
      {512, 512, 2048, 512},    // the stop on a buffer boundary
      {512, 512, 1536, 1},
      {1024, 300, 3000, 882},   // mix calls smaller than the buffer
      {2048, 441, 4000, 2000},
      {512, 512, 600, 2000},    // the stop is nearer than the fade
      {2048, 2048, 100, 882},
  };
  // scheduleStopAt: an engine time.
  for (const Case &c : cases) {
    Engine e(c.bufferSize);
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    const double fade = (double)c.fadeSamples / kRate;
    e.s.scheduleStopAt(h, e.s.getEngineTime() + (double)c.stopSamples / kRate,
                       fade);
    CHECK(e.s.isValidVoiceHandle(h), "%u/%u/%u/%u: ended at the call",
          c.bufferSize, c.mixSize, c.stopSamples, c.fadeSamples);
    const unsigned int calls = c.stopSamples / c.mixSize + 2;
    const std::vector<float> out = e.mix(calls, 0, c.mixSize);
    const long long fadeSamples =
        c.fadeSamples < c.stopSamples ? c.fadeSamples : c.stopSamples;
    const double err = scheduledError(out, L, c.stopSamples, fadeSamples);
    CHECK(err <= 1e-5,
          "buffer %u, mix %u: a stop in %u samples with a fade of %u is off "
          "by %g",
          c.bufferSize, c.mixSize, c.stopSamples, c.fadeSamples, err);
    CHECK(!e.s.isValidVoiceHandle(h),
          "buffer %u, mix %u, stop %u, fade %u: the voice did not end",
          c.bufferSize, c.mixSize, c.stopSamples, c.fadeSamples);
  }
  // scheduleStop: a time from now. With a fade the voice ends on that
  // sample, where the fade does.
  for (const Case &c : cases) {
    Engine e(c.bufferSize);
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.scheduleStop(h, (double)c.stopSamples / kRate,
                     (double)c.fadeSamples / kRate);
    const unsigned int calls = c.stopSamples / c.mixSize + 2;
    const std::vector<float> out = e.mix(calls, 0, c.mixSize);
    const long long fadeSamples =
        c.fadeSamples < c.stopSamples ? c.fadeSamples : c.stopSamples;
    const double err = scheduledError(out, L, c.stopSamples, fadeSamples);
    CHECK(err <= 1e-5,
          "scheduleStop, buffer %u, mix %u: a stop in %u samples with a fade "
          "of %u is off by %g",
          c.bufferSize, c.mixSize, c.stopSamples, c.fadeSamples, err);
    CHECK(!e.s.isValidVoiceHandle(h),
          "scheduleStop, buffer %u, mix %u, stop %u, fade %u: the voice did "
          "not end",
          c.bufferSize, c.mixSize, c.stopSamples, c.fadeSamples);
  }
  // Without a fade nothing changes: the stop cuts the sound on its sample.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 1000.0 / kRate);
    const std::vector<float> out = e.mix(3);
    CHECK(scheduledError(out, L, 1000, 0) <= 1e-6,
          "a stop without a fade is off by %g",
          scheduledError(out, L, 1000, 0));
  }
  // Every channel fades.
  for (unsigned int c = 0; c < 2; c++) {
    Engine e(512, 2);
    DcSource stereo(2);
    const SoLoud::handle h = e.s.play(stereo, 1.0f);
    const float L = e.mix(4, c).back();
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 1500.0 / kRate, 700.0 / kRate);
    const std::vector<float> out = e.mix(4, c);
    CHECK(L > 0.1f, "channel %u is silent", c);
    CHECK(scheduledError(out, L, 1500, 700) <= 1e-5,
          "channel %u of a stereo source is off the fade by %g", c,
          scheduledError(out, L, 1500, 700));
  }
  // The fade is not in the volume, and a setVolume() during it neither
  // cancels it nor steps.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h, 0.8f);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 4096.0 / kRate, 4096.0 / kRate);
    std::vector<float> out = e.mix(4);
    CHECK(std::fabs(e.s.getVolume(h) - 0.8f) < 1e-6f,
          "the fade moved the volume to %g", e.s.getVolume(h));
    e.s.setVolume(h, 0.4f);
    const std::vector<float> more = e.mix(5);
    const float before = out.back();
    out.insert(out.end(), more.begin(), more.end());
    // The volume moves over one buffer: half the level in 512 samples,
    // under a fade that goes on to silence.
    CHECK(maxStep(more, before) <= L / 512.0 + L / 4096.0 + 1e-6,
          "setVolume() during the fade: a step of %g", maxStep(more, before));
    CHECK(out[4096] == 0 && !e.s.isValidVoiceHandle(h),
          "setVolume() during the fade moved the stop");
  }
  // A paused voice keeps its stop for when it resumes, and its fade with
  // it: the samples it plays are the same.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 3072.0 / kRate, 1024.0 / kRate);
    std::vector<float> out = e.mix(1);
    e.s.setPause(h, true);
    const std::vector<float> paused = e.mix(8);
    CHECK(maxStep(paused, 0) == 0 && paused[0] == 0, "a paused voice sounds");
    CHECK(e.s.isValidVoiceHandle(h), "the stop did not wait for the pause");
    e.s.setPause(h, false);
    const std::vector<float> more = e.mix(6);
    out.insert(out.end(), more.begin(), more.end());
    // The first sample after a resume is the empty history of the
    // resampler (see fadeInError()).
    out[512] = L;
    CHECK(scheduledError(out, L, 3072, 1024) <= 1e-5,
          "a pause before the fade put it off by %g",
          scheduledError(out, L, 3072, 1024));
    CHECK(!e.s.isValidVoiceHandle(h), "the voice did not end after a pause");
  }
  // A stop scheduled again while its fade runs: the new fade starts from
  // full level, and the sound comes back to it without a step.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 2048.0 / kRate, 2048.0 / kRate);
    std::vector<float> out = e.mix(2);  // half of the fade
    CHECK(std::fabs(out.back() - L / 2) < L * 0.01, "half a fade is at %g",
          out.back());
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 8192.0 / kRate, 1024.0 / kRate);
    const std::vector<float> more = e.mix(17);
    // The way back takes DECLICK_RELEASE_TIME for a whole gain: half of it.
    const double back = SoLoud::AudioSourceInstance::DECLICK_RELEASE_TIME * kRate;
    CHECK(maxStep(more, out.back()) <= L / back * 1.05 + L / 1024.0,
          "a stop scheduled again during its fade: a step of %g",
          maxStep(more, out.back()));
    CHECK(std::fabs(more[1024] - L) <= 1e-5, "the sound did not come back: %g",
          more[1024]);
    std::vector<float> tail(more.begin() + 4096, more.end());
    CHECK(scheduledError(tail, L, 4096, 1024) <= 1e-5,
          "the fade of the new stop is off by %g",
          scheduledError(tail, L, 4096, 1024));
    CHECK(!e.s.isValidVoiceHandle(h), "the voice did not end at its new stop");
  }
  // A stop of scheduleStop() without a fade is replaced by one with a fade.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.scheduleStop(h, 1000.0 / kRate);
    e.s.scheduleStop(h, 4000.0 / kRate, 500.0 / kRate);
    const std::vector<float> out = e.mix(9);
    CHECK(scheduledError(out, L, 4000, 500) <= 1e-5,
          "a stop with a fade after one without is off by %g",
          scheduledError(out, L, 4000, 500));
  }
  // A scheduleStop() without a fade that comes before a stop with one is
  // the stop it is alone: the fade is of the other stop, not of this one.
  {
    std::vector<float> alone, both;
    for (const bool withFade : {false, true}) {
      Engine e;
      DcSource src;
      SoLoud::handle h;
      start(e, src, h);
      if (withFade)
        e.s.scheduleStopAt(h, e.s.getEngineTime() + 6000.0 / kRate,
                           3000.0 / kRate);
      e.s.scheduleStop(h, 700.0 / kRate);
      (withFade ? both : alone) = e.mix(6);
      CHECK(!e.s.isValidVoiceHandle(h), "the voice did not end (%d)", withFade);
    }
    double diff = 0;
    for (size_t n = 0; n < alone.size(); n++)
      diff = std::max(diff, (double)std::fabs(alone[n] - both[n]));
    CHECK(diff <= 1e-6,
          "a stop without a fade took the fade of a later one: off by %g",
          diff);
  }
  // A stop() with a fade before the scheduled one: the nearer end wins and
  // nothing steps.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    const float L = start(e, src, h);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 4000.0 / kRate, 1000.0 / kRate);
    e.mix(1);
    e.s.stopWithFade(h, 600.0 / kRate);
    const std::vector<float> out = e.mix(3);
    CHECK(fadeError(out, L, 600) <= 1e-5,
          "stopWithFade before a scheduled stop is off by %g",
          fadeError(out, L, 600));
    CHECK(!e.s.isValidVoiceHandle(h), "the voice outlived stopWithFade");
  }
  // A voice under a bus: the bus is mixed in blocks of 512 samples, ahead
  // of the output, so the stop is up to a block early. The fade is as long
  // and as straight.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    e.s.play(bus);
    const SoLoud::handle h = bus.play(src, 1.0f);
    const SoLoud::handle other = bus.play(src, 1.0f);
    const float L = e.mix(6).back() / 2;
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 3000.0 / kRate, 1000.0 / kRate);
    std::vector<float> out = e.mix(8);
    for (float &x : out) x -= L;
    size_t end = 0;
    while (end < out.size() && out[end] > 1e-6) end++;
    CHECK(end <= 3000 && end + 512 >= 3000,
          "under a bus the voice is silent from sample %zu", end);
    const std::vector<float> faded(out.begin() + (end > 2000 ? end - 2000 : 0),
                                   out.end());
    CHECK(scheduledError(faded, L, end > 2000 ? 2001 : (long long)end + 1,
                         1000) <= 1e-5,
          "under a bus the fade is off its line by %g",
          scheduledError(faded, L, end > 2000 ? 2001 : (long long)end + 1,
                         1000));
    CHECK(!e.s.isValidVoiceHandle(h), "under a bus the voice did not end");
    CHECK(e.s.isValidVoiceHandle(other), "the other voice of the bus ended");
  }
  // The voice of a bus: everything the bus plays fades.
  {
    Engine e;
    SoLoud::Bus bus;
    DcSource src;
    const SoLoud::handle busHandle = e.s.play(bus);
    bus.play(src, 1.0f);
    bus.play(src, 1.0f);
    const float L = e.mix(6).back();
    e.s.scheduleStopAt(busHandle, e.s.getEngineTime() + 3000.0 / kRate,
                       1000.0 / kRate);
    const std::vector<float> out = e.mix(7);
    CHECK(scheduledError(out, L, 3000, 1000) <= 1e-5,
          "the fade of a bus is off its line by %g",
          scheduledError(out, L, 3000, 1000));
    CHECK(!e.s.isValidVoiceHandle(busHandle), "the bus voice did not end");
  }
  // A voice group: each of its voices.
  {
    Engine e;
    DcSource src;
    const SoLoud::handle a = e.s.play(src, 1.0f);
    const SoLoud::handle b = e.s.play(src, 0.5f);
    const SoLoud::handle group = e.s.createVoiceGroup();
    e.s.addVoiceToGroup(group, a);
    e.s.addVoiceToGroup(group, b);
    const float L = e.mix(4).back();
    e.s.scheduleStopAt(group, e.s.getEngineTime() + 2000.0 / kRate,
                       800.0 / kRate);
    const std::vector<float> out = e.mix(5);
    CHECK(scheduledError(out, L, 2000, 800) <= 1e-5,
          "the fade of a voice group is off by %g",
          scheduledError(out, L, 2000, 800));
    CHECK(!e.s.isValidVoiceHandle(a) && !e.s.isValidVoiceHandle(b),
          "a voice of the group did not end");
    e.s.destroyVoiceGroup(group);
  }
  // A time that has passed stops at once; a negative fade is none.
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    start(e, src, h);
    e.s.scheduleStopAt(h, e.s.getEngineTime() - 1.0, 1000.0 / kRate);
    CHECK(!e.s.isValidVoiceHandle(h), "a stop in the past waits for a fade");
    const float L = start(e, src, h);
    e.s.scheduleStopAt(h, e.s.getEngineTime() + 1000.0 / kRate, -1.0);
    const std::vector<float> out = e.mix(3);
    CHECK(scheduledError(out, L, 1000, 0) <= 1e-6,
          "a negative fade is off by %g", scheduledError(out, L, 1000, 0));
  }
}

/// The largest distance of [out] from a voice of level [level] whose first
/// sample is [startAt] and that fades in over [fadeSamples] samples (0: none).
///
/// The sample at [startAt] itself is not compared: the resampler gives a
/// voice that enters the mix an empty history, and its first sample is a
/// zero whatever the gain (see fadeInError).
double fadeInStartError(const std::vector<float> &out, float level,
                        size_t startAt, unsigned int fadeSamples) {
  double err = 0;
  for (size_t n = 0; n < out.size(); n++) {
    if (n == startAt) continue;
    double want = 0;
    if (n > startAt) {
      const double k = (double)(n - startAt) + 1.0;
      want = k >= fadeSamples ? level : level * k / fadeSamples;
    }
    err = std::max(err, std::fabs(out[n] - want));
  }
  return err;
}

/// The index of the first sample of [out] that is not silent, or its size.
size_t firstSound(const std::vector<float> &out) {
  for (size_t n = 0; n < out.size(); n++)
    if (out[n] != 0.0f) return n;
  return out.size();
}

/// The first sample of a voice heard in [out]: the one before its first
/// sound, which is the zero of the resampler (see fadeInStartError).
size_t firstSample(const std::vector<float> &out) {
  const size_t first = firstSound(out);
  return first > 0 && first < out.size() ? first - 1 : first;
}

void fadeInAtStart() {
  // The level of a voice of the source.
  float L = 0;
  {
    Engine e;
    DcSource src;
    SoLoud::handle h;
    L = start(e, src, h);
  }
  struct Case {
    unsigned int bufferSize, mixSize, delaySamples, fadeSamples;
  };
  const Case cases[] = {
      {512, 512, 0, 882},      // from the next buffer, over two
      {512, 512, 1000, 882},   // starts in the middle of a buffer
      {2048, 2048, 3000, 441},
      {1024, 300, 700, 2000},  // mix calls smaller than the buffer
      {512, 512, 100, 1},
      {512, 512, 2048, 5000},  // several buffers
      {2048, 2048, 100, 882},  // inside one buffer
  };
  // playScheduled with a fade in: the fade is counted from the first sample
  // of the voice, not from the call.
  for (const Case &c : cases) {
    Engine e(c.bufferSize);
    DcSource src;
    const double at = e.s.getEngineTime() + (double)c.delaySamples / kRate;
    const SoLoud::handle h =
        e.s.playScheduled(at, src, -1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1,
                          -1, 0.0, (double)c.fadeSamples / kRate);
    CHECK(h != 0, "%u/%u/%u/%u: no voice", c.bufferSize, c.mixSize,
          c.delaySamples, c.fadeSamples);
    CHECK(e.s.getVolume(h) == 1.0f, "%u/%u/%u/%u: the volume is %g",
          c.bufferSize, c.mixSize, c.delaySamples, c.fadeSamples,
          e.s.getVolume(h));
    const unsigned int calls =
        (c.delaySamples + c.fadeSamples) / c.mixSize + 3;
    const std::vector<float> out = e.mix(calls, 0, c.mixSize);
    const double err = fadeInStartError(out, L, c.delaySamples, c.fadeSamples);
    CHECK(err <= 1e-5,
          "buffer %u, mix %u: a start in %u samples with a fade in of %u is "
          "off by %g",
          c.bufferSize, c.mixSize, c.delaySamples, c.fadeSamples, err);
    CHECK(e.s.getVolume(h) == 1.0f, "%u/%u/%u/%u: the volume after is %g",
          c.bufferSize, c.mixSize, c.delaySamples, c.fadeSamples,
          e.s.getVolume(h));
  }
  // Without a fade in the voice starts at its level.
  {
    Engine e;
    DcSource src;
    e.s.playScheduled(e.s.getEngineTime() + 1000.0 / kRate, src);
    const std::vector<float> out = e.mix(4);
    CHECK(fadeInStartError(out, L, 1000, 0) <= 1e-6,
          "a start without a fade in is off by %g",
          fadeInStartError(out, L, 1000, 0));
  }
  // The fade is not the volume: a volume set during it is kept, and the
  // voice ends at that volume.
  {
    Engine e;
    DcSource src;
    const SoLoud::handle h = e.s.playScheduled(
        0.0, src, -1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1, 0.0,
        2000.0 / kRate);
    std::vector<float> out = e.mix(1);
    CHECK(e.s.getVolume(h) == 1.0f, "the volume during the fade in is %g",
          e.s.getVolume(h));
    e.s.setVolume(h, 0.5f);
    const float before = out.back();
    out = e.mix(6);
    CHECK(e.s.getVolume(h) == 0.5f, "the volume set during the fade in is %g",
          e.s.getVolume(h));
    CHECK(std::fabs(out.back() - L * 0.5f) < 1e-5,
          "the voice ends at the volume set during the fade in (%g, want %g)",
          out.back(), L * 0.5f);
    CHECK(maxStep(out, before) < 2.0 * L / 2000.0,
          "a volume set during the fade in makes a step of %g",
          maxStep(out, before));
  }
  // A voice created paused and given a fade in before it is resumed: what
  // play() does. It fades in from its first sample.
  for (unsigned int fadeSamples : {441u, 882u, 3000u}) {
    Engine e;
    DcSource src;
    const SoLoud::handle h = e.s.play(src, -1.0f, 0.0f, true);
    e.s.fadeIn(h, (double)fadeSamples / kRate);
    e.s.setPause(h, false);
    const std::vector<float> out = e.mix(fadeSamples / 512 + 3);
    CHECK(fadeInStartError(out, L, 0, fadeSamples) <= 1e-5,
          "a voice resumed right after it was created paused with a fade in "
          "of %u is off by %g",
          fadeSamples, fadeInStartError(out, L, 0, fadeSamples));
  }
  // The same voice left paused: the fade in waits for the resume, with or
  // without a fade there.
  {
    Engine e;
    DcSource src;
    const SoLoud::handle h = e.s.play(src, -1.0f, 0.0f, true);
    e.s.fadeIn(h, 882.0 / kRate);
    std::vector<float> out = e.mix(3);
    CHECK(firstSound(out) == out.size(), "a paused voice is heard");
    e.s.setPause(h, false);
    out = e.mix(4);
    CHECK(fadeInStartError(out, L, 0, 882) <= 1e-5,
          "the fade in of a voice created paused, at its resume, is off by %g",
          fadeInStartError(out, L, 0, 882));
  }
  // Through a bus: the voice starts with a block of the bus, and fades in
  // from its first sample.
  {
    Engine e;
    SoLoud::Bus bus;
    e.s.play(bus);
    e.mix(2);
    DcSource src;
    const SoLoud::handle h = bus.playScheduled(
        e.s.getEngineTime() + 1000.0 / kRate, src, 1.0f, 0.0f, 1.0f, false,
        0.0, 0.0, -1, -1, 0.0, 882.0 / kRate);
    CHECK(h != 0, "bus: no voice");
    const std::vector<float> out = e.mix(8);
    const size_t first = firstSample(out);
    CHECK(first + 512 >= 1000 && first <= 1000 + 512,
          "bus: the voice starts at %zu", first);
    CHECK(fadeInStartError(out, out.back(), first, 882) <= 1e-5,
          "bus: the fade in is off by %g",
          fadeInStartError(out, out.back(), first, 882));
    CHECK(out.back() > 0.1f, "bus: the voice is heard (%g)", out.back());
  }
  // A 3d voice through a bus.
  {
    Engine e;
    SoLoud::Bus bus;
    e.s.play(bus);
    e.mix(2);
    DcSource src;
    const SoLoud::handle h = bus.play3dScheduled(
        e.s.getEngineTime() + 1000.0 / kRate, src, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 1.0f, false, 0.0, 0.0, -1, -1, 0.0, 882.0 / kRate);
    CHECK(h != 0, "3d bus: no voice");
    const std::vector<float> out = e.mix(8);
    const size_t first = firstSample(out);
    CHECK(first + 512 >= 1000 && first <= 1000 + 512,
          "3d bus: the voice starts at %zu", first);
    CHECK(fadeInStartError(out, out.back(), first, 882) <= 1e-5,
          "3d bus: the fade in is off by %g",
          fadeInStartError(out, out.back(), first, 882));
    CHECK(out.back() > 0.1f, "3d bus: the voice is heard (%g)", out.back());
  }
  // A 3d voice.
  {
    Engine e;
    DcSource src;
    const SoLoud::handle h = e.s.play3dScheduled(
        e.s.getEngineTime() + 700.0 / kRate, src, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f,
        0.0f, 1.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1, 0.0, 882.0 / kRate);
    CHECK(h != 0, "3d: no voice");
    const std::vector<float> out = e.mix(6);
    CHECK(out.back() > 0.1f, "3d: the voice is heard (%g)", out.back());
    CHECK(fadeInStartError(out, out.back(), 700, 882) <= 1e-5,
          "3d: the fade in is off by %g",
          fadeInStartError(out, out.back(), 700, 882));
  }
  // A fade in and then a stop with a fade: the voice turns back from where
  // it is, with no step.
  {
    Engine e;
    DcSource src;
    const SoLoud::handle h = e.s.playScheduled(
        0.0, src, -1.0f, 0.0f, 0, 1.0f, false, 0.0, 0.0, -1, -1, 0.0,
        2048.0 / kRate);
    std::vector<float> out = e.mix(2);
    const float mid = out.back();
    CHECK(mid > 0.25f * L && mid < 0.75f * L, "half way in (%g)", mid);
    e.s.stopWithFade(h, 2048.0 / kRate);
    out = e.mix(6);
    CHECK(maxStep(out, mid) < 2.0 * L / 2048.0,
          "a stop with a fade during the fade in makes a step of %g",
          maxStep(out, mid));
    CHECK(!e.s.isValidVoiceHandle(h), "the voice did not end");
  }
}

int main(int argc, char **argv) {
  ctest::parseArgs(argc, argv);
  if (ctest::selected("duration")) duration();
  if (ctest::selected("channels")) channels();
  if (ctest::selected("volume")) volume();
  if (ctest::selected("voice_limit")) voiceLimit();
  if (ctest::selected("not_mixed")) notMixed();
  if (ctest::selected("bus")) bus();
  if (ctest::selected("pause")) pauseWithFade();
  if (ctest::selected("hold")) hold();
  if (ctest::selected("gap")) gap();
  if (ctest::selected("virtual")) virtualVoices();
  if (ctest::selected("block")) block();
  if (ctest::selected("stop_all")) stopAll();
  if (ctest::selected("scheduled")) scheduled();
  if (ctest::selected("fade_in")) fadeInAtStart();
  return ctest::summary("declick_test");
}
