// Standalone tests of the fade of a filter: the crossfade between what goes
// into a filter and what comes out of it that adds or removes the filter
// without a click (FilterInstance::mFadeGain, a flutter_soloud local patch
// in the SoLoud core), through the plugin's Filters class
// (src/filters/filters.cpp), the layer bindings.cpp uses for
// addFilterWithFade / fadeOutFilter / getFilterFadeOutState, on a real engine
// with SoLoud's null driver.
//
// A constant (DC) source and a custom filter that multiplies by a constant
// make the output a known level with and without the filter, so the fade can
// be read sample by sample: sample n of a fade of N samples from the level A
// to the level B is A + (B - A) * (n + 1) / N.
//
//   - fade: in every scope (global, bus, sound) a filter added with a fade
//     reaches its level over the fade time, to the sample, with whole and
//     partial mix buffers, and so does a filter that fades out; a filter
//     that has faded out is no longer run and its removal changes nothing;
//     the fade lasts its time, not a number of source samples, for a sound
//     at another sample rate;
//   - no fade: with 0 the filter is there, or gone, with the next sample;
//   - turn back: a fade out turned back by adding the filter again, and a
//     fade in turned into a fade out, go on from where they are;
//   - new voices: a voice of a sound that starts while the filter fades out
//     does not have it, and gets it if the fade out is turned back; one that
//     starts while the filter fades in has it from its first sample;
//   - not mixed: the fade of a paused voice, of a bus that does not play or
//     of a sound that has no voice is not waited for;
//   - parameters: the fade does not touch the filter's "wet" parameter;
//   - stack: only the filter that fades changes, and a move keeps its fade;
//   - again: a custom filter added again after its fade out is heard;
//   - built-in: stock filters with state fade in and out and end at the
//     unfiltered sound;
//   - render-ahead ring: a fade of a sound's filter is mixed again as it was
//     when another voice starts and the window is re-mixed, and a global
//     filter fades with the frames the device reads.
//
//   ./test/common/filter_fade_test.sh [--asan|--tsan] [--strict]

#include "active_sound.h"
#include "filters/custom_filter.h"
#include "filters/filters.h"
#include "synth/custom_source.h"

#include "../support/robustness_checks.h"

#include <algorithm>
#include <cmath>
#include <memory>
#include <vector>

namespace {

constexpr unsigned int kRate = 48000;
constexpr unsigned int kBlock = 512;
constexpr float kLevel = 0.5f;
constexpr float kMul = 0.2f;
enum Scope { kSound = 0, kBus = 1, kGlobal = 2 };
const char *kScopeName[] = {"sound", "bus", "global"};

// ---- a DC source ----------------------------------------------------------
unsigned int dcSource(float *buf, unsigned int samples, unsigned int stride,
                      unsigned int channels, float, double, double, uint32_t *,
                      void *) {
  for (unsigned int c = 0; c < channels; ++c)
    for (unsigned int i = 0; i < samples; ++i) buf[c * stride + i] = kLevel;
  return samples;
}

// ---- a DC source a rollback of the render-ahead ring can restore ----------
// (a custom source keeps its state in its callback, and a voice of one is
// never mixed again).
class DcInstance final : public SoLoud::AudioSourceInstance {
 public:
  unsigned int getAudio(float *buf, unsigned int samples,
                        unsigned int stride) override {
    for (unsigned int c = 0; c < mChannels; ++c)
      for (unsigned int i = 0; i < samples; ++i) buf[c * stride + i] = kLevel;
    return samples;
  }
  bool hasEnded() override { return false; }
  SoLoud::SourceStateSnapshot *captureSourceState() override {
    return new SoLoud::SourceStateSnapshot();
  }
  void restoreSourceState(SoLoud::SourceStateSnapshot *) override {}
};

class DcSource final : public SoLoud::AudioSource {
 public:
  DcSource() {
    mBaseSamplerate = (float)kRate;
    mChannels = 2;
  }
  ~DcSource() override { stop(); }
  SoLoud::AudioSourceInstance *createInstance() override {
    return new DcInstance();
  }
};

// ---- a filter callback that multiplies ------------------------------------
struct Slot {
  float mul = kMul;
  int calls = 0;
};

void callback(float *buf, unsigned int samples, unsigned int stride,
              unsigned int channels, float, double, const float *, uint64_t,
              unsigned int, void *ud) {
  auto *s = static_cast<Slot *>(ud);
  if (s == nullptr) return;
  s->calls++;
  for (unsigned int c = 0; c < channels; ++c)
    for (unsigned int i = 0; i < samples; ++i) buf[c * stride + i] *= s->mul;
}

// ---- the rig: engine, a sound with its Filters, a bus with its Filters ----
struct Rig {
  explicit Rig(bool ring = false, unsigned int soundRate = kRate) {
    if (ring) soloud.setRenderAheadConfig(128, 2048);
    const SoLoud::result r =
        soloud.init(0, SoLoud::Soloud::NULLDRIVER, kRate, kBlock, 2);
    CHECK(r == SoLoud::SO_NO_ERROR, "engine init (%d)", r);
    global = std::make_unique<Filters>(&soloud, nullptr, nullptr);
    if (ring)
      sound.sound = std::make_unique<DcSource>();
    else
      sound.sound = std::make_unique<SoLoud::CustomAudioSource>(
          soundRate, 2, dcSource, nullptr, nullptr, false);
    sound.soundType = TYPE_CUSTOM_SOURCE;
    sound.soundHash = 1;
    sound.filters = std::make_unique<Filters>(&soloud, &sound, nullptr);
    other = std::make_unique<DcSource>();
    bus = std::make_unique<BusData>(1, &soloud);
  }
  ~Rig() {
    soloud.stopAll();
    sound.handle.clear();
    soloud.deinit();
  }
  Filters &filters(Scope s) {
    return s == kSound ? *sound.filters
                       : (s == kBus ? bus->filters : *global);
  }
  // The sound plays on the bus, the bus on the engine, as the plugin does.
  SoLoud::handle play() {
    if (bus->handle == 0) bus->handle = soloud.play(bus->bus);
    SoLoud::handle h = bus->bus.play(*sound.sound);
    sound.handle.push_back({h, 0.0, false});
    return h;
  }
  void stopSound() {
    sound.sound->stop();
    sound.handle.clear();
  }
  SoLoud::handle handleFor(Scope s) const {
    return s == kSound ? (sound.handle.empty() ? 0 : sound.handle[0].handle)
                       : (s == kBus ? bus->handle : 0);
  }
  /// Mixes [frames] frames, [size] at a time, and returns the left channel.
  std::vector<float> render(unsigned int frames, unsigned int size = kBlock) {
    std::vector<float> out;
    std::vector<float> buf(size * 2);
    while (out.size() < frames) {
      soloud.mix(buf.data(), size);
      for (unsigned int i = 0; i < size; ++i) out.push_back(buf[i * 2]);
    }
    return out;
  }
  /// What the device would play next from the ring, the left channel. With
  /// [device] the frames go through what the device callback does to them
  /// (the global filters).
  std::vector<float> readRing(unsigned int frames, bool device = false) {
    std::vector<float> out;
    std::vector<float> buf(128 * 2);
    while (out.size() < frames) {
      unsigned int got = 0;
      if (device) {
        got = soloud.readRenderRingForDevice_internal(buf.data(), 128);
      } else {
        soloud.renderRingTopUp_internal();
        got = soloud.mRenderRing.read(buf.data(), 128);
      }
      if (got == 0) break;
      for (unsigned int i = 0; i < got; ++i) out.push_back(buf[i * 2]);
    }
    return out;
  }
  /// The level the output settles at.
  float settle() { return render(4 * kBlock).back(); }

