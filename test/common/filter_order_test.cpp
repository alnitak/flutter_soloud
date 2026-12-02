// Standalone tests of the position of a filter in its stack, through the
// plugin's Filters class (src/filters/filters.cpp), the layer bindings.cpp
// uses for addFilter / addCustomFilter / moveFilter, on a real engine with
// SoLoud's null driver. Custom filters log the order they run in.
//
//   - insert: a filter added at a position runs there, in every scope
//     (global, bus, sound); -1 and the stack size append; a position past the
//     stack is refused; a full stack refuses a 9th filter; a sound inserts
//     into its playing voice and a voice started later takes the same order;
//   - move: up, down, to the same index, out of range, an inactive filter;
//     the output follows the order (two filters that do not commute);
//   - a moved filter keeps its parameter value and its running fade;
//   - render-ahead ring: a sound started on a bus right after a move of the
//     bus's filters re-mixes the window, and the window ends in the new
//     order; built-in filters with state (echo, flanger, biquad) moved while
//     voices start and the ring re-mixes. Run with --asan.
//
//   ./test/common/filter_order_test.sh [--asan|--tsan] [--strict]

#include "active_sound.h"
#include "filters/custom_filter.h"
#include "filters/filters.h"
#include "synth/custom_source.h"

#include "../support/robustness_checks.h"

#include <cmath>
#include <memory>
#include <mutex>
#include <vector>

