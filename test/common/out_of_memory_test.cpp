// Out-of-memory tests: one allocation fails (test/support/
// out_of_memory_allocator.h replaces operator new) while a sound is loaded,
// a voice or a voice group is created or a stream decoder is fed. For N = 0,
// 1, 2, ... the N-th allocation of the operation fails, until the operation
// completes without reaching it. At every N:
//
//   - no crash and no deadlock: every scenario runs in its own child
//     process, and the engine is probed from another thread with a timeout
//     after each failure;
//   - the result is an error or a complete success, never a half-valid
//     state (a sound shorter than it is, a voice counted although play()
//     failed);
//   - the object is usable again afterwards (reload, replay);
//   - nothing allocated during the failed operation is left behind once the
//     object is released (allocations are tracked through operator new; LSan
//     is not available on macOS arm64);
//   - for the FFI exports of bindings.cpp: no C++ exception escapes. Dart
//     calls them through FFI, where an exception aborts the process, so an
//     escaping std::bad_alloc is a crash in the app.
//
// The SoLoud C++ classes (Wav, WavStream, Soloud::play) may throw
// std::bad_alloc, which is how C++ reports it, as long as no state is lost.
//
// Only operator new fails: malloc inside dr_libs / miniaudio / libc is not
// intercepted (a macOS binary cannot interpose malloc on itself).
//
//   ./test/common/out_of_memory_test.sh [--asan] [--strict] [scenario]

#include "../support/out_of_memory_allocator.h"
#include "../support/robustness_checks.h"

#include "bindings.h"
#include "enums.h"

#include "soloud.h"
#include "soloud_bus.h"
#include "soloud_echofilter.h"
#include "soloud_timestretch.h"
#include "soloud_wav.h"
#include "soloud_wavstream.h"

#include "audiobuffer/stream_decoder.h"
#include "active_sound.h"
#include "filters/filters.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

using Bytes = std::vector<unsigned char>;
std::string gAssets = "example/assets/audio";

// The child exits with this when a scenario hit a known bug that ends it.
constexpr int kChildKnownBugExit = 3;

Bytes readFile(const std::string &path) {
  std::ifstream f(path, std::ios::binary);
  if (!f) return {};
  return Bytes(std::istreambuf_iterator<char>(f),
               std::istreambuf_iterator<char>());
}

// A 16-bit stereo 44.1 kHz WAV of [frames] frames of a sine.
Bytes makeWav(unsigned frames) {
  const unsigned ch = 2, rate = 44100, bytes = frames * ch * 2;
  Bytes b;
  auto u32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back((v >> (8 * i)) & 0xff);
  };
  auto u16 = [&](uint16_t v) {
    b.push_back(v & 0xff);
    b.push_back(v >> 8);
  };
  b.insert(b.end(), {'R', 'I', 'F', 'F'});
  u32(36 + bytes);
  b.insert(b.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
  u32(16);
  u16(1);
  u16(ch);
  u32(rate);
  u32(rate * ch * 2);
  u16(ch * 2);
  u16(16);
  b.insert(b.end(), {'d', 'a', 't', 'a'});
  u32(bytes);
  for (unsigned i = 0; i < frames; ++i) {
    const int16_t s = static_cast<int16_t>(
        12000 * std::sin(2.0 * 3.14159265 * 440.0 * i / rate));
    for (unsigned c = 0; c < ch; ++c) u16(static_cast<uint16_t>(s));
  }
  return b;
}