  SoLoud::Soloud soloud;
  std::unique_ptr<Filters> global;
  ActiveSound sound;
  std::unique_ptr<SoLoud::AudioSource> other;
  std::unique_ptr<BusData> bus;
};

/// Gives customFilterId [id] of [scope] the callback of [slot].
void configure(Rig &rig, Scope scope, int id, Slot &slot) {
  SoLoud::CustomFilter *cf = rig.filters(scope).getOrCreateCustomFilter(id);
  if (cf == nullptr) return;
  rig.soloud.lockAudioMutex_internal();
  rig.soloud.lockGlobalFilters_internal();
  cf->setCallback(callback, &slot, 1);
  rig.soloud.unlockGlobalFilters_internal();
  rig.soloud.unlockAudioMutex_internal();
}

/// Configures customFilterId [id] of [scope] with [slot] and adds it with a
/// fade of [fade] seconds.
PlayerErrors add(Rig &rig, Scope scope, int id, Slot &slot, double fade,
                 int position = -1) {
  configure(rig, scope, id, slot);
  return rig.filters(scope).addFilter(CustomFilter, id, position, fade);
}

/// The index of the first sample of [out] that is not [level], or its size.
size_t firstChange(const std::vector<float> &out, float level,
                   float eps = 1e-6f) {
  for (size_t n = 0; n < out.size(); ++n)
    if (std::fabs(out[n] - level) > eps) return n;
  return out.size();
}

/// The largest distance of [out], from [start] on, from a linear fade of
/// [samples] samples from the level [from] to the level [to] whose first
/// sample is [start].
double fadeError(const std::vector<float> &out, size_t start, float from,
                 float to, unsigned int samples) {
  double err = 0;
  for (size_t n = start; n < out.size(); ++n) {
    const double k = (double)(n - start) + 1.0;
    const double want = k >= samples ? to : from + (to - from) * k / samples;
    err = std::max(err, std::fabs(out[n] - want));
  }
  return err;
}

/// The largest difference between two samples of [out] that follow each
/// other, and of its first one from [before].
double maxStep(const std::vector<float> &out, float before) {
  double step = 0;
  float last = before;
  for (float v : out) {
    step = std::max(step, (double)std::fabs(v - last));
    last = v;
  }
  return step;
}

double maxDistance(const std::vector<float> &out, float level) {
  double d = 0;
  for (float v : out) d = std::max(d, (double)std::fabs(v - level));
  return d;
}

bool finite(const std::vector<float> &out) {
  for (float v : out)
    if (!std::isfinite(v)) return false;
  return true;
}

constexpr double kTol = 2e-6;

void testFade() {
  std::printf("fade in and out\n");
  const unsigned int sizes[] = {kBlock, 128};
  for (int s = 0; s < 3; ++s) {
    for (unsigned int size : sizes) {
      const Scope scope = Scope(s);
      char name[64];
      std::snprintf(name, sizeof name, "%s, mix of %u", kScopeName[s], size);
      Rig rig;
      Filters &f = rig.filters(scope);
      rig.play();
      const float dry = rig.settle();
      const float wet = dry * kMul;
      CHECK(dry > 0.1f, "%s: the sound is heard (%g)", name, dry);
      // A sound and a bus give their filters the blocks of 512 frames the
      // mixer reads from them: the fade starts with the next block. What
      // they give then goes through the resampler of their voice, which
      // rounds the two ends of the ramp: the fade is read within a sample
      // and a half of the line. The global filters run on the output.
      const size_t latest = scope == kGlobal ? 0 : 2 * kBlock + 4;
      const unsigned int samples = 2400; // 50 ms
      const double tol =
          scope == kGlobal ? kTol : 1.5 * (dry - wet) / samples;

      Slot slot;
      CHECK(add(rig, scope, 0, slot, 0.05) == noError, "%s: add", name);
      CHECK(f.isFilterActive(CustomFilter, 0) == 0, "%s: active", name);
      CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::notFadingOut,
            "%s: a filter that fades in is not fading out", name);
      std::vector<float> out = rig.render(8 * kBlock, size);
      size_t start = firstChange(out, dry);
      CHECK(start <= latest, "%s: the fade in starts at %zu", name, start);
      CHECK(fadeError(out, start, dry, wet, samples) < tol,
            "%s: the fade in is off by %g", name,
            fadeError(out, start, dry, wet, samples));
      CHECK(std::fabs(out[start] - dry) < 2.0 * (dry - wet) / samples,
            "%s: the fade in starts from the unfiltered sound (%g, %g)", name,
            out[start], dry);

      CHECK(f.fadeOutFilter(CustomFilter, 0, 0.05) == noError,
            "%s: fade out", name);
      CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadingOut,
            "%s: fading out", name);
      CHECK(f.isFilterActive(CustomFilter, 0) == 0,
            "%s: still active while it fades out", name);
      out = rig.render(8 * kBlock, size);
      start = firstChange(out, wet);
      CHECK(start <= latest, "%s: the fade out starts at %zu", name, start);
      CHECK(fadeError(out, start, wet, dry, samples) < tol,
            "%s: the fade out is off by %g", name,
            fadeError(out, start, wet, dry, samples));
      CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
            "%s: faded out", name);
      CHECK(f.isFilterActive(CustomFilter, 0) == 0,
            "%s: still active when it has faded out", name);