namespace {

constexpr unsigned int kRate = 48000;
constexpr unsigned int kBlock = 512;
enum Scope { kSound = 0, kBus = 1, kGlobal = 2 };
const char *kScopeName[] = {"sound", "bus", "global"};

// ---- a DC source ----------------------------------------------------------
float gSourceLevel = 0.5f;
unsigned int dcSource(float *buf, unsigned int samples, unsigned int stride,
                      unsigned int channels, float, double, double, uint32_t *,
                      void *) {
  for (unsigned int c = 0; c < channels; ++c)
    for (unsigned int i = 0; i < samples; ++i)
      buf[c * stride + i] = gSourceLevel;
  return samples;
}

// ---- a filter callback that logs its tag -----------------------------------
struct Slot {
  int tag = 0;
  float setTo = std::nanf(""); // when not NaN, every sample becomes this
  float add = 0.0f;
  std::vector<float> p1; // PARAM_1 at each call
};

std::mutex gLogMutex;
std::vector<int> gLog;
bool gLogging = false;

void callback(float *buf, unsigned int samples, unsigned int stride,
              unsigned int channels, float, double, const float *params,
              uint64_t, unsigned int count, void *ud) {
  auto *s = static_cast<Slot *>(ud);
  if (s == nullptr) return;
  if (count > 1) s->p1.push_back(params[1]);
  if (gLogging) {
    std::lock_guard<std::mutex> l(gLogMutex);
    gLog.push_back(s->tag);
  }
  for (unsigned int c = 0; c < channels; ++c)
    for (unsigned int i = 0; i < samples; ++i) {
      float &v = buf[c * stride + i];
      if (!std::isnan(s->setTo)) v = s->setTo;
      v += s->add;
    }
}

// ---- the rig: engine, a sound with its Filters, a bus with its Filters ----
struct Rig {
  explicit Rig(bool ring = false) {
    if (ring) soloud.setRenderAheadConfig(128, 2048);
    const SoLoud::result r =
        soloud.init(0, SoLoud::Soloud::NULLDRIVER, kRate, kBlock, 2);
    CHECK(r == SoLoud::SO_NO_ERROR, "engine init (%d)", r);
    out.assign(kBlock * 2, 0.0f);
    global = std::make_unique<Filters>(&soloud, nullptr, nullptr);
    sound.sound = std::make_unique<SoLoud::CustomAudioSource>(
        kRate, 2, dcSource, nullptr, nullptr, false);
    sound.soundType = TYPE_CUSTOM_SOURCE;
    sound.soundHash = 1;
    sound.filters = std::make_unique<Filters>(&soloud, &sound, nullptr);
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
  void play() {
    if (bus->handle == 0) bus->handle = soloud.play(bus->bus);
    SoLoud::handle h = bus->bus.play(*sound.sound);
    sound.handle.push_back({h, 0.0, false});
  }
  void stopSound() {
    sound.sound->stop();
    sound.handle.clear();
  }
  SoLoud::handle handleFor(Scope s) const {
    return s == kSound ? (sound.handle.empty() ? 0 : sound.handle[0].handle)
                       : (s == kBus ? bus->handle : 0);
  }
  void mix(int blocks = 1) {
    for (int i = 0; i < blocks; ++i) soloud.mix(out.data(), kBlock);
  }
  // The tags of the filters that ran in one block, in order.
  std::vector<int> order() {
    mix();
    {
      std::lock_guard<std::mutex> l(gLogMutex);
      gLog.clear();
    }
    gLogging = true;
    mix();
    gLogging = false;
    return gLog;
  }
  float left() const { return out[(kBlock / 2) * 2]; }

  SoLoud::Soloud soloud;
  std::vector<float> out;
  std::unique_ptr<Filters> global;
  ActiveSound sound;
  std::unique_ptr<BusData> bus;
};

// Configures customFilterId [id] of [scope] with [slot] and adds it at
// [position].
PlayerErrors add(Rig &rig, Scope scope, int id, Slot &slot,
                 int position = -1) {
  slot.tag = id;
  SoLoud::CustomFilter *cf = rig.filters(scope).getOrCreateCustomFilter(id);
  if (cf == nullptr) return filterNotFound;
  rig.soloud.lockAudioMutex_internal();
  rig.soloud.lockGlobalFilters_internal();
  cf->setCallback(callback, &slot, 2);
  rig.soloud.unlockGlobalFilters_internal();
  rig.soloud.unlockAudioMutex_internal();
  return rig.filters(scope).addFilter(CustomFilter, id, position);
}

std::string str(const std::vector<int> &v) {
  std::string s;
  for (int x : v) s += std::to_string(x) + " ";
  return s;
}

void testInsert() {
  std::printf("insert at a position\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    Slot slots[9];
    // Two filters before the voice starts, the others while it plays.
    CHECK(add(rig, scope, 0, slots[0]) == noError, "%s: add 0", name);
    CHECK(add(rig, scope, 1, slots[1], 1) == noError,
          "%s: add 1 at the stack size", name);
    rig.play();
    CHECK(add(rig, scope, 2, slots[2], 0) == noError, "%s: add 2 first", name);
    CHECK(add(rig, scope, 3, slots[3], 2) == noError, "%s: add 3 at 2", name);
    std::vector<int> want{2, 0, 3, 1};
    std::vector<int> got = rig.order();
    CHECK(got == want, "%s: order 2 0 3 1 (got %s)", name, str(got).c_str());
    for (int i = 0; i < 4; ++i)
      CHECK(f.isFilterActive(CustomFilter, want[i]) == i,
            "%s: id %d at index %d", name, want[i], i);

    CHECK(add(rig, scope, 4, slots[4], 5) == invalidParameter,
          "%s: a position past the stack is refused", name);
    CHECK(add(rig, scope, 4, slots[4], -2) == invalidParameter,
          "%s: a negative position other than -1 is refused", name);
    CHECK(f.isFilterActive(CustomFilter, 4) == -1,
          "%s: a refused filter is not active", name);
    CHECK(add(rig, scope, 4, slots[4], 4) == noError,
          "%s: add 4 at the stack size", name);
    CHECK(add(rig, scope, 5, slots[5], 1) == noError, "%s: add 5 at 1", name);
    CHECK(add(rig, scope, 6, slots[6], 6) == noError, "%s: add 6 last", name);
    CHECK(add(rig, scope, 7, slots[7], 3) == noError, "%s: add 7 at 3", name);
    want = {2, 5, 0, 7, 3, 1, 4, 6};
    got = rig.order();
    CHECK(got == want, "%s: a full stack in order (got %s)", name,
          str(got).c_str());
    CHECK(f.addFilter(EchoFilter, -1, 0) == maxNumberOfFiltersReached,
          "%s: a 9th filter is refused", name);

    if (scope == kSound) {
      // A voice started now takes the filters of the sound in this order.
      rig.stopSound();
      rig.play();
      got = rig.order();
      CHECK(got == want, "%s: a new voice runs them in the same order (got %s)",
            name, str(got).c_str());
    }
  }
}

void testMove() {
  std::printf("move\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    Slot slots[4];
    for (int id = 0; id < 4; ++id) add(rig, scope, id, slots[id]);
    rig.play();

    CHECK(f.moveFilter(CustomFilter, 0, 3) == noError, "%s: move 0 to 3", name);
    std::vector<int> got = rig.order();
    CHECK(got == (std::vector<int>{1, 2, 3, 0}), "%s: 1 2 3 0 (got %s)", name,
          str(got).c_str());
    CHECK(f.moveFilter(CustomFilter, 0, 0) == noError, "%s: move 0 to 0", name);
    got = rig.order();
    CHECK(got == (std::vector<int>{0, 1, 2, 3}), "%s: 0 1 2 3 (got %s)", name,
          str(got).c_str());
    CHECK(f.moveFilter(CustomFilter, 2, 1) == noError, "%s: move 2 to 1", name);
    CHECK(f.moveFilter(CustomFilter, 2, 1) == noError,
          "%s: a move to its own index is accepted", name);
    got = rig.order();
    CHECK(got == (std::vector<int>{0, 2, 1, 3}), "%s: 0 2 1 3 (got %s)", name,
          str(got).c_str());
    for (int i = 0; i < 4; ++i)
      CHECK(f.isFilterActive(CustomFilter, got[i]) == i,
            "%s: id %d at index %d", name, got[i], i);
    CHECK(f.moveFilter(CustomFilter, 1, 4) == invalidParameter,
          "%s: a position past the last filter is refused", name);
    CHECK(f.moveFilter(CustomFilter, 1, -1) == invalidParameter,
          "%s: a negative position is refused", name);
    CHECK(f.moveFilter(CustomFilter, 5, 0) == filterNotFound,
          "%s: an inactive filter is not found", name);
    CHECK(f.moveFilter(EchoFilter, 0, 0) == filterNotFound,
          "%s: an inactive built-in filter is not found", name);

    // A removal after moves still shifts the right filters.
    CHECK(f.removeFilter(CustomFilter, 2), "%s: remove 2", name);
    got = rig.order();
    CHECK(got == (std::vector<int>{0, 1, 3}), "%s: 0 1 3 (got %s)", name,
          str(got).c_str());

    if (scope == kSound) {
      rig.stopSound();
      rig.play();
      got = rig.order();
      CHECK(got == (std::vector<int>{0, 1, 3}),
            "%s: a new voice takes the moved order (got %s)", name,
            str(got).c_str());
    }
  }
}

void testOutputFollowsTheOrder() {
  std::printf("the output follows the order\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Slot zero, offset;
    zero.setTo = 0.0f;
    offset.add = 0.25f;
    add(rig, scope, 0, zero);
    add(rig, scope, 1, offset);
    rig.play();
    rig.mix(3);
    CHECK(rig.left() > 0.01f, "%s: zero then offset leaves the offset (%g)",
          name, rig.left());
    rig.filters(scope).moveFilter(CustomFilter, 1, 0);
    rig.mix(3);
    CHECK(rig.left() == 0.0f, "%s: offset then zero is silent (%g)", name,
          rig.left());
    // An offset inserted after the zero is heard again.
    Slot offset2;
    offset2.add = 0.25f;
    add(rig, scope, 2, offset2, 2);
    rig.mix(3);
    CHECK(rig.left() > 0.01f, "%s: an offset inserted last is heard (%g)", name,
          rig.left());
  }
}

void testMoveKeepsParameterAndFade() {
  std::printf("a moved filter keeps its parameter and its fade\n");
  for (int s = 0; s < 3; ++s) {
    const Scope scope = Scope(s);
    const char *name = kScopeName[s];
    Rig rig;
    Filters &f = rig.filters(scope);
    Slot a, b, c;
    add(rig, scope, 0, a);
    add(rig, scope, 1, b);
    add(rig, scope, 2, c);
    rig.play();
    const SoLoud::handle h = rig.handleFor(scope);
    f.setFilterParams(h, CustomFilter, SoLoud::CustomFilter::PARAM_1, 3.0f, 2);
    // 0 -> 10 over 0.2 s (about 19 blocks).
    f.fadeFilterParameter(h, CustomFilter, SoLoud::CustomFilter::PARAM_1,
                          10.0f, 0.2f, 0);
    rig.mix(6);
    const float before = a.p1.empty() ? -1.0f : a.p1.back();
    CHECK(f.moveFilter(CustomFilter, 0, 2) == noError, "%s: move 0 to 2", name);
    CHECK(f.moveFilter(CustomFilter, 2, 0) == noError, "%s: move 2 to 0", name);
    a.p1.clear();
    c.p1.clear();
    rig.mix(1);
    const float after = a.p1.empty() ? -1.0f : a.p1.front();
    CHECK(before > 0.0f && before < 10.0f && after > before && after < 10.0f,
          "%s: the fade goes on from %g (got %g)", name, before, after);
    CHECK(!c.p1.empty() && c.p1.back() == 3.0f,
          "%s: the value set on a moved filter is kept (%g)", name,
          c.p1.empty() ? -1.0f : c.p1.back());
    rig.mix(20);
    CHECK(!a.p1.empty() && a.p1.back() == 10.0f, "%s: the fade ends at 10 (%g)",
          name, a.p1.empty() ? -1.0f : a.p1.back());
    // A parameter set through the new index reaches the moved filter.
    f.setFilterParams(h, CustomFilter, SoLoud::CustomFilter::PARAM_1, 7.0f, 2);
    c.p1.clear();
    rig.mix(1);
    CHECK(!c.p1.empty() && c.p1.back() == 7.0f,
          "%s: a set after the move reaches the filter (%g)", name,
          c.p1.empty() ? -1.0f : c.p1.back());
  }
}

// Reads what the device would play next from the ring of [rig].
std::vector<float> readRing(Rig &rig, unsigned int frames) {
  rig.soloud.renderRingTopUp_internal();
  std::vector<float> buf(frames * 2);
  const unsigned int got = rig.soloud.mRenderRing.read(buf.data(), frames);
  buf.resize(got * 2);
  return buf;
}

void testRingStartAfterMove() {
  std::printf("render-ahead: a start right after a move\n");
  Rig rig(true);
  CHECK(rig.soloud.isRenderAheadEnabled(), "the ring is on");
  Slot zero, offset;
  zero.setTo = 0.0f;
  offset.add = 0.25f;
  add(rig, kBus, 0, zero);
  add(rig, kBus, 1, offset);
  rig.play();
  std::vector<float> played = readRing(rig, 128);
  played = readRing(rig, 128);
  CHECK(!played.empty() && played[0] > 0.01f, "zero then offset is heard (%g)",
        played.empty() ? -1.0f : played[0]);

  rig.bus->filters.moveFilter(CustomFilter, 1, 0);
  // A second voice on the bus re-mixes the window from a checkpoint taken
  // before the move.
  rig.play();
  // The device reads on, a period at a time. What the ring already holds was
  // mixed with the old order; the new one is heard from the next mix buffers.
  constexpr unsigned int kPeriod = 128;
  constexpr unsigned int kLimit = 2048 + 2 * kBlock;
  bool finite = true;
  unsigned int frames = 0, silentFrom = 0;
  bool silent = false;
  while (frames < kLimit + 4 * kPeriod) {
    const std::vector<float> chunk = readRing(rig, kPeriod);
    if (chunk.empty()) break;
    for (size_t i = 0; i < chunk.size(); i += 2) {
      if (!std::isfinite(chunk[i])) finite = false;
      const bool zero = chunk[i] == 0.0f;
      if (zero && !silent) silentFrom = frames + unsigned(i / 2);
      silent = zero;
    }
    frames += unsigned(chunk.size() / 2);
  }
  CHECK(frames >= kLimit, "the device reads on (%u frames)", frames);
  CHECK(finite, "the windows are finite");
  CHECK(silent && silentFrom <= kLimit,
        "the new order is heard within the ring and two mix buffers "
        "(from frame %u, limit %u)",
        silentFrom, kLimit);
}

void testRingBuiltinsMovedWhileVoicesStart() {
  std::printf("render-ahead: built-in filters moved while voices start\n");
  Rig rig(true);
  Filters &bus = rig.bus->filters;
  Filters &global = rig.filters(kGlobal);
  CHECK(bus.addFilter(EchoFilter) == noError, "bus echo");
  CHECK(bus.addFilter(FlangerFilter) == noError, "bus flanger");
  CHECK(bus.addFilter(BiquadResonantFilter, -1, 0) == noError,
        "bus biquad first");
  CHECK(rig.filters(kSound).addFilter(EchoFilter) == noError, "sound echo");
  CHECK(rig.filters(kSound).addFilter(LofiFilter, -1, 0) == noError,
        "sound lofi first");
  CHECK(global.addFilter(FreeverbFilter) == noError, "global freeverb");
  CHECK(global.addFilter(BassboostFilter, -1, 0) == noError,
        "global bassboost first");
  bool finite = true;
  for (int round = 0; round < 24; ++round) {
    rig.play();
    switch (round % 4) {
    case 0: bus.moveFilter(EchoFilter, 0, round % 3); break;
    case 1: rig.filters(kSound).moveFilter(LofiFilter, 0, 1); break;
    case 2: global.moveFilter(FreeverbFilter, 0, 0); break;
    case 3: bus.moveFilter(BiquadResonantFilter, 0, 2); break;
    }
    if (round % 6 == 5) rig.stopSound();
    for (float v : readRing(rig, 256))
      if (!std::isfinite(v)) finite = false;
  }
  CHECK(finite, "every window is finite");
  CHECK(bus.isFilterActive(EchoFilter) >= 0 &&
            bus.isFilterActive(FlangerFilter) >= 0 &&
            bus.isFilterActive(BiquadResonantFilter) >= 0,
        "the bus keeps its three filters");
}

} // namespace

int main(int argc, char **argv) {
  robustness::parseArgs(argc, argv);
  testInsert();
  testMove();
  testOutputFollowsTheOrder();
  testMoveKeepsParameterAndFade();
  testRingStartAfterMove();
  testRingBuiltinsMovedWhileVoicesStart();
  return robustness::finish("filter_order_test");
}
