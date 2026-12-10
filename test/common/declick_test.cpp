// Standalone native tests for the declick gain of a voice
// (AudioSourceInstance::mDeclickGain, a flutter_soloud local patch in the
// SoLoud core) and for what fades a voice with it: Soloud::stopWithFade
// (out, then the mixer ends the voice), Soloud::setPauseWithFade (out, then
// the mixer pauses it; in when it resumes) and the two halves of a seek with
// a fade, Soloud::fadeOutAndHold and Soloud::fadeIn. Mixed through the
// engine with the null backend.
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
//               stop.
//
// No audio device and no assets are used.
//
//   ./test/common/declick_test.sh [--asan] [--strict] [case]

#include "soloud.h"
#include "soloud_bus.h"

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

}  // namespace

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
  return ctest::summary("declick_test");
}