      // Not run any more, and its removal is not heard.
      const int calls = slot.calls;
      out = rig.render(4 * kBlock, size);
      CHECK(slot.calls == calls, "%s: a filter that has faded out is not run "
                                 "(%d calls)",
            name, slot.calls - calls);
      CHECK(f.removeFilter(CustomFilter, 0), "%s: remove", name);
      CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::notFadingOut,
            "%s: a removed filter is not fading out", name);
      out = rig.render(4 * kBlock, size);
      CHECK(maxDistance(out, dry) < kTol, "%s: the removal changes nothing "
                                          "(%g)",
            name, maxDistance(out, dry));
    }
  }
}

void testFadeAtAnotherSampleRate() {
  std::printf("the fade of a sound at another sample rate\n");
  // The filters of a voice run on its source frames, 24000 a second here:
  // the fade must last its time in the output all the same.
  Rig rig(false, kRate / 2);
  Filters &f = rig.filters(kSound);
  rig.play();
  const float dry = rig.settle();
  const float wet = dry * kMul;
  const unsigned int samples = 4800; // 100 ms of output
  Slot slot;
  CHECK(add(rig, kSound, 0, slot, 0.1) == noError, "add");
  std::vector<float> out = rig.render(16 * kBlock);
  const size_t start = firstChange(out, dry);
  CHECK(start <= 4 * kBlock, "the fade in starts at %zu", start);
  // Resampled: the ends of the ramp are rounded by one source frame.
  const double tol = 3.0 * (dry - wet) / samples;
  size_t end = start;
  while (end < out.size() && std::fabs(out[end] - wet) > 1e-6f) end++;
  CHECK(end - start + 2 >= samples && end - start <= samples + 2,
        "the fade in lasts %zu samples, not %u", end - start, samples);
  CHECK(fadeError(out, start, dry, wet, (unsigned int)(end - start)) < tol,
        "the fade in is off by %g",
        fadeError(out, start, dry, wet, (unsigned int)(end - start)));
  CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out");
  out = rig.render(16 * kBlock);
  const size_t outStart = firstChange(out, wet);
  size_t outEnd = outStart;
  while (outEnd < out.size() && std::fabs(out[outEnd] - dry) > 1e-6f) outEnd++;
  CHECK(outEnd - outStart + 2 >= samples && outEnd - outStart <= samples + 2,
        "the fade out lasts %zu samples, not %u", outEnd - outStart, samples);
  CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
        "faded out");
}