// Run [fn] on another thread. False when it did not finish in [ms]: the
// engine is wedged (the thread is abandoned; the child exits soon after).
bool finishesWithin(std::function<void()> fn, int ms) {
  auto done = std::make_shared<std::atomic<bool>>(false);
  std::thread([fn, done] {
    fn();
    done->store(true);
  }).detach();
  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
  while (!done->load()) {
    if (std::chrono::steady_clock::now() > deadline) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

[[noreturn]] void wedged(const char *what, long n) {
  CHECK(false, "%s: engine deadlocked after allocation #%ld failed", what, n);
  std::fflush(stdout);
  _exit(1);
}

// Next countdown value: every N up to 400, then sparser.
long nextN(long n) { return n < 400 ? n + 1 : n + n / 40; }
constexpr long kMaxN = 200000;

// ---------------------------------------------------------------------------
// SoLoud::Wav::loadMem for every container the in-memory loader handles.
void scenarioWavLoad(const char *label, const Bytes &data) {
  if (data.empty()) {
    std::printf("  %s: asset missing, skipped\n", label);
    return;
  }
  double refLength = 0;
  { // warm-up, and the length a complete load gives
    SoLoud::Wav w;
    if (w.loadMem(data.data(), static_cast<unsigned>(data.size()), true,
                  false) != SoLoud::SO_NO_ERROR) {
      std::printf("  %s: cannot be loaded here, skipped\n", label);
      return;
    }
    refLength = w.getLength();
  }
  int threw = 0, errors = 0, partial = 0, unusable = 0, leaks = 0;
  int cLeaks = 0;
  long long cLeakBytes = 0;
  long n = 0;
  for (; n < kMaxN; n = nextN(n)) {
    oom::clearTracked();
    bool injected = false;
    const long long heapBefore = oom::mallocInUse();
    {
      SoLoud::Wav w;
      SoLoud::result r = SoLoud::UNKNOWN_ERROR;
      bool t = false;
      oom::arm(n);
      try {
        r = w.loadMem(data.data(), static_cast<unsigned>(data.size()), true,
                      false);
      } catch (const std::bad_alloc &) {
        t = true;
      }
      injected = oom::disarm();
      if (t) ++threw;
      else if (r != SoLoud::SO_NO_ERROR) ++errors;
      else if (std::fabs(w.getLength() - refLength) > 1e-9) ++partial;
      if (t || r != SoLoud::SO_NO_ERROR) {
        // The C heap (dr_libs decoders are malloc'd) is back where it was
        // once the failed load returned: measured before the reload below.
        const long long heapAfter = oom::mallocInUse();
        if (heapBefore >= 0 && heapAfter > heapBefore + 64) {
          ++cLeaks;
          cLeakBytes = heapAfter - heapBefore;
        }
        // The same object must load again.
        if (w.loadMem(data.data(), static_cast<unsigned>(data.size()), true,
                      false) != SoLoud::SO_NO_ERROR ||
            std::fabs(w.getLength() - refLength) > 1e-9)
          ++unusable;
      }
    }
    if (oom::liveTracked() != 0) {
      ++leaks;
      if (leaks <= 3)
        std::printf("    %s: N=%ld left %ld allocations behind\n", label, n,
                    oom::liveTracked());
    }
    if (!injected) break;
  }
  std::printf("  %s: %ld allocation points, %d threw, %d errors\n", label, n,
              threw, errors);
  CHECK(n < kMaxN, "%s: never completed", label);
  CHECK(partial == 0, "%s: %d loads reported success with a wrong length",
        label, partial);
  CHECK(unusable == 0, "%s: %d failed loads left the Wav unusable", label,
        unusable);
  CHECK(leaks == 0, "%s: %d failed loads leaked", label, leaks);
  CHECK(cLeaks == 0, "%s: %d failed loads leaked %lld malloc'd bytes", label,
        cLeaks, cLeakBytes);
}

void scenarioWav() {
  std::printf("Wav::loadMem\n");
  scenarioWavLoad("wav (generated)", makeWav(3000));
  scenarioWavLoad("wav (tic-1.wav)", readFile(gAssets + "/tic-1.wav"));
  scenarioWavLoad("mp3 (explosion.mp3)", readFile(gAssets + "/explosion.mp3"));
  scenarioWavLoad("ogg (sample-vorbis.ogg)",
                  readFile(gAssets + "/sample-vorbis.ogg"));
  scenarioWavLoad("flac (sample-FLAC.flac)",
                  readFile(gAssets + "/sample-FLAC.flac"));
}

// ---------------------------------------------------------------------------
// SoLoud::WavStream: load and voice creation, mixed on the null driver.
void scenarioWavStream() {
  std::printf("WavStream::loadMem + play\n");
  SoLoud::Soloud engine;
  CHECK(engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER,
                    44100, 512, 2) == SoLoud::SO_NO_ERROR,
        "engine init");
  std::vector<float> out(512 * 2);
  for (const char *file : {"", "explosion.mp3"}) {
    const Bytes data = file[0] ? readFile(gAssets + "/" + file) : makeWav(8000);
    if (data.empty()) continue;
    const char *label = file[0] ? file : "generated wav";
    { // warm-up
      SoLoud::WavStream s;
      s.loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
      engine.play(s);
      engine.mix(out.data(), 512);
      engine.stopAll();
      engine.mix(out.data(), 512);
    }
    int threw = 0, bad = 0, leaks = 0;
    long n = 0;
    for (; n < kMaxN; n = nextN(n)) {
      oom::clearTracked();
      bool injected;
      {
        SoLoud::WavStream s;
        SoLoud::result r = SoLoud::UNKNOWN_ERROR;
        SoLoud::handle h = 0;
        bool t = false;
        oom::arm(n);
        try {
          r = s.loadMem(data.data(), static_cast<unsigned>(data.size()), true,
                        false);
          if (r == SoLoud::SO_NO_ERROR) h = engine.play(s);
        } catch (const std::bad_alloc &) {
          t = true;
        }
        injected = oom::disarm();
        if (t) ++threw;
        if (!finishesWithin([&] { engine.mix(out.data(), 512); }, 5000))
          wedged(label, n);
        if (!t && r == SoLoud::SO_NO_ERROR && h != 0 &&
            !engine.isValidVoiceHandle(h))
          ++bad;
        engine.stopAll();
        engine.mix(out.data(), 512);
      }
      if (oom::liveTracked() != 0) {
        ++leaks;
        if (leaks <= 3)
          std::printf("    %s: N=%ld left %ld allocations behind\n", label, n,
                      oom::liveTracked());
      }
      if (!injected) break;
    }
    std::printf("  %s: %ld allocation points, %d threw\n", label, n, threw);
    CHECK(n < kMaxN, "%s: never completed", label);
    CHECK(bad == 0, "%s: %d plays returned a dead handle", label, bad);
    CHECK(leaks == 0, "%s: %d failures leaked", label, leaks);
  }
  engine.deinit();
}

// ---------------------------------------------------------------------------
// Soloud::play / play3d / Bus voice creation.
void scenarioPlay(const char *label, bool withFilter, int mode) {
  SoLoud::Soloud engine;
  CHECK(engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER,
                    44100, 512, 2) == SoLoud::SO_NO_ERROR,
        "engine init");
  std::vector<float> out(512 * 2);
  const Bytes data = makeWav(20000);
  SoLoud::Wav wav;
  wav.loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
  SoLoud::EchoFilter echo;
  echo.setParams(0.05f, 0.5f);
  if (withFilter) wav.setFilter(0, &echo);
  SoLoud::Bus bus;
  SoLoud::handle busHandle = 0;
  if (mode == 2) busHandle = engine.play(bus);

  auto playOnce = [&]() -> SoLoud::handle {
    switch (mode) {
    case 1: return engine.play3d(wav, 1.0f, 0.0f, 0.0f);
    case 2: return bus.play(wav);
    case 3: return engine.play(bus);
    default: return engine.play(wav);
    }
  };
  { // warm-up
    playOnce();
    engine.mix(out.data(), 512);
    if (mode == 3) {
      engine.stop(engine.play(bus));
    }
    engine.stopAudioSource(wav);
    engine.mix(out.data(), 512);
  }

  int threw = 0, ghost = 0, leaks = 0, dead = 0;
  long n = 0;
  for (; n < kMaxN; n = nextN(n)) {
    oom::clearTracked();
    unsigned before = 0;
    if (!finishesWithin([&] { before = engine.getActiveVoiceCount(); }, 5000))
      wedged(label, n);
    SoLoud::handle h = 0;
    bool t = false;
    oom::arm(n);
    try {
      h = playOnce();
    } catch (const std::bad_alloc &) {
      t = true;
    }
    const bool injected = oom::disarm();
    if (t) ++threw;
    unsigned after = 0;
    if (!finishesWithin(
            [&] {
              engine.mix(out.data(), 512);
              after = engine.getActiveVoiceCount();
            },
            5000))
      wedged(label, n);
    if (t || h == 0) {
      // Nothing was created, so nothing new plays.
      if (after > before) ++ghost;
    } else if (!engine.isValidVoiceHandle(h)) {
      ++dead;
    }
    if (mode == 3)
      engine.stop(h);
    else
      engine.stopAudioSource(wav);
    engine.mix(out.data(), 512);
    if (oom::liveTracked() != 0) {
      ++leaks;
      if (leaks <= 3)
        std::printf("    %s: N=%ld left %ld allocations behind\n", label, n,
                    oom::liveTracked());
    }
    if (!injected) break;
  }
  std::printf("  %s: %ld allocation points, %d threw\n", label, n, threw);
  CHECK(n < kMaxN, "%s: never completed", label);
  CHECK(ghost == 0, "%s: %d failed plays left a voice behind (counted, playing)",
        label, ghost);
  CHECK(dead == 0, "%s: %d plays returned a dead handle", label, dead);
  CHECK(leaks == 0, "%s: %d failed plays leaked", label, leaks);
  wav.setFilter(0, nullptr);
  (void)busHandle;
  engine.deinit();
}

void scenarioVoices() {
  std::printf("Soloud voice creation\n");
  scenarioPlay("play", false, 0);
  scenarioPlay("play3d", false, 1);
  scenarioPlay("Bus::play", false, 2);
  scenarioPlay("play(bus)", false, 3);
}

