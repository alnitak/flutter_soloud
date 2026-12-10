// Standalone native tests for the declick gain of a voice
// (AudioSourceInstance::mDeclickGain, a flutter_soloud local patch in the
// SoLoud core) and for Soloud::stopWithFade, which fades a voice out with it
// before the mixer ends the voice, mixed through the engine with the null
// backend.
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
//               of the voice of a bus fades everything the bus plays.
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

}  // namespace

int main(int argc, char **argv) {
  ctest::parseArgs(argc, argv);
  if (ctest::selected("duration")) duration();
  if (ctest::selected("channels")) channels();
  if (ctest::selected("volume")) volume();
  if (ctest::selected("voice_limit")) voiceLimit();
  if (ctest::selected("not_mixed")) notMixed();
  if (ctest::selected("bus")) bus();
  return ctest::summary("declick_test");
}