void testNoFade() {
  std::printf("without a fade\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    rig.play();
    const float dry = rig.settle();
    const float wet = dry * kMul;
    Slot slot;
    CHECK(add(rig, scope, 0, slot, 0.0) == noError, "%s: add", name);
    // The step of a voice's filter goes through the resampler of the
    // voice, which spreads it over a few samples.
    const size_t spread = scope == kGlobal ? 0 : 4;
    std::vector<float> out = rig.render(4 * kBlock);
    size_t start = firstChange(out, dry);
    CHECK(start + spread < out.size() &&
              std::fabs(out[start + spread] - wet) < kTol,
          "%s: the filter is there at once (%g)", name,
          start + spread < out.size() ? out[start + spread] : -1.0f);
    CHECK(maxDistance(
              std::vector<float>(out.begin() + start + spread, out.end()),
              wet) < kTol,
          "%s: and stays", name);
    if (scope == kGlobal)
      CHECK(start == 0, "%s: with the next sample (%zu)", name, start);

    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.0) == noError, "%s: fade out of 0",
          name);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "%s: a fade out of 0 is over at once", name);
    out = rig.render(4 * kBlock);
    start = firstChange(out, wet);
    CHECK(start + spread < out.size() &&
              std::fabs(out[start + spread] - dry) < kTol,
          "%s: the filter is gone at once (%g)", name,
          start + spread < out.size() ? out[start + spread] : -1.0f);
    if (scope == kGlobal)
      CHECK(start == 0, "%s: with the next sample (%zu)", name, start);
    CHECK(f.removeFilter(CustomFilter, 0), "%s: remove", name);

    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == filterNotFound,
          "%s: a filter that is not active cannot fade out", name);
    CHECK(f.fadeOutFilter(EchoFilter, 0, 0.1) == filterNotFound,
          "%s: nor a built-in one", name);
    CHECK(f.getFilterFadeOutState(EchoFilter) == Filters::notFadingOut,
          "%s: a filter that is not active is not fading out", name);
  }
}

void testTurnBack() {
  std::printf("a fade turned back\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    rig.play();
    const float dry = rig.settle();
    const float wet = dry * kMul;
    const double slope = (dry - wet) / 4800.0; // a fade of 100 ms
    Slot slot;
    CHECK(add(rig, scope, 0, slot, 0.0) == noError, "%s: add", name);
    rig.settle();

    // Out for a quarter of the way, then back in.
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "%s: fade out",
          name);
    std::vector<float> out = rig.render(5 * kBlock);
    const float last = out.back();
    CHECK(last > wet + 100 * slope && last < dry - 100 * slope,
          "%s: the fade out is on its way (%g)", name, last);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadingOut,
          "%s: fading out", name);
    CHECK(f.addFilter(CustomFilter, 0, -1, 0.1) == noError,
          "%s: adding a filter that fades out turns it back", name);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::notFadingOut,
          "%s: no longer fading out", name);
    CHECK(f.isFilterActive(CustomFilter, 0) == 0, "%s: still at index 0",
          name);
    out = rig.render(16 * kBlock);
    CHECK(maxStep(out, last) < 1.5 * slope, "%s: it turns back with no step "
                                            "(%g, slope %g)",
          name, maxStep(out, last), slope);
    CHECK(std::fabs(out.back() - wet) < kTol, "%s: and ends filtered (%g)",
          name, out.back());
    // From where it was: less than a whole fade.
    size_t settled = 0;
    while (settled < out.size() && std::fabs(out[settled] - wet) > 1e-6f)
      settled++;
    CHECK(settled < 4800 - 400, "%s: back in %zu samples, less than a whole "
                                "fade",
          name, settled);
    CHECK(f.addFilter(CustomFilter, 0, -1, 0.1) == filterAlreadyAdded,
          "%s: a filter that is there cannot be added again", name);

    // In for a part of the way, then out.
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.0) == noError, "%s: out", name);
    CHECK(f.removeFilter(CustomFilter, 0), "%s: remove", name);
    rig.settle();
    CHECK(add(rig, scope, 0, slot, 0.1) == noError, "%s: add with a fade",
          name);
    out = rig.render(4 * kBlock);
    const float mid = out.back();
    CHECK(mid < dry - 100 * slope && mid > wet + 100 * slope,
          "%s: the fade in is on its way (%g)", name, mid);
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError,
          "%s: fade out during the fade in", name);
    out = rig.render(16 * kBlock);
    CHECK(maxStep(out, mid) < 1.5 * slope, "%s: it turns to a fade out with "
                                           "no step (%g)",
          name, maxStep(out, mid));
    CHECK(std::fabs(out.back() - dry) < kTol, "%s: and ends unfiltered (%g)",
          name, out.back());
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "%s: faded out", name);
  }
}