void scenarioVoicesWithFilter() {
  std::printf("Soloud voice creation, sound with a filter\n");
  scenarioPlay("play with filter", true, 0);
}

// ---------------------------------------------------------------------------
// Resizing past the checkpoint pool's initial 128 voices also exercises
// failures in its block storage, after the new resampler was allocated. The
// render-ahead ring is on, so every mix captures a checkpoint, and as many
// voices play as the new limit lets mix: the captures after the retry use
// every block, the grown ones too. A failed resize must leave none of them
// without storage, or a retry would find the pool grown and keep it so.
void scenarioVoiceLimit() {
  const Bytes data = makeWav(8000);
  std::vector<float> out(512 * 2);
  constexpr unsigned target = 129;
  constexpr size_t blockFloats = SAMPLE_GRANULARITY * MAX_CHANNELS;
  for (long n = 0; n < kMaxN; ++n) {
    oom::clearTracked();
    bool injected;
    {
      SoLoud::Soloud engine;
      engine.setRenderAheadConfig(512, 2048);
      engine.init(0, SoLoud::Soloud::NULLDRIVER, 44100, 512, 2);
      CHECK(engine.isRenderAheadEnabled() && !engine.mCheckpointPool.empty(),
            "voice limit: no checkpoints at #%ld", n);
      SoLoud::Wav wav;
      wav.loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
      const auto voice = engine.play(wav);
      for (unsigned v = 1; v < target; ++v) engine.play(wav);
      engine.mix(out.data(), 512);
      const auto old = engine.getMaxActiveVoiceCount();
      SoLoud::result result = SoLoud::SO_NO_ERROR;
      oom::arm(n);
      try {
        result = engine.setMaxActiveVoiceCount(target);
      } catch (const std::bad_alloc &) {
        oom::disarm();
        CHECK(false, "voice limit: bad_alloc escaped at #%ld", n);
        std::fflush(stdout);
        _exit(1); // The old pool may already have been freed.
      }
      injected = oom::disarm();
      CHECK(result == (injected ? SoLoud::OUT_OF_MEMORY : SoLoud::SO_NO_ERROR),
            "voice limit: wrong result at #%ld", n);
      CHECK(engine.getMaxActiveVoiceCount() == (injected ? old : target),
            "voice limit: wrong count at #%ld", n);
      if (!finishesWithin([&] { engine.mix(out.data(), 512); }, 5000))
        wedged("voice limit", n);
      CHECK(engine.isValidVoiceHandle(voice), "lost voice at #%ld", n);
      CHECK(engine.setMaxActiveVoiceCount(target) == SoLoud::SO_NO_ERROR,
            "voice limit: retry failed at #%ld", n);
      const unsigned long long captures = engine.mCheckpointCounter;
      engine.mix(out.data(), 512);
      CHECK(engine.mCheckpointCounter > captures, "voice limit: the mix captured nothing at #%ld", n);
      unsigned used = 0, empty = 0;
      for (const auto &cp : engine.mCheckpointPool) {
        unsigned cpUsed = 0;
        for (const auto &block : cp.mResampleBlocks) {
          cpUsed += block.mBlock >= 0;
          empty += block.mData.size() < blockFloats;
        }
        used = cpUsed > used ? cpUsed : used;
      }
      CHECK(used == target * 2, "voice limit: a capture used %u resample blocks, not %u, at #%ld", used,
            target * 2, n);
      CHECK(empty == 0, "voice limit: %u checkpoint blocks without storage after a retry at #%ld", empty, n);
    }
    CHECK(oom::liveTracked() == 0, "voice limit: leak at #%ld", n);
    if (!injected) break;
  }
}

// Soloud::createVoiceGroup / addVoiceToGroup. They allocate the group table
// and the groups with the audio mutex and the voice groups' mutex held: a
// failed allocation must return 0 or OUT_OF_MEMORY with both released, not
// throw (std::bad_alloc would leave both locked, and leave the FFI exports
// that call them). Each N runs on a fresh engine, so that the table is made
// and grown again: 9 groups make the table (8 slots), fill it and grow it,
// and 16 voices added to the first group grow it.
void scenarioVoiceGroups() {
  std::printf("Soloud voice groups\n");
  constexpr int kGroups = 9;
  constexpr int kVoices = 16;
  const Bytes data = makeWav(4000);
  std::vector<float> out(512 * 2);
  int threw = 0, wrong = 0, leaks = 0;
  long n = 0;
  for (; n < kMaxN; n = nextN(n)) {
    oom::clearTracked();
    bool injected;
    {
      SoLoud::Soloud engine;
      engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER,
                  44100, 512, 2);
      SoLoud::Wav wav;
      wav.loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
      SoLoud::handle voices[kVoices];
      for (SoLoud::handle &v : voices) v = engine.play(wav, 1.0f, 0.0f, true);
      SoLoud::handle groups[kGroups] = {};
      int made = 0, added = 0;
      SoLoud::result addResult = SoLoud::SO_NO_ERROR;
      bool t = false;
      oom::arm(n);
      try {
        while (made < kGroups && (groups[made] = engine.createVoiceGroup()) != 0)
          ++made;
        while (made == kGroups && added < kVoices &&
               (addResult = engine.addVoiceToGroup(groups[0], voices[added])) ==
                   SoLoud::SO_NO_ERROR)
          ++added;
      } catch (const std::bad_alloc &) {
        t = true;
      }
      injected = oom::disarm();
      if (t) ++threw;
      // Both mutexes are free: another thread reads a group and mixes.
      if (!finishesWithin(
              [&] {
                engine.isVoiceGroup(groups[0]);
                engine.mix(out.data(), 512);
              },
              5000))
        wedged("voice groups", n);
      if (!t) {
        // A failure is reported, and what was made before it stays.
        bool ok = made == kGroups || groups[made] == 0;
        ok = ok && (made < kGroups || added == kVoices ||
                    addResult == SoLoud::OUT_OF_MEMORY);
        for (int g = 0; g < made; ++g) ok = ok && engine.isVoiceGroup(groups[g]);
        // The rest succeeds once memory is back, and the group then holds
        // every voice.
        for (; made < kGroups; ++made)
          ok = ok && (groups[made] = engine.createVoiceGroup()) != 0;
        for (; added < kVoices; ++added)
          ok = ok && engine.addVoiceToGroup(groups[0], voices[added]) ==
                         SoLoud::SO_NO_ERROR;
        engine.setVolume(groups[0], 0.5f);
        for (SoLoud::handle v : voices) ok = ok && engine.getVolume(v) == 0.5f;
        if (!ok) {
          ++wrong;
          if (wrong <= 3)
            std::printf("    voice groups: N=%ld left the groups wrong (%d "
                        "made, %d voices added, result %d)\n",
                        n, made, added, static_cast<int>(addResult));
        }
      }
      engine.stopAll();
    }
    // The engine and its groups are gone.
    if (oom::liveTracked() != 0) {
      ++leaks;
      if (leaks <= 3)
        std::printf("    voice groups: N=%ld left %ld allocations behind\n", n,
                    oom::liveTracked());
    }
    if (!injected) break;
  }
  std::printf("  voice groups: %ld allocation points, %d threw\n", n, threw);
  CHECK(n < kMaxN, "voice groups: never completed");
  CHECK(n >= 12, "voice groups: only %ld allocation points, the table or the "
                 "group was not grown", n);
  CHECK(threw == 0,
        "voice groups: std::bad_alloc escaped %d times, with the audio mutex "
        "and the voice groups' mutex locked",
        threw);
  CHECK(wrong == 0, "voice groups: %d failures left the groups wrong", wrong);
  CHECK(leaks == 0, "voice groups: %d failures leaked", leaks);
}