void testNewVoices() {
  std::printf("voices that start during a fade\n");
  {
    // A voice that starts while the filter fades out does not have it.
    Rig rig;
    Filters &f = rig.filters(kSound);
    Slot slot;
    CHECK(add(rig, kSound, 0, slot, 0.0) == noError, "add");
    rig.play();
    const float wet = rig.settle();
    const float dry = wet / kMul;
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out");
    rig.render(2 * kBlock);
    rig.play();
    std::vector<float> out = rig.render(16 * kBlock);
    CHECK(std::fabs(out.back() - 2 * dry) < 1e-5,
          "the voice started during the fade out is not filtered (%g, two "
          "unfiltered voices are %g)",
          out.back(), 2 * dry);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "faded out");
    const float before = out.back();
    CHECK(f.removeFilter(CustomFilter, 0), "remove");
    out = rig.render(4 * kBlock);
    CHECK(maxStep(out, before) < 1e-5, "the removal is not heard (%g)",
          maxStep(out, before));
  }
  {
    // If the fade out is turned back, it gets the filter with the others.
    Rig rig;
    Filters &f = rig.filters(kSound);
    Slot slot;
    CHECK(add(rig, kSound, 0, slot, 0.0) == noError, "add");
    rig.play();
    const float wet = rig.settle();
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out");
    rig.render(2 * kBlock);
    rig.play();
    rig.render(2 * kBlock);
    CHECK(f.addFilter(CustomFilter, 0, -1, 0.1) == noError, "turned back");
    std::vector<float> out = rig.render(24 * kBlock);
    CHECK(std::fabs(out.back() - 2 * wet) < 1e-5,
          "both voices end filtered (%g, two filtered voices are %g)",
          out.back(), 2 * wet);
    // And a voice that starts now has the filter from its first sample.
    rig.play();
    out = rig.render(8 * kBlock);
    CHECK(std::fabs(out.back() - 3 * wet) < 1e-5,
          "a voice started after the fade out was turned back is filtered "
          "(%g, three filtered voices are %g)",
          out.back(), 3 * wet);
  }
  {
    // A voice that starts while the filter fades in has it at once.
    Rig rig;
    Filters &f = rig.filters(kSound);
    rig.play();
    const float dry = rig.settle();
    const float wet = dry * kMul;
    Slot slot;
    CHECK(add(rig, kSound, 0, slot, 1.0) == noError, "add with a long fade");
    rig.render(2 * kBlock);
    rig.stopSound();
    rig.render(2 * kBlock);
    rig.play();
    std::vector<float> out = rig.render(4 * kBlock);
    CHECK(std::fabs(out.back() - wet) < 1e-5,
          "a voice started during the fade in is filtered at once (%g, want "
          "%g)",
          out.back(), wet);
    (void)f;
  }
}

void testNotMixed() {
  std::printf("voices that are not mixed\n");
  {
    Rig rig;
    Filters &f = rig.filters(kSound);
    Slot slot;
    CHECK(add(rig, kSound, 0, slot, 0.0) == noError, "add");
    const SoLoud::handle h = rig.play();
    rig.settle();
    rig.soloud.setPause(h, true);
    rig.render(2 * kBlock);
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out");
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "the fade of a paused voice is not waited for");
    // A second voice, playing, is waited for.
    rig.play();
    rig.render(kBlock);
    CHECK(f.addFilter(CustomFilter, 0, -1, 0.0) == noError, "back in");
    rig.render(2 * kBlock);
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out again");
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadingOut,
          "the fade of a voice that plays is waited for");
    rig.render(16 * kBlock);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "and ends");
  }
  {
    Rig rig;
    Filters &f = rig.filters(kSound);
    Slot slot;
    CHECK(add(rig, kSound, 0, slot, 0.1) == noError,
          "add with a fade to a sound that does not play");
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out");
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "a sound with no voice has nothing to fade");
  }
  {
    Rig rig;
    Filters &f = rig.filters(kBus);
    Slot slot;
    CHECK(add(rig, kBus, 0, slot, 0.1) == noError,
          "add with a fade to a bus that does not play");
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "fade out");
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "a bus that does not play has nothing to fade");
    // Played now, while its filter is marked as fading out: not filtered.
    rig.play();
    const float level = rig.settle();
    CHECK(f.removeFilter(CustomFilter, 0), "remove");
    std::vector<float> out = rig.render(4 * kBlock);
    CHECK(maxDistance(out, level) < kTol,
          "a bus played while its filter fades out does not have it (%g)",
          maxDistance(out, level));
  }
}