// ---------------------------------------------------------------------------
// Stream decoders fed directly.
void scenarioStreamDecoders() {
  std::printf("stream decoders (StreamDecoder::decode)\n");
  struct Input {
    const char *label;
    Bytes data;
  } inputs[] = {{"wav", makeWav(6000)},
                {"mp3", readFile(gAssets + "/explosion.mp3")}};
  for (auto &in : inputs) {
    if (in.data.empty()) continue;
    auto decodeAll = [&](size_t &frames) {
      StreamDecoder sd;
      int sr = 0, ch = 0;
      std::vector<unsigned char> pending;
      frames = 0;
      const size_t chunk = 8192;
      for (size_t off = 0; off < in.data.size(); off += chunk) {
        const size_t len = std::min(chunk, in.data.size() - off);
        pending.insert(pending.end(), in.data.begin() + off,
                       in.data.begin() + off + len);
        if (off + len >= in.data.size()) sd.setDataEnded();
        auto r = sd.decode(pending, &sr, &ch, nullptr);
        frames += r.first.size();
      }
      for (int i = 0; i < 64 && sd.hasPendingData(); ++i) {
        auto r = sd.decode(pending, &sr, &ch, nullptr);
        frames += r.first.size();
      }
    };
    size_t refFrames = 0;
    decodeAll(refFrames);
    int threw = 0, leaks = 0;
    long n = 0;
    for (; n < kMaxN; n = nextN(n)) {
      oom::clearTracked();
      size_t frames = 0;
      bool t = false;
      oom::arm(n);
      try {
        decodeAll(frames);
      } catch (const std::bad_alloc &) {
        t = true;
      }
      const bool injected = oom::disarm();
      if (t) ++threw;
      if (oom::liveTracked() != 0) {
        ++leaks;
        if (leaks <= 3)
          std::printf("    %s: N=%ld left %ld allocations behind\n", in.label,
                      n, oom::liveTracked());
      }
      if (!injected) break;
    }
    std::printf("  %s: %ld allocation points, %d threw (%zu samples)\n",
                in.label, n, threw, refFrames);
    CHECK(n < kMaxN, "%s: never completed", in.label);
    CHECK(leaks == 0, "%s: %d failures leaked", in.label, leaks);
  }
}

// ---------------------------------------------------------------------------
// The FFI exports, on miniaudio's null backend.
struct ExportResult {
  bool threw = false;
  bool injected = false;
  PlayerErrors error = noError;
};

template <typename F> ExportResult callExport(long n, F f) {
  ExportResult r;
  oom::arm(n);
  try {
    r.error = f();
  } catch (const std::bad_alloc &) {
    r.threw = true;
  }
  r.injected = oom::disarm();
  return r;
}

// Run [op] for N = 0, 1, ... [cleanup] releases what a success made.
// Counts exceptions that escaped the export.
void exportCountdown(const char *label, std::function<PlayerErrors()> op,
                     std::function<void(PlayerErrors)> cleanup,
                     std::function<bool()> engineAlive,
                     const char *leakBugId = nullptr) {
  // Warm-up.
  cleanup(op());
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  int escaped = 0, errors = 0, leaks = 0, broken = 0;
  long firstEscape = -1;
  long n = 0;
  for (; n < kMaxN; n = nextN(n)) {
    oom::clearTracked();
    ExportResult r = callExport(n, op);
    if (r.threw) {
      ++escaped;
      if (firstEscape < 0) firstEscape = n;
    } else if (r.error != noError) {
      ++errors;
    }
    bool alive = false;
    if (!finishesWithin([&] { alive = engineAlive(); }, 5000))
      wedged(label, n);
    if (!alive) ++broken;
    cleanup(r.threw ? unknownError : r.error);
    // Voices are deleted by the audio thread.
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    if (oom::liveTracked() != 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(30));
      if (oom::liveTracked() != 0) {
        ++leaks;
        if (leaks <= 3)
          std::printf("    %s: N=%ld left %ld allocations behind\n", label, n,
                      oom::liveTracked());
      }
    }
    if (!r.injected) break;
  }
  std::printf("  %s: %ld allocation points, %d escaped, %d errors\n", label, n,
              escaped, errors);
  CHECK(n < kMaxN, "%s: never completed", label);
  CHECK(escaped == 0,
        "%s: std::bad_alloc escaped the FFI export %d times (first at "
        "allocation #%ld); through Dart FFI that aborts the app",
        label, escaped, firstEscape);
  CHECK(broken == 0, "%s: engine unusable after %d failures", label, broken);
  if (leakBugId != nullptr)
    KNOWN_BUG(leakBugId, leaks == 0, "%s: %d failures leaked", label, leaks);
  else
    CHECK(leaks == 0, "%s: %d failures leaked", label, leaks);
}

// addFilter must not leave a filter in the engine if allocating its
// owner or growing the filter list fails. No voice is needed for this.
void scenarioFilterOwner() {
  for (long n = 0; n < kMaxN; ++n) {
    oom::clearTracked();
    bool injected;
    {
      SoLoud::Soloud engine;
      ActiveSound sound;
      sound.sound = std::make_unique<SoLoud::Wav>();
      Filters filters(&engine, &sound, nullptr);
      const auto r = callExport(n, [&] { return filters.addFilter(EchoFilter); });
      injected = r.injected;
      CHECK((sound.sound->mFilter[0] != nullptr) == !injected,
            "filter installed without an owner at #%ld", n);
      CHECK(filters.isFilterActive(EchoFilter) == (injected ? -1 : 0),
            "wrong filter index at #%ld", n);
    }
    CHECK(oom::liveTracked() == 0, "filter owner leaked at #%ld", n);
    if (!injected) break;
  }
}