void testParameters() {
  std::printf("the parameters are not touched\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    rig.play();
    rig.settle();
    Slot slot;
    CHECK(add(rig, scope, 0, slot, 0.1) == noError, "%s: add", name);
    const SoLoud::handle h = rig.handleFor(scope);
    float wet = -1.0f;
    rig.render(2 * kBlock);
    CHECK(f.getFilterParams(h, CustomFilter, 0, &wet, 0) == noError &&
              wet == 1.0f,
          "%s: wet is 1 during the fade in (%g)", name, wet);
    rig.render(16 * kBlock);
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "%s: fade out",
          name);
    rig.render(2 * kBlock);
    wet = -1.0f;
    CHECK(f.getFilterParams(h, CustomFilter, 0, &wet, 0) == noError &&
              wet == 1.0f,
          "%s: wet is 1 during the fade out (%g)", name, wet);
    rig.render(16 * kBlock);
    wet = -1.0f;
    CHECK(f.getFilterParams(h, CustomFilter, 0, &wet, 0) == noError &&
              wet == 1.0f,
          "%s: wet is 1 after the fade out (%g)", name, wet);
  }
}

void testStack() {
  std::printf("a filter of a stack\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    rig.play();
    const float dry = rig.settle();
    Slot a, b;
    a.mul = 0.5f;
    b.mul = 0.2f;
    CHECK(add(rig, scope, 0, a, 0.0) == noError, "%s: add a", name);
    CHECK(add(rig, scope, 1, b, 0.0) == noError, "%s: add b", name);
    const float both = rig.settle();
    CHECK(std::fabs(both - dry * 0.1f) < kTol, "%s: both filters (%g)", name,
          both);
    const float onlyB = dry * 0.2f;
    const double slope = (onlyB - both) / 4800.0;

    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.1) == noError, "%s: fade out a",
          name);
    CHECK(f.getFilterFadeOutState(CustomFilter, 1) == Filters::notFadingOut,
          "%s: b is not fading out", name);
    std::vector<float> out = rig.render(4 * kBlock);
    const float mid = out.back();
    CHECK(mid > both + 100 * slope && mid < onlyB - 100 * slope,
          "%s: on its way (%g)", name, mid);
    // A move during the fade keeps it.
    CHECK(f.moveFilter(CustomFilter, 0, 1) == noError, "%s: move a after b",
          name);
    CHECK(f.isFilterActive(CustomFilter, 0) == 1, "%s: a at index 1", name);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadingOut,
          "%s: a still fades out after the move", name);
    const int bCalls = b.calls;
    out = rig.render(16 * kBlock);
    CHECK(maxStep(out, mid) < 1.5 * slope, "%s: the fade goes on with no step "
                                           "(%g)",
          name, maxStep(out, mid));
    CHECK(std::fabs(out.back() - onlyB) < kTol, "%s: only b is left (%g)",
          name, out.back());
    CHECK(b.calls > bCalls, "%s: b runs", name);
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "%s: a has faded out", name);
    CHECK(f.removeFilter(CustomFilter, 0), "%s: remove a", name);
    out = rig.render(4 * kBlock);
    CHECK(maxDistance(out, onlyB) < kTol, "%s: the removal changes nothing "
                                          "(%g)",
          name, maxDistance(out, onlyB));
    CHECK(f.isFilterActive(CustomFilter, 1) == 0, "%s: b at index 0", name);
  }
}

void testAgain() {
  std::printf("a filter added again after its fade out\n");
  Rig rig;
  Filters &f = rig.filters(kSound);
  Slot slot;
  CHECK(add(rig, kSound, 0, slot, 0.0) == noError, "add");
  rig.play();
  const float wet = rig.settle();
  CHECK(f.fadeOutFilter(CustomFilter, 0, 0.05) == noError, "fade out");
  rig.render(8 * kBlock);
  CHECK(f.removeFilter(CustomFilter, 0), "remove");
  rig.stopSound();
  // The custom filter object is kept for the slot: added again, a voice
  // that starts must have it.
  CHECK(add(rig, kSound, 0, slot, 0.0) == noError, "add again");
  rig.play();
  const float again = rig.settle();
  CHECK(std::fabs(again - wet) < kTol,
        "a voice started after the filter was added again is filtered (%g, "
        "want %g)",
        again, wet);

  // A built-in filter is created anew each time.
  CHECK(f.addFilter(LofiFilter, -1, -1, 0.05) == noError, "lofi");
  rig.render(8 * kBlock);
  CHECK(f.fadeOutFilter(LofiFilter, 0, 0.05) == noError, "lofi fade out");
  rig.render(8 * kBlock);
  CHECK(f.getFilterFadeOutState(LofiFilter) == Filters::fadedOut,
        "lofi faded out");
  CHECK(f.removeFilter(LofiFilter), "lofi removed");
  CHECK(f.addFilter(LofiFilter) == noError, "lofi again");
  CHECK(f.getFilterFadeOutState(LofiFilter) == Filters::notFadingOut,
        "lofi is not fading out");
}