// Creating the second instance on a sound can fail after the first one
// succeeded. No chain, including the source used for later plays, may change.
enum class FilterTarget { global, sound, bus };
void liveFilter(FilterTarget target, bool insert, bool ring = false) {
  const Bytes data = makeWav(4096);
  for (long n = 0; n < kMaxN; ++n) {
    oom::clearTracked();
    bool injected;
    {
      SoLoud::Soloud engine;
      if (ring) engine.setRenderAheadConfig(512, 2048);
      engine.init(0, SoLoud::Soloud::NULLDRIVER, 44100, 512, 2);
      ActiveSound sound;
      BusData bus(1, &engine);
      Filters chain(&engine, target == FilterTarget::sound ? &sound : nullptr,
                    target == FilterTarget::bus ? &bus : nullptr);
      SoLoud::Filter **source = engine.mFilter;
      if (target == FilterTarget::sound) {
        auto wav = std::make_unique<SoLoud::Wav>();
        wav->loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
        sound.sound = std::move(wav);
        source = sound.sound->mFilter;
        engine.play(*sound.sound, 1, 0, ring);
        engine.play(*sound.sound, 1, 0, ring);
      } else if (target == FilterTarget::bus) {
        source = bus.bus.mFilter;
        bus.handle = engine.play(bus.bus, 1, 0, ring);
      }
      CHECK(chain.addFilter(LofiFilter) == noError, "first filter");
      auto *original = source[0];
      auto *first = engine.mVoice[0] ? engine.mVoice[0]->mFilter[0] : engine.mFilterInstance[0];
      const auto r = callExport(n, [&] {
        return chain.addFilter(EchoFilter, -1, insert ? 0 : -1);
      });
      injected = r.injected;
      if (!finishesWithin([&] { engine.getVoiceCount(); }, 1000))
        wedged("live filter", n);
      if (ring && injected && !r.threw && r.error == noError) {
        // A failed snapshot after the update can leave the chain live,
        // but it must not be replayed with incomplete filter state.
        bool skipped = false;
        for (const auto &e : engine.mRetroJournal)
          if (e.mType == SoLoud::RetroJournalEntry::BIRTH && !e.mRestorable)
            skipped = true;
        CHECK(skipped, "incomplete snapshot still eligible at #%ld", n);
        for (unsigned i = 0; i < engine.mHighestVoice; ++i)
          CHECK(engine.mVoice[i]->mFilter[0] && engine.mVoice[i]->mFilter[1],
                "incomplete live filter chain at #%ld", n);
      } else if (injected) {
        CHECK(source[0] == original && !source[1], "changed filter chain at #%ld", n);
        CHECK(chain.isFilterActive(EchoFilter) < 0, "published failed filter at #%ld", n);
        auto *current = engine.mVoice[0] ? engine.mVoice[0]->mFilter[0] : engine.mFilterInstance[0];
        CHECK(current == first, "displaced first instance at #%ld", n);
        for (unsigned i = 0; i < engine.mHighestVoice; ++i)
          CHECK(!engine.mVoice[i]->mFilter[1], "partial voice update at #%ld", n);
        CHECK(chain.addFilter(EchoFilter, -1, insert ? 0 : -1) == noError,
              "retry failed at #%ld", n);
      }
      CHECK(chain.isFilterActive(EchoFilter) == (insert ? 0 : 1), "wrong order");
      chain.removeFilter(EchoFilter);
      chain.removeFilter(LofiFilter);
      engine.deinit();
    }
    CHECK(oom::liveTracked() == 0, "live filter leaked at #%ld", n);
    if (!injected) break;
  }
}

// Playing paused always journals the new voice before its first mix.
// The voice itself can be valid even if its optional snapshot failed.
void scenarioBirthSnapshot() {
  const Bytes data = makeWav(4096);
  for (long n = 0; n < kMaxN; ++n) {
    oom::clearTracked();
    bool injected;
    {
      SoLoud::Soloud engine;
      engine.setRenderAheadConfig(512, 2048);
      engine.init(0, SoLoud::Soloud::NULLDRIVER, 44100, 512, 2);
      SoLoud::Wav wav;
      wav.loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
      SoLoud::EchoFilter echo;
      wav.setFilter(0, &echo);
      SoLoud::handle voice = 0;
      oom::arm(n);
      try {
        voice = engine.play(wav, 1, 0, true);
      } catch (const std::bad_alloc &) {
        // Creating the source instance can throw before taking the lock.
      }
      injected = oom::disarm();
      unsigned count = 0;
      if (!finishesWithin([&] { count = engine.getVoiceCount(); }, 1000))
        wedged("voice birth snapshot", n);
      CHECK(count == (voice ? 1u : 0u), "untracked voice at #%ld", n);
      if (voice) {
        CHECK(!engine.mRetroJournal.empty() &&
                  engine.mRetroJournal.back().mRestorable == !injected,
              "wrong snapshot status at #%ld", n);
        engine.setPause(voice, false);
        engine.renderRingTopUp_internal();
        CHECK(engine.isValidVoiceHandle(voice), "voice lost at #%ld", n);
      }
      engine.deinit();
    }
    CHECK(oom::liveTracked() == 0, "voice birth leaked at #%ld", n);
    if (!injected) break;
  }
}

// The plays of the engine that take a PreservePitchRequest.
enum class BirthPlay { PLAY, CLOCKED, SCHEDULED, PLAY3D, CLOCKED3D, SCHEDULED3D };

const char *birthPlayName(BirthPlay play) {
  switch (play) {
    case BirthPlay::PLAY:
      return "play";
    case BirthPlay::CLOCKED:
      return "playClocked";
    case BirthPlay::SCHEDULED:
      return "playScheduled";
    case BirthPlay::PLAY3D:
      return "play3d";
    case BirthPlay::CLOCKED3D:
      return "play3dClocked";
    case BirthPlay::SCHEDULED3D:
      return "play3dScheduled";
  }
  return "?";
}

// A voice born with its pitch kept (a play with a PreservePitchRequest): the
// play makes the time stretch, the MusicStretch of the music mode and, with
// the render-ahead ring, the copies of its state that the spares get for the
// checkpoints. Whatever allocation fails, the play makes a voice that keeps
// its pitch, with the algorithm asked for and the copies it needs, or no
// voice; a failure of the stretch is OUT_OF_MEMORY in the request, never a
// voice that plays without it or falls back to the speech algorithm. The
// same play works right after, and nothing is left behind. Every N gets its
// own engine: the spares keep the copies after the voice ends, for the next
// voices of the format, and its deinit frees them.
void birthStretch(const char *label, unsigned int mode, bool ring,
                  BirthPlay play) {
  const Bytes data = makeWav(20000);
  std::vector<float> out(512 * 2);
  auto run = [&](long n, bool &injected, int &outcome) {
    SoLoud::Soloud engine;
    if (ring) engine.setRenderAheadConfig(512, 2048);
    engine.init(0, SoLoud::Soloud::NULLDRIVER, 44100, 512, 2);
    SoLoud::Wav wav;
    wav.loadMem(data.data(), static_cast<unsigned>(data.size()), true, false);
    // Now, at twice the speed (play() at its own); the 3D voices straight
    // ahead of the listener, heard.
    auto playOnce = [&](SoLoud::PreservePitchRequest *request) {
      switch (play) {
        case BirthPlay::PLAY:
          break;
        case BirthPlay::CLOCKED:
          return engine.playClocked(0, wav, -1.0f, 0.0f, 0, 2.0f, false, 0, 0,
                                    -1, -1, 0, request);
        case BirthPlay::SCHEDULED:
          return engine.playScheduled(0, wav, -1.0f, 0.0f, 0, 2.0f, false, 0, 0,
                                      -1, -1, 0, 0, request);
        case BirthPlay::PLAY3D:
          return engine.play3d(wav, 0, 0, -1, 0, 0, 0, 1, false, 0, 2.0f, false,
                               0, 0, -1, -1, request);
        case BirthPlay::CLOCKED3D:
          return engine.play3dClocked(0, wav, 0, 0, -1, 0, 0, 0, 1, 0, 2.0f,
                                      false, 0, 0, -1, -1, 0, request);
        case BirthPlay::SCHEDULED3D:
          return engine.play3dScheduled(0, wav, 0, 0, -1, 0, 0, 0, 1, 0, 2.0f,
                                        false, 0, 0, -1, -1, 0, 0, request);
      }
      return engine.play(wav, -1.0f, 0.0f, false, 0, request);
    };
    SoLoud::PreservePitchRequest request = {mode, SoLoud::SO_NO_ERROR};
    SoLoud::handle h = 0;
    bool threw = false;
    oom::arm(n);
    try {
      h = playOnce(&request);
    } catch (const std::bad_alloc &) {
      // Creating the source instance can throw before the request is read.
      threw = true;
    }
    injected = oom::disarm();
    unsigned count = 0;
    if (!finishesWithin([&] { count = engine.getVoiceCount(); }, 5000))
      wedged(label, n);
    // 0: a voice that keeps its pitch, with the algorithm asked for and,
    // with the ring, all the copies of its MusicStretch the checkpoints
    // need. 1: no voice, OUT_OF_MEMORY in the request. 2: no voice, for
    // another reason (an exception). 3: wrong.
    outcome = 3;
    if (h != 0) {
      bool music = false;
      unsigned missing = ~0u;
      engine.lockAudioMutex_internal();
      const int slot = engine.getVoiceFromHandle_internal(h);
      const SoLoud::TimeStretch *stretch =
          slot >= 0 ? engine.mVoice[slot]->mTimeStretch : nullptr;
      if (stretch != nullptr) {
        music = stretch->usesMusic();
        missing = stretch->getMusic() == nullptr
                      ? 0
                      : engine.missingMusicSnapshots_internal(
                            *stretch->getMusic(), 44100, 2, 0);
      }
      engine.unlockAudioMutex_internal();
      if (request.mResult == SoLoud::SO_NO_ERROR &&
          engine.getPreservePitch(h) && count == 1 &&
          music == (mode == SoLoud::TimeStretch::MUSIC) && missing == 0)
        outcome = 0;
    } else if (count == 0) {
      if (!threw && request.mResult == SoLoud::OUT_OF_MEMORY)
        outcome = 1;
      else if (threw || request.mResult == SoLoud::SO_NO_ERROR)
        outcome = 2;
    }
    if (h == 0) {
      SoLoud::PreservePitchRequest again = {mode, SoLoud::SO_NO_ERROR};
      h = playOnce(&again);
      if (h == 0 || again.mResult != SoLoud::SO_NO_ERROR ||
          !engine.getPreservePitch(h)) {
        CHECK(false, "%s: the play fails again after allocation #%ld failed",
              label, n);
      }
    }
    if (!finishesWithin(
            [&] {
              if (ring)
                engine.renderRingTopUp_internal();
              else
                engine.mix(out.data(), 512);
            },
            5000))
      wedged(label, n);
    CHECK(engine.isValidVoiceHandle(h), "%s: voice lost at #%ld", label, n);
    engine.deinit();
  };
  { // Warm-up: what is made once for the whole process is not a leak.
    bool injected = false;
    int outcome = 0;
    run(-1, injected, outcome);
  }
  int counts[4] = {0, 0, 0, 0}, leaks = 0;
  long firstWrong = -1;
  long n = 0;
  for (; n < kMaxN; n = nextN(n)) {
    oom::clearTracked();
    bool injected = false;
    int outcome = 3;
    run(n, injected, outcome);
    ++counts[outcome];
    if (outcome == 3 && firstWrong < 0) firstWrong = n;
    if (oom::liveTracked() != 0) {
      ++leaks;
      if (leaks <= 3)
        std::printf("    %s: N=%ld left %ld allocations behind\n", label, n,
                    oom::liveTracked());
    }
    if (!injected) break;
  }
  std::printf("  %s: %ld allocation points, %d out of memory, %d threw\n",
              label, n, counts[1], counts[2]);
  CHECK(n < kMaxN, "%s: never completed", label);
  CHECK(counts[1] > 0,
        "%s: no failure reached the time stretch: the countdown does not "
        "cover it",
        label);
  CHECK(counts[3] == 0,
        "%s: %d plays made a voice that does not keep its pitch, with "
        "another algorithm or without the copies of its state, or left a "
        "voice behind (first at allocation #%ld)",
        label, counts[3], firstWrong);
  CHECK(leaks == 0, "%s: %d failed plays leaked", label, leaks);
}

void scenarioBirthStretch() {
  std::printf("Soloud voices born with their pitch kept\n");
  for (const BirthPlay play :
       {BirthPlay::PLAY, BirthPlay::CLOCKED, BirthPlay::SCHEDULED,
        BirthPlay::PLAY3D, BirthPlay::CLOCKED3D, BirthPlay::SCHEDULED3D}) {
    for (const bool ring : {false, true}) {
      for (const unsigned int mode :
           {(unsigned)SoLoud::TimeStretch::SPEECH,
            (unsigned)SoLoud::TimeStretch::MUSIC}) {
        char label[64];
        std::snprintf(label, sizeof label, "%s, %s%s", birthPlayName(play),
                      mode == SoLoud::TimeStretch::MUSIC ? "music" : "speech",
                      ring ? ", ring" : "");
        birthStretch(label, mode, ring, play);
      }
    }
  }
}