void testBuiltins() {
  std::printf("built-in filters\n");
  const FilterType types[] = {BiquadResonantFilter, EchoFilter,
                              FreeverbFilter,       FlangerFilter,
                              BassboostFilter,      PitchShiftFilter,
                              CompressorFilter,     ParametricEQFilter};
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    for (FilterType type : types) {
      char name[64];
      std::snprintf(name, sizeof name, "%s, filter %d", kScopeName[s],
                    (int)type);
      Rig rig;
      Filters &f = rig.filters(scope);
      rig.play();
      const float dry = rig.settle();
      CHECK(f.addFilter(type, -1, -1, 0.05) == noError, "%s: add", name);
      std::vector<float> out = rig.render(16 * kBlock);
      CHECK(finite(out), "%s: finite during the fade in", name);
      const size_t start = firstChange(out, dry, 1e-4f);
      // The first samples of the fade are the unfiltered sound almost alone.
      if (start < out.size())
        CHECK(std::fabs(out[start] - dry) < 0.01f,
              "%s: the fade in starts from the unfiltered sound (%g, %g)",
              name, out[start], dry);
      CHECK(f.fadeOutFilter(type, 0, 0.05) == noError, "%s: fade out", name);
      out = rig.render(16 * kBlock);
      CHECK(finite(out), "%s: finite during the fade out", name);
      CHECK(f.getFilterFadeOutState(type) == Filters::fadedOut,
            "%s: faded out", name);
      CHECK(std::fabs(out.back() - dry) < kTol,
            "%s: ends at the unfiltered sound (%g, %g)", name, out.back(),
            dry);
      const float before = out.back();
      CHECK(f.removeFilter(type), "%s: remove", name);
      out = rig.render(4 * kBlock);
      CHECK(maxStep(out, before) < kTol, "%s: the removal is not heard (%g)",
            name, maxStep(out, before));
    }
  }
}