void scenarioBindings() {
  std::printf("bindings exports (miniaudio null backend)\n");
  if (initEngine(-1, 44100, 1024, 2, 0, 0, 0) != noError) {
    CHECK(false, "initEngine on the null backend failed");
    return;
  }
  const Bytes wav = makeWav(4000);
  const Bytes mp3 = readFile(gAssets + "/explosion.mp3");

  // A known sound to check the engine still plays after each failure.
  unsigned int probeHash = 0;
  auto loadProbe = [&] {
    Bytes probe = makeWav(500);
    char name[] = "oom-probe.wav";
    loadMem(name, probe.data(), static_cast<int>(probe.size()), 1, &probeHash);
  };
  loadProbe();
  auto alive = [&]() -> bool {
    unsigned int h = 0;
    if (play(probeHash, 0, 1.0f, 0.0f, false, false, 0, 0, -1, -1, 1.0f, &h) !=
        noError)
      return false;
    const bool ok = getIsValidVoiceHandle(h) != 0 || h != 0;
    stop(h);
    return ok;
  };

  unsigned int hash = 0;
  auto disposeLoaded = [&](PlayerErrors e) {
    if (e == noError && hash != 0) disposeSound(hash);
    hash = 0;
  };
  for (int intoMem = 1; intoMem >= 0; --intoMem) {
    for (const Bytes *data : {&wav, &mp3}) {
      if (data->empty()) continue;
      std::string label = std::string("loadMem ") +
                          (data == &wav ? "wav" : "mp3") +
                          (intoMem ? " (memory)" : " (stream)");
      // Copied here, not in the operation: an allocation of the test's own
      // would fail there and throw outside the export.
      Bytes copy = *data;
      exportCountdown(
          label.c_str(),
          [&] {
            char name[] = "oom-load";
            return loadMem(name, copy.data(), static_cast<int>(copy.size()),
                           intoMem, &hash);
          },
          disposeLoaded, alive);
    }
  }

  // play: the sound stays loaded, every voice is stopped afterwards.
  unsigned int playHash = 0;
  auto loadPlayed = [&] {
    Bytes copy = wav;
    char name[] = "oom-play.wav";
    loadMem(name, copy.data(), static_cast<int>(copy.size()), 1, &playHash);
  };
  loadPlayed();
  unsigned int handle = 0;
  auto stopVoice = [&](PlayerErrors) {
    stopAudioSource(playHash);
    handle = 0;
  };
  exportCountdown(
      "play",
      [&] {
        return play(playHash, 0, 1.0f, 0.0f, false, false, 0, 0, -1, -1, 1.0f,
                    &handle);
      },
      stopVoice, alive);
  exportCountdown(
      "play3d",
      [&] {
        return play3d(playHash, 0, 0, 0, 0, 0, 0, 0, 1.0f, false, false, 0,
                      &handle);
      },
      stopVoice, alive);

  // The plays of a voice that keeps its pitch: a failure of its time
  // stretch is outOfMemory with no voice, and a voice is never reported
  // without it. With valid arguments and the voices stopped between the
  // steps, a play makes a voice or fails for want of memory: a
  // std::bad_alloc that the export maps, or a time stretch that could not
  // be made (new (std::nothrow), OUT_OF_MEMORY in the request), which the
  // Player reports as outOfMemory too. Any other error is wrong.
  for (int mode = PRESERVE_PITCH_SPEECH; mode <= PRESERVE_PITCH_MUSIC;
       ++mode) {
    const char *name = mode == PRESERVE_PITCH_MUSIC ? "music" : "speech";
    unsigned int preserves = 0;
    int inconsistent = 0;
    // No allocation in here: the checks run while the countdown is armed.
    auto check = [&](PlayerErrors e) {
      if (e == noError ? (handle == 0 || preserves != 1)
                       : (e != outOfMemory || handle != 0 || preserves != 0))
        ++inconsistent;
      return e;
    };
    const std::string labels[] = {
        std::string("playWithPreservePitch, ") + name,
        std::string("playTimedWithPreservePitch clocked, ") + name,
        std::string("playTimedWithPreservePitch scheduled, ") + name,
        std::string("play3dWithPreservePitch, ") + name,
        std::string("play3dTimedWithPreservePitch scheduled, ") + name,
    };
    exportCountdown(
        labels[0].c_str(),
        [&] {
          return check(playWithPreservePitch(playHash, 0, 1.0f, 0.0f, false,
                                             false, 0, 0, -1, -1, 1.5f, 0.0,
                                             mode, &handle, &preserves));
        },
        stopVoice, alive);
    exportCountdown(
        labels[1].c_str(),
        [&] {
          return check(playTimedWithPreservePitch(
              playHash, true, 0.0, 0.0, 0, 1.0f, 0.0f, 1.5f, false, 0, 0, -1,
              -1, 0.0, mode, &handle, &preserves));
        },
        stopVoice, alive);
    exportCountdown(
        labels[2].c_str(),
        [&] {
          return check(playTimedWithPreservePitch(
              playHash, false, 0.0, 0.0, 0, 1.0f, 0.0f, 1.5f, false, 0, 0, -1,
              -1, 0.0, mode, &handle, &preserves));
        },
        stopVoice, alive);
    exportCountdown(
        labels[3].c_str(),
        [&] {
          return check(play3dWithPreservePitch(
              playHash, 0, 0, 0, 0, 0, 0, 0, 1.0f, false, false, 0, 0, -1, -1,
              1.5f, 0.0, mode, &handle, &preserves));
        },
        stopVoice, alive);
    exportCountdown(
        labels[4].c_str(),
        [&] {
          return check(play3dTimedWithPreservePitch(
              playHash, false, 0.0, 0.0, 0, 0, 0, 0, 0, 0, 0, 1.0f, 1.5f,
              false, 0, 0, -1, -1, 0.0, mode, &handle, &preserves));
        },
        stopVoice, alive);
    CHECK(inconsistent == 0,
          "plays with the pitch kept (%s): %d results are not a voice that "
          "keeps its pitch or outOfMemory with no voice",
          name, inconsistent);
  }

  // disposeSound with a voice playing. Whatever allocation fails, the sound
  // is gone afterwards, and so is its voice: a disposal that throws after it
  // has marked the sound disposed must not leave it loaded, its voice
  // playing and every later play of it refused.
  {
    const char *label = "disposeSound with a voice playing";
    int escaped = 0, playing = 0, loaded = 0, broken = 0, leaks = 0;
    long firstPlaying = -1;
    long n = 0;
    for (; n < kMaxN; n = nextN(n)) {
      unsigned int disposedHash = 0, voice = 0;
      Bytes copy = wav;
      char name[] = "oom-dispose.wav";
      if (loadMem(name, copy.data(), static_cast<int>(copy.size()), 1,
                  &disposedHash) != noError ||
          play(disposedHash, 0, 1.0f, 0.0f, false, true, 0, 0, -1, -1, 1.0f,
               &voice) != noError) {
        CHECK(false, "%s: the sound did not load and play at N=%ld", label, n);
        break;
      }
      oom::clearTracked();
      const ExportResult r = callExport(n, [&] {
        disposeSound(disposedHash);
        return noError;
      });
      if (r.threw) ++escaped;
      if (getIsValidVoiceHandle(voice) != 0) {
        ++playing;
        if (firstPlaying < 0) firstPlaying = n;
      }
      // Loaded again under the same name: refused while the old sound is
      // still in the list.
      Bytes again = wav;
      unsigned int reloaded = 0;
      const PlayerErrors e = loadMem(name, again.data(),
                                     static_cast<int>(again.size()), 1,
                                     &reloaded);
      if (e != noError) ++loaded;
      bool ok = false;
      if (!finishesWithin([&] { ok = alive(); }, 5000)) wedged(label, n);
      if (!ok) ++broken;
      disposeSound(e == noError ? reloaded : disposedHash);
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
      if (oom::liveTracked() != 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        if (oom::liveTracked() != 0) ++leaks;
      }
      if (!r.injected) break;
    }
    std::printf("  %s: %ld allocation points, %d escaped\n", label, n,
                escaped);
    CHECK(n < kMaxN, "%s: never completed", label);
    CHECK(escaped == 0, "%s: std::bad_alloc escaped the FFI export %d times",
          label, escaped);
    CHECK(playing == 0,
          "%s: the voice kept playing after %d failed disposals (first at "
          "allocation #%ld)",
          label, playing, firstPlaying);
    CHECK(loaded == 0,
          "%s: the sound stayed loaded after %d failed disposals", label,
          loaded);
    CHECK(broken == 0, "%s: engine unusable after %d failures", label, broken);
    CHECK(leaks == 0, "%s: %d failures leaked", label, leaks);
  }

  exportCountdown(
      "loadWaveform",
      [&] { return loadWaveform(0, false, 0.25f, 1.0f, &hash); },
      disposeLoaded, alive);
  // The calls that walk the sound list after the failed loadWaveform calls.
  CHECK(finishesWithin(
            [] {
              stopAll();
              disposeAllSound();
            },
            5000),
        "stopAll / disposeAllSound after failed loadWaveform calls");
  loadProbe();
  loadPlayed();

  // Buffer stream: set up, then feed MP3 data (decoded on this thread).
  if (!mp3.empty()) {
    exportCountdown(
        "setBufferStream + addAudioDataStream (mp3)",
        [&] {
          PlayerErrors e = setBufferStream(&hash, 1u << 22, 0, 0.5, 44100, 2,
                                           BufferType::AUTO, nullptr, nullptr);
          if (e != noError) return e;
          for (size_t off = 0; off < mp3.size(); off += 4096) {
            const unsigned len = static_cast<unsigned>(
                std::min<size_t>(4096, mp3.size() - off));
            e = addAudioDataStream(hash, mp3.data() + off, len);
            if (e != noError) return e;
          }
          return setDataIsEnded(hash);
        },
        [&](PlayerErrors) {
          if (hash != 0) disposeSound(hash);
          hash = 0;
        },
        alive);
  }

  unsigned int busId = 0;
  exportCountdown(
      "createBus + busPlayOnEngine",
      [&] {
        busId = createBus();
        if (busId == 0) return unknownError;
        return busPlayOnEngine(busId, 1.0f, false, &handle);
      },
      [&](PlayerErrors) {
        if (busId != 0) destroyBus(busId);
        busId = 0;
      },
      alive);

  // A sound with a filter: the filter instance is created with the voice.
  addFilter(playHash, 0, EchoFilter, -1);
  exportCountdown(
      "play with a sound filter",
      [&] {
        return play(playHash, 0, 1.0f, 0.0f, false, false, 0, 0, -1, -1, 1.0f,
                    &handle);
      },
      stopVoice, alive);

  dispose();
}

struct Scenario {
  const char *name;
  void (*run)();
};
const Scenario kScenarios[] = {
    {"wav", scenarioWav},
    {"wavstream", scenarioWavStream},
    {"voices", scenarioVoices},
    {"voices_filter", scenarioVoicesWithFilter},
    {"voice_groups", scenarioVoiceGroups},
    {"voice_limit", scenarioVoiceLimit},
    {"birth_snapshot", scenarioBirthSnapshot},
    {"birth_stretch", scenarioBirthStretch},
    {"filter_global_add", [] { liveFilter(FilterTarget::global, false); }},
    {"filter_global_insert", [] { liveFilter(FilterTarget::global, true); }},
    {"filter_sound_add", [] { liveFilter(FilterTarget::sound, false); }},
    {"filter_sound_insert", [] { liveFilter(FilterTarget::sound, true); }},
    {"filter_bus_add", [] { liveFilter(FilterTarget::bus, false); }},
    {"filter_bus_insert", [] { liveFilter(FilterTarget::bus, true); }},
    {"filter_owner", scenarioFilterOwner},
    {"filter_sound_ring", [] { liveFilter(FilterTarget::sound, false, true); }},
    {"filter_bus_ring", [] { liveFilter(FilterTarget::bus, true, true); }},
    {"stream_decoders", scenarioStreamDecoders},
    {"bindings", scenarioBindings},
};

} // namespace

int main(int argc, char **argv) {
  robustness::parseArgs(argc, argv);
  const char *only = nullptr;
  for (int i = 1; i < argc; ++i) {
    if (argv[i][0] != '-') only = argv[i];
  }
  const char *assets = std::getenv("SOLOUD_TEST_ASSETS");
  if (assets != nullptr) gAssets = assets;

  for (const Scenario &s : kScenarios) {
    if (only != nullptr && std::strcmp(only, s.name) != 0) continue;
    std::printf("== %s\n", s.name);
    std::fflush(stdout);
    const pid_t pid = fork();
    if (pid == 0) {
      robustness::gChecks = 0;
      robustness::gFailures = 0;
      robustness::gKnownBugs = 0;
      s.run();
      std::printf("   %d checks, %d failures, %d known bugs\n",
                  robustness::gChecks.load(), robustness::gFailures.load(),
                  robustness::gKnownBugs.load());
      std::fflush(stdout);
      _exit(robustness::gFailures > 0 ? 1
                                      : (robustness::gKnownBugs > 0 ? 2 : 0));
    }
    // Generous: ASan builds walk thousands of allocation points.
    int status = 0;
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(900);
    pid_t done = 0;
    while ((done = waitpid(pid, &status, WNOHANG)) == 0 &&
           std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    ++robustness::gChecks;
    if (done == 0) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      ++robustness::gFailures;
      std::printf("  FAIL scenario %s timed out\n", s.name);
    } else if (WIFSIGNALED(status)) {
      ++robustness::gFailures;
      std::printf("  FAIL scenario %s crashed (signal %d)\n", s.name,
                  WTERMSIG(status));
    } else {
      const int code = WEXITSTATUS(status);
      if (code == 1 || code > kChildKnownBugExit) {
        ++robustness::gFailures;
        std::printf("  FAIL scenario %s (exit %d)\n", s.name, code);
      } else if (code == 2 || code == kChildKnownBugExit) {
        ++robustness::gKnownBugs;
      }
    }
    std::fflush(stdout);
  }
  return robustness::finish("out_of_memory_test");
}