void testRing() {
  std::printf("render-ahead ring\n");
  {
    // The fade of a sound's filter, and a voice of another sound that
    // starts during it: the window is rolled back and mixed again, with the
    // fade where it was. A custom filter keeps its state in its callback,
    // and a voice that has one is never mixed again: this needs a filter a
    // rollback can restore. A high-pass removes the constant the sound is,
    // so the sound fades to silence with the filter's fade in.
    Rig rig(true);
    CHECK(rig.soloud.isRenderAheadEnabled(), "the ring is on");
    Filters &f = rig.filters(kSound);
    const SoLoud::handle h = rig.play();
    std::vector<float> out = rig.readRing(4096);
    const float dry = out.back();
    const unsigned int samples = 14400; // 300 ms
    const double slope = dry / samples;
    CHECK(f.addFilter(BiquadResonantFilter, -1, -1, 0.3) == noError, "add");
    // Before anything is mixed with it. TYPE is parameter 1, 1 high-pass.
    CHECK(f.setFilterParams(h, BiquadResonantFilter, 1, 1.0f) == noError,
          "high-pass");
    out = rig.readRing(6144);
    const size_t start = firstChange(out, dry, 1e-5f);
    CHECK(start < out.size(), "the fade in is heard");
    const float mid = out.back();
    CHECK(mid < dry - 100 * slope && mid > 100 * slope, "on its way (%g)",
          mid);
    // Another sound starts: it is placed at the playhead, which re-mixes
    // what the ring holds.
    const SoLoud::handle h2 = rig.soloud.playScheduled(0.0, *rig.other);
    CHECK(h2 != 0, "the other sound plays");
    std::vector<float> rest = rig.readRing(16384);
    // Where the other sound comes in, after the crossfade of the rewrite.
    size_t jump = rest.size();
    float last = mid;
    for (size_t n = 0; n < rest.size(); ++n) {
      if (rest[n] - last > 0.02f) {
        jump = n;
        break;
      }
      last = rest[n];
    }
    CHECK(jump < 256, "the other sound starts at the playhead (%zu)", jump);
    // What the other sound adds: all there is when the fade is over.
    const float level2 = rest.back();
    CHECK(level2 > 0.1f, "the other sound is heard (%g)", level2);
    // Without it, the fade goes on as a line down to silence.
    double worst = 0;
    size_t samplesLeft = 0;
    for (size_t n = jump + 64; n < rest.size(); ++n) {
      const float v = rest[n] - level2;
      const float prev = rest[n - 1] - level2;
      worst = std::max(worst, (double)std::fabs(v - prev));
      if (std::fabs(v) > 1e-5f) samplesLeft = n + 1;
    }
    CHECK(worst < 1.5 * slope,
          "the fade goes on with no step after the re-mix (%g, slope %g)",
          worst, slope);
    // The whole fade lasts its time: what was read before, and the rest.
    const size_t total = (6144 - start) + samplesLeft;
    CHECK(total + 8 >= samples && total <= samples + 8,
          "the fade lasts %zu samples, not %u", total, samples);
  }
  {
    // A fade out and, before anything is mixed with it, another sound that
    // starts. The checkpoints the ring holds were taken before the fade: a
    // rollback to one of them would bring the filter back as it was then,
    // on and not fading. The fade marks its voice as changed, so the window
    // is not mixed again from them.
    Rig rig(true);
    Filters &f = rig.filters(kSound);
    const SoLoud::handle h = rig.play();
    std::vector<float> out = rig.readRing(4096);
    const float dry = out.back();
    CHECK(f.addFilter(BiquadResonantFilter, -1, -1, 0) == noError, "add");
    CHECK(f.setFilterParams(h, BiquadResonantFilter, 1, 1.0f) == noError,
          "high-pass");
    out = rig.readRing(8192);
    CHECK(std::fabs(out.back()) < 1e-4f, "the high-pass leaves silence (%g)",
          out.back());
    CHECK(f.fadeOutFilter(BiquadResonantFilter, 0, 0.3) == noError,
          "fade out");
    CHECK(rig.soloud.playScheduled(0.0, *rig.other) != 0,
          "the other sound plays");
    out = rig.readRing(24000);
    CHECK(f.getFilterFadeOutState(BiquadResonantFilter, 0) ==
              Filters::fadedOut,
          "the fade out is over");
    // Both sounds, the first one without its filter.
    CHECK(out.back() > 1.5f * dry,
          "the filter has faded out: %g, one sound is %g", out.back(), dry);
  }
  {
    // A sound scheduled past what the ring holds, and a filter added with a
    // fade before anything is mixed. The mixer reaches the sound, which
    // starts with its filter fading in. Then, with the playhead still
    // before the start of that sound, another sound starts now: the
    // rollback goes back to before the first sound was born and starts it
    // again from the record of its birth, which holds the fade as it was
    // then. The fade starts with the sound, not where the mixer had taken
    // it since.
    Rig rig(true);
    Filters &f = rig.filters(kSound);
    rig.readRing(4096);
    const unsigned int ahead = 1000;
    const unsigned int read = 1500;
    const SoLoud::time at =
        rig.soloud.getEngineTime() + (SoLoud::time)ahead / kRate;
    const SoLoud::handle h = rig.soloud.playScheduled(at, *rig.sound.sound);
    CHECK(h != 0, "the sound is scheduled");
    rig.sound.handle.push_back({h, 0.0, false});
    const unsigned int samples = 14400; // 300 ms
    CHECK(f.addFilter(BiquadResonantFilter, -1, -1, 0.3) == noError, "add");
    CHECK(f.setFilterParams(h, BiquadResonantFilter, 1, 1.0f) == noError,
          "high-pass");
    // The mixer passes the start of the sound: its filter fades in for
    // read - ahead samples. The device is not there yet.
    std::vector<float> out = rig.readRing(read);
    float heard = 0;
    for (float v : out) heard = std::max(heard, std::fabs(v));
    CHECK(heard == 0, "the device has not reached the sound yet (%g)", heard);
    CHECK(rig.soloud.playScheduled(0.0, *rig.other) != 0,
          "the other sound plays");
    out = rig.readRing(20000);
    // The high-pass leaves nothing of the first sound: the other one alone.
    const float level2 = out.back();
    CHECK(level2 > 0.1f, "the other sound is heard (%g)", level2);
    size_t started = out.size();
    size_t born = out.size();
    size_t end = 0;
    for (size_t n = 0; n < out.size(); ++n) {
      if (started == out.size() && out[n] > 0.5f * level2) started = n;
      if (born == out.size() && out[n] > 1.5f * level2) born = n;
      if (std::fabs(out[n] - level2) > 1e-5f) end = n + 1;
    }
    CHECK(started < 256,
          "the other sound starts at the playhead: the window was mixed "
          "again (%zu)",
          started);
    // After the other one, and inside what the ring held at the rollback.
    CHECK(born > started && born < 2048,
          "the first sound starts in the window that was mixed again (%zu)",
          born);
    const size_t total = end - born;
    CHECK(total + 8 >= samples && total <= samples + 8,
          "the fade lasts %zu samples from the start of the sound, not %u",
          total, samples);
  }
  {
    // A global filter runs on what the device reads, after the ring.
    Rig rig(true);
    Filters &f = rig.filters(kGlobal);
    rig.play();
    std::vector<float> out = rig.readRing(4096, true);
    const float dry = out.back();
    const float wet = dry * kMul;
    Slot slot;
    CHECK(add(rig, kGlobal, 0, slot, 0.05) == noError, "add");
    out = rig.readRing(4096, true);
    CHECK(firstChange(out, dry) == 0,
          "the fade in starts with the next frame the device reads (%zu)",
          firstChange(out, dry));
    CHECK(fadeError(out, 0, dry, wet, 2400) < kTol, "the fade in is off by %g",
          fadeError(out, 0, dry, wet, 2400));
    CHECK(f.fadeOutFilter(CustomFilter, 0, 0.05) == noError, "fade out");
    out = rig.readRing(4096, true);
    CHECK(fadeError(out, 0, wet, dry, 2400) < kTol,
          "the fade out is off by %g", fadeError(out, 0, wet, dry, 2400));
    CHECK(f.getFilterFadeOutState(CustomFilter, 0) == Filters::fadedOut,
          "faded out");
  }
}

} // namespace

int main(int argc, char **argv) {
  robustness::parseArgs(argc, argv);
  testFade();
  testFadeAtAnotherSampleRate();
  testNoFade();
  testTurnBack();
  testNewVoices();
  testNotMixed();
  testParameters();
  testStack();
  testAgain();
  testBuiltins();
  testRing();
  return robustness::finish("filter_fade_test");
}
