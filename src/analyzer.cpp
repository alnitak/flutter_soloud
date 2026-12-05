#include "analyzer.h"
#include "simd/simd_pcm.h"
#include "simd/soloud_simd.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace {

// Shared by every analyzer.
std::atomic<AnalyzerDataCallback> gDataCallback{nullptr};
// The smoothing of a bin that falls, and of a bin that rises.
std::atomic<float> gFftDecay{0.8f};
std::atomic<float> gFftAttack{0.0f};
std::atomic<float> gMinDecibels{-100.0f};
std::atomic<float> gMaxDecibels{-30.0f};
std::atomic<uint32_t> gNextSerial{0};
// Advanced by Analyzer::abandonDartDispatches().
std::atomic<uint32_t> gDartDispatchEpoch{0};
// See Analyzer::publishPlayheadFrame().
std::atomic<long long> gPlayheadFrame{-1};

#ifdef SOLOUD_ANALYZER_TEST_HOOKS
std::atomic<uint64_t> gWorkerPasses{0};
#endif

// The ring keeps four windows, and at least this many frames: a device
// callback can deliver thousands of frames at once.
constexpr size_t kMinRingFrames = 2048;
// A bus ring also keeps what the engine mixes ahead of the playhead, and this
// margin for the blocks a bus voice reads ahead of its output.
constexpr size_t kBusBlockMargin = 1024;

size_t nextPowerOfTwo(size_t value) {
  size_t power = 1;
  while (power < value) {
    power <<= 1;
  }
  return power;
}

float *allocFloats(size_t count) {
  auto *buffer =
      static_cast<float *>(pffft_aligned_malloc(count * sizeof(float)));
  if (buffer != nullptr) {
    std::memset(buffer, 0, count * sizeof(float));
  }
  return buffer;
}

void freeFloats(float *&buffer) {
  if (buffer != nullptr) {
    pffft_aligned_free(buffer);
    buffer = nullptr;
  }
}

static_assert(std::atomic<float>::is_always_lock_free,
              "the audio thread writes the ring, so it must not lock");

}  // namespace

/// The enabled analyzers and, on native, the one thread that analyzes and
/// dispatches all of them. A thread per analyzer would mean one thread per
/// visualized bus waking every few milliseconds.
///
/// Lock order: lifecycleMutex -> mutex -> the Dart callback gate, which the
/// worker takes inside the data callback. Neither lock is ever taken on the
/// audio thread, and nobody may wait for lifecycleMutex while holding the gate
/// exclusively, or a dispatch in progress could never finish.
class AnalyzerWorker {
 public:
  static AnalyzerWorker &get() {
    // Deliberately never destroyed, like the engine output's analyzer: the
    // audio thread and the worker can outlive static destruction.
    static AnalyzerWorker *worker = new AnalyzerWorker();
    return *worker;
  }

  /// Serializes enabling, disabling and destroying analyzers, and starting
  /// and stopping the thread. Every analyzer in [analyzers] stays alive while
  /// it is held: an analyzer removes itself under it before it is freed.
  std::mutex lifecycleMutex;

  /// Guards [analyzers]. The worker holds it while it analyzes them, so once
  /// remove() returns the worker no longer touches the analyzer removed.
  /// add() and remove() hold lifecycleMutex too, so either lock is enough to
  /// read the list.
  std::mutex mutex;
  std::vector<Analyzer *> analyzers;

  /// The caller holds lifecycleMutex.
  void add(Analyzer *analyzer) {
    std::lock_guard<std::mutex> lock(mutex);
    analyzer->m_nextDispatch = Analyzer::Clock::time_point{};
    analyzers.push_back(analyzer);
#ifndef __EMSCRIPTEN__
    if (!m_thread.joinable()) {
      m_stop = false;
      m_thread = std::thread(&AnalyzerWorker::run, this);
    }
#endif
  }

  /// The caller holds lifecycleMutex.
  void remove(Analyzer *analyzer) {
    std::lock_guard<std::mutex> lock(mutex);
    analyzers.erase(std::remove(analyzers.begin(), analyzers.end(), analyzer),
                    analyzers.end());
  }

  /// Join the thread if no analyzer is left. The caller holds lifecycleMutex.
  void stopIfIdle() {
#ifndef __EMSCRIPTEN__
    {
      std::lock_guard<std::mutex> lock(mutex);
      if (!analyzers.empty() || !m_thread.joinable()) {
        return;
      }
      m_stop = true;
    }
    m_wake.notify_all();
    m_thread.join();
#endif
  }

 private:
  AnalyzerWorker() = default;

#ifndef __EMSCRIPTEN__
  void run() {
    // Each analyzer sends at most one packet every kDispatchInterval (about
    // 80 per second, to match display refresh without flooding the Dart event
    // queue), and is checked for a new window every kPollInterval. Once none
    // has had a new window for kIdleAfter -- nothing is captured while the
    // device is stopped or every visualized source is paused -- they are only
    // checked every kIdlePollInterval, instead of waking the CPU hundreds of
    // times a second for nothing.
    constexpr auto kPollInterval = std::chrono::milliseconds(3);
    constexpr auto kDispatchInterval = std::chrono::milliseconds(12);
    constexpr auto kIdleAfter = std::chrono::milliseconds(200);
    constexpr auto kIdlePollInterval = std::chrono::milliseconds(50);

    std::unique_lock<std::mutex> lock(mutex);
    auto lastWindow = Analyzer::Clock::now();
    while (!m_stop) {
      const auto now = Analyzer::Clock::now();
      for (Analyzer *analyzer : analyzers) {
        if (now < analyzer->m_nextDispatch ||
            analyzer->isDartDispatchInFlight()) {
          continue;
        }
        float *packet = analyzer->m_packet[0];
        if (analyzer->analyzeLatestWindow(packet)) {
          analyzer->dispatch(packet);
          analyzer->m_nextDispatch = now + kDispatchInterval;
          lastWindow = now;
        }
      }
#ifdef SOLOUD_ANALYZER_TEST_HOOKS
      gWorkerPasses.fetch_add(1, std::memory_order_relaxed);
#endif
      const auto interval =
          now - lastWindow < kIdleAfter ? kPollInterval : kIdlePollInterval;
      m_wake.wait_for(lock, interval, [this] { return m_stop; });
    }
  }

  std::condition_variable m_wake;
  // Guarded by mutex.
  bool m_stop = false;
  // Guarded by lifecycleMutex.
  std::thread m_thread;
#endif
};

Analyzer &Analyzer::instance() {
  // Deliberately never destroyed: the audio thread can outlive static
  // destruction.
  static Analyzer *engineOutput = new Analyzer(kEngineSourceId);
  return *engineOutput;
}

Analyzer::Analyzer(int32_t sourceId, unsigned int aheadFrames)
    : m_sourceId(sourceId), m_aheadFrames(aheadFrames) {
  for (auto &peak : m_channelPeak) {
    peak.store(0.0f, std::memory_order_relaxed);
  }
}

Analyzer::~Analyzer() {
  setVisualizationEnabled(false);
}

bool Analyzer::isVisualizationEnabled() const {
  return m_running.load(std::memory_order_acquire);
}

float Analyzer::getChannelPeak(int channel) const {
  if (channel < 0 || channel >= kMaxChannels) {
    return 0.0f;
  }
  return m_channelPeak[channel].load(std::memory_order_relaxed);
}

void Analyzer::setSmoothing(float decay, float attack) {
  if (decay < 0.0f) decay = 0.0f;
  if (decay > 1.0f) decay = 1.0f;
  if (attack < 0.0f) attack = 0.0f;
  if (attack > 1.0f) attack = 1.0f;
  gFftDecay.store(decay, std::memory_order_relaxed);
  gFftAttack.store(attack, std::memory_order_relaxed);
}

void Analyzer::setMinMaxDecibels(float minDecibels, float maxDecibels) {
  if (minDecibels < maxDecibels) {
    gMinDecibels.store(minDecibels, std::memory_order_relaxed);
    gMaxDecibels.store(maxDecibels, std::memory_order_relaxed);
  }
}

void Analyzer::publishPlayheadFrame(long long frame) {
  gPlayheadFrame.store(frame, std::memory_order_release);
}

void Analyzer::setDataCallback(AnalyzerDataCallback callback) {
  gDataCallback.store(callback, std::memory_order_release);
}

void Analyzer::disableAll(const std::function<bool()> &shouldDisable) {
  AnalyzerWorker &worker = AnalyzerWorker::get();
  std::lock_guard<std::mutex> lifecycle(worker.lifecycleMutex);
  if (shouldDisable && !shouldDisable()) {
    return;
  }
  std::vector<Analyzer *> enabled;
  {
    std::lock_guard<std::mutex> lock(worker.mutex);
    enabled = worker.analyzers;
  }
  for (Analyzer *analyzer : enabled) {
    analyzer->disableLocked(/*stopIdleWorker=*/false);
  }
  worker.stopIfIdle();
}

void Analyzer::beginDartDispatch(const float *copy) {
  // The epoch first: until the packet is published the analyzer is not in
  // flight, whatever the epoch says.
  m_dartDispatchEpoch.store(gDartDispatchEpoch.load(std::memory_order_acquire),
                            std::memory_order_relaxed);
  m_dartPacket.store(copy, std::memory_order_release);
}

bool Analyzer::isDartDispatchInFlight() const {
  return m_dartPacket.load(std::memory_order_acquire) != nullptr &&
         m_dartDispatchEpoch.load(std::memory_order_relaxed) ==
             gDartDispatchEpoch.load(std::memory_order_acquire);
}

void Analyzer::finishDartDispatch(const float *copy) {
  if (copy == nullptr) {
    return;
  }
  // lifecycleMutex rather than mutex, which the worker holds across a whole
  // pass: Dart reports from its event loop and should not wait for one. It
  // keeps every listed analyzer alive and the list unchanged.
  AnalyzerWorker &worker = AnalyzerWorker::get();
  std::lock_guard<std::mutex> lifecycle(worker.lifecycleMutex);
  for (Analyzer *analyzer : worker.analyzers) {
    const float *expected = copy;
    if (analyzer->m_dartPacket.compare_exchange_strong(
            expected, nullptr, std::memory_order_acq_rel)) {
      return;
    }
  }
}

void Analyzer::abandonDartDispatches() {
  gDartDispatchEpoch.fetch_add(1, std::memory_order_acq_rel);
}

#ifdef SOLOUD_ANALYZER_TEST_HOOKS
uint64_t Analyzer::workerPassesForTest() {
  return gWorkerPasses.load(std::memory_order_relaxed);
}
#endif

bool Analyzer::finishWebDispatch(int32_t sourceId, uint32_t serial) {
  AnalyzerWorker &worker = AnalyzerWorker::get();
  std::lock_guard<std::mutex> lock(worker.mutex);
  for (Analyzer *analyzer : worker.analyzers) {
    if (analyzer->m_sourceId == sourceId && analyzer->m_serial == serial) {
      analyzer->m_dispatchInFlight.store(false, std::memory_order_release);
      return true;
    }
  }
  return false;
}

PlayerErrors Analyzer::setVisualizationEnabled(
    bool enabled,
    int windowSize,
    VisualizationKind kind,
    int channel,
    int channels) {
  if (enabled) {
    // Validate before touching what is running.
    if (windowSize < 128 || windowSize > 8192 ||
        (windowSize & (windowSize - 1)) != 0) {
      return invalidParameter;
    }
    if (kind < VISUALIZATION_WAVE || kind > VISUALIZATION_WAVE_AND_FFT) {
      return invalidParameter;
    }
    if (channels <= 0 || channels > kMaxChannels) {
      return invalidParameter;
    }
    // Merged, all, or one of the analyzed audio's channels.
    if (channel < VISUALIZATION_CHANNEL_ALL || channel >= channels) {
      return invalidParameter;
    }
  }

  AnalyzerWorker &worker = AnalyzerWorker::get();
  std::lock_guard<std::mutex> lifecycle(worker.lifecycleMutex);
  if (!enabled) {
    disableLocked(/*stopIdleWorker=*/true);
    return noError;
  }

  // Restart with the new settings, keeping the worker up meanwhile.
  disableLocked(/*stopIdleWorker=*/false);
  const PlayerErrors error = enableLocked(windowSize, kind, channel, channels);
  if (error != noError) {
    worker.stopIfIdle();
  }
  return error;
}

PlayerErrors Analyzer::enableLocked(int windowSize,
                                    VisualizationKind kind,
                                    int channel,
                                    int channels) {
  m_windowSize = windowSize;
  m_kind = kind;
  m_channelSelection = channel;
  m_lanes = channels;
  m_activeChannels = (channel == VISUALIZATION_CHANNEL_ALL) ? channels : 1;
  m_waveSamples = (kind != VISUALIZATION_FFT) ? windowSize : 0;
  m_fftSamples = (kind != VISUALIZATION_WAVE) ? windowSize / 2 : 0;
  size_t ringFrames =
      std::max(static_cast<size_t>(windowSize) * 4, kMinRingFrames);
  if (m_aheadFrames > 0) {
    ringFrames = std::max(ringFrames, static_cast<size_t>(windowSize) +
                                          m_aheadFrames + kBusBlockMargin);
  }
  m_ringFrames = nextPowerOfTwo(ringFrames);

  // Value-initialized, so the ring starts out silent.
  m_ring = new (std::nothrow)
      std::atomic<float>[static_cast<size_t>(m_lanes) * m_ringFrames]();
  if (m_ring == nullptr) {
    cleanupBuffers();
    return outOfMemory;
  }

  for (int c = 0; c < m_activeChannels; c++) {
    m_window[c] = allocFloats(m_windowSize);
    if (m_window[c] == nullptr) {
      cleanupBuffers();
      return outOfMemory;
    }
  }
  m_laneScratch = allocFloats(m_windowSize);
  if (m_laneScratch == nullptr) {
    cleanupBuffers();
    return outOfMemory;
  }

  if (m_fftSamples > 0) {
    m_pffftSetup = pffft_new_setup(m_windowSize, PFFFT_REAL);
    m_windowTable = allocFloats(m_windowSize);
    m_windowedInput = allocFloats(m_windowSize);
    m_fftOutput = allocFloats(m_windowSize);
    m_fftWork = allocFloats(m_windowSize);
    if (m_pffftSetup == nullptr || m_windowTable == nullptr ||
        m_windowedInput == nullptr || m_fftOutput == nullptr ||
        m_fftWork == nullptr) {
      cleanupBuffers();
      return outOfMemory;
    }
    for (int c = 0; c < m_activeChannels; c++) {
      m_fftSmoothed[c] = allocFloats(m_fftSamples);
      if (m_fftSmoothed[c] == nullptr) {
        cleanupBuffers();
        return outOfMemory;
      }
    }

    // Precompute the Blackman window.
    const float alpha = 0.16f;
    const float a0 = 0.5f * (1.0f - alpha);
    const float a1 = 0.5f;
    const float a2 = 0.5f * alpha;
    const float denom = static_cast<float>(m_windowSize - 1);
    for (int i = 0; i < m_windowSize; i++) {
      m_windowTable[i] = a0 -
                         a1 * cosf(2.0f * static_cast<float>(M_PI) * static_cast<float>(i) / denom) +
                         a2 * cosf(4.0f * static_cast<float>(M_PI) * static_cast<float>(i) / denom);
    }
  }

  const size_t packetFloats = static_cast<size_t>(m_activeChannels) *
                              (m_waveSamples + m_fftSamples);
  for (auto &packet : m_packet) {
    packet = allocFloats(packetFloats);
    if (packet == nullptr) {
      cleanupBuffers();
      return outOfMemory;
    }
  }

  m_capturedChannels.store(channels, std::memory_order_relaxed);
  m_writeSeq.store(0, std::memory_order_relaxed);
  m_followsPlayhead.store(false, std::memory_order_relaxed);
  m_writtenEnd.store(-1, std::memory_order_relaxed);
  m_firstFrame.store(-1, std::memory_order_relaxed);
  m_readEnd = -1;
  m_packetIndex = 0;
  m_dispatchInFlight.store(false, std::memory_order_relaxed);
  m_dartPacket.store(nullptr, std::memory_order_relaxed);
  m_serial = gNextSerial.fetch_add(1, std::memory_order_relaxed) + 1;
  m_running.store(true, std::memory_order_release);
  AnalyzerWorker::get().add(this);
  return noError;
}

void Analyzer::disableLocked(bool stopIdleWorker) {
  AnalyzerWorker &worker = AnalyzerWorker::get();
  if (m_running.load(std::memory_order_acquire)) {
    // seq_cst pairs with capture(): either a capture sees m_running false, or
    // the loop below sees it in flight. With weaker orderings both could miss
    // the other, and the buffers would be freed under the audio thread.
    m_running.store(false, std::memory_order_seq_cst);
    // Waits out the worker's pass over this analyzer.
    worker.remove(this);
    while (m_inFlightAudioCallbacks.load(std::memory_order_seq_cst) > 0) {
      std::this_thread::yield();
    }
    cleanupBuffers();
    for (auto &peak : m_channelPeak) {
      peak.store(0.0f, std::memory_order_relaxed);
    }
  }
  if (stopIdleWorker) {
    worker.stopIfIdle();
  }
}

void Analyzer::cleanupBuffers() {
  if (m_pffftSetup != nullptr) {
    pffft_destroy_setup(m_pffftSetup);
    m_pffftSetup = nullptr;
  }
  freeFloats(m_windowTable);
  freeFloats(m_windowedInput);
  freeFloats(m_fftOutput);
  freeFloats(m_fftWork);
  freeFloats(m_laneScratch);
  delete[] m_ring;
  m_ring = nullptr;
  for (int c = 0; c < kMaxChannels; c++) {
    freeFloats(m_window[c]);
    freeFloats(m_fftSmoothed[c]);
  }
  for (auto &packet : m_packet) {
    freeFloats(packet);
  }
}

void Analyzer::onAudioData(const float *data, unsigned int frames, int channels) {
  capture(data, frames, static_cast<size_t>(channels > 0 ? channels : 1), 1,
          channels, -1, 1.0f);
}

void Analyzer::onBusAudio(const float *aBuffer,
                          unsigned int aSamples,
                          unsigned int aStride,
                          unsigned int aChannels,
                          long long aFrame,
                          float aGain) {
  if (aFrame < 0) {
    return;
  }
  // Mixed ahead of the device with the render-ahead ring: analyzed up to the
  // playhead from now on.
  m_followsPlayhead.store(true, std::memory_order_relaxed);
  capture(aBuffer, aSamples, 1, aStride, static_cast<int>(aChannels), aFrame,
          aGain);
}

bool Analyzer::admitCapture() {
  if (!m_running.load(std::memory_order_acquire)) {
    return false;
  }
  m_inFlightAudioCallbacks.fetch_add(1, std::memory_order_seq_cst);
  if (!m_running.load(std::memory_order_seq_cst)) {
    m_inFlightAudioCallbacks.fetch_sub(1, std::memory_order_release);
    return false;
  }
  return true;
}

void Analyzer::capture(const float *data,
                       unsigned int frames,
                       size_t frameStep,
                       size_t channelStep,
                       int channels,
                       long long frame,
                       float gain) {
  if (data == nullptr || frames == 0 || channels <= 0 || !admitCapture()) {
    return;
  }

  const long long ringFrames = static_cast<long long>(m_ringFrames);
  const size_t mask = m_ringFrames - 1;
  const long long count = static_cast<long long>(frames);
  long long written = m_writtenEnd.load(std::memory_order_relaxed);
  if (frame < 0) {
    // In sequence: the frames the device reads follow each other.
    frame = written < 0 ? 0 : written;
  }

  // Seqlock: odd while writing, so a window copied meanwhile is dropped.
  const uint32_t seq = m_writeSeq.load(std::memory_order_relaxed);
  m_writeSeq.store(seq + 1, std::memory_order_relaxed);
  std::atomic_thread_fence(std::memory_order_release);

  auto zero = [&](long long from, long long to) {
    for (int c = 0; c < m_lanes; c++) {
      std::atomic<float> *lane = m_ring + static_cast<size_t>(c) * m_ringFrames;
      for (long long f = from; f < to; ++f) {
        lane[static_cast<size_t>(f) & mask].store(0.0f, std::memory_order_relaxed);
      }
    }
  };

  if (written < 0 || frame + count < written - ringFrames) {
    // The first block, or the engine clock started over.
    m_firstFrame.store(frame, std::memory_order_relaxed);
    written = frame;
  } else if (frame > written) {
    // Nothing was mixed through the bus in between: silence.
    zero(std::max(written, frame - ringFrames), frame);
  }

  // Only the newest ringFrames frames can ever be analyzed.
  const long long from = frame + std::max(0LL, count - ringFrames);
  const long long to = frame + count;
  const int captured = std::min(channels, m_lanes);
  for (int c = 0; c < m_lanes; c++) {
    std::atomic<float> *lane = m_ring + static_cast<size_t>(c) * m_ringFrames;
    if (c >= captured) {
      for (long long f = from; f < to; ++f) {
        lane[static_cast<size_t>(f) & mask].store(0.0f, std::memory_order_relaxed);
      }
      continue;
    }
    const float *src = data + static_cast<size_t>(c) * channelStep;
    for (long long f = from; f < to; ++f) {
      const float v = src[static_cast<size_t>(f - frame) * frameStep] * gain;
      lane[static_cast<size_t>(f) & mask].store(v, std::memory_order_relaxed);
    }
  }
  m_capturedChannels.store(captured, std::memory_order_relaxed);
  m_writtenEnd.store(std::max(written, to), std::memory_order_relaxed);
  m_writeSeq.store(seq + 2, std::memory_order_release);

#ifdef __EMSCRIPTEN__
  analyzeOnAudioThread();
#endif

  m_inFlightAudioCallbacks.fetch_sub(1, std::memory_order_release);
}

#ifdef __EMSCRIPTEN__
void Analyzer::analyzeOnAudioThread() {
  if (m_dispatchInFlight.load(std::memory_order_acquire)) {
    return;
  }
  const int next = (m_packetIndex + 1) % kPacketBuffers;
  float *packet = m_packet[next];
  if (!analyzeLatestWindow(packet)) {
    return;
  }
  m_packetIndex = next;
  dispatch(packet);
}
#endif

bool Analyzer::pickWindow(size_t &pos0, long long &end, uint32_t &seq) {
  seq = m_writeSeq.load(std::memory_order_acquire);
  if ((seq & 1u) != 0) {
    return false;
  }
  const long long written = m_writtenEnd.load(std::memory_order_relaxed);
  const long long first = m_firstFrame.load(std::memory_order_relaxed);
  if (written < 0 || first < 0) {
    return false;
  }
  // A bus up to the playhead with the render-ahead ring; otherwise up to the
  // newest frame, which is then what the device is reading.
  const long long playhead = gPlayheadFrame.load(std::memory_order_acquire);
  end = (m_followsPlayhead.load(std::memory_order_relaxed) && playhead >= 0 &&
         playhead < written)
            ? playhead
            : written;
  const long long window = static_cast<long long>(m_windowSize);
  if (m_readEnd > end) {
    // The engine clock started over.
    m_readEnd = -1;
  }
  // Only analyze a full window of audio since the previous one.
  if (m_readEnd >= 0 && end - m_readEnd < window) {
    return false;
  }
  const long long start = end - window;
  if (start < first ||
      written - start > static_cast<long long>(m_ringFrames)) {
    return false;
  }
  pos0 = static_cast<size_t>(start) & (m_ringFrames - 1);
  return true;
}

bool Analyzer::analyzeLatestWindow(float *packet) {
  const size_t windowSize = static_cast<size_t>(m_windowSize);
  size_t pos0 = 0;
  long long end = 0;
  uint32_t seq = 0;
  if (!pickWindow(pos0, end, seq)) {
    return false;
  }

  soloud_simd::ScopedFlushDenormals flushDenormals;

  const size_t span1 = std::min(windowSize, m_ringFrames - pos0);
  const size_t span2 = windowSize - span1;

  auto copyLaneWindow = [this, pos0, span1, span2](int laneIdx, float *dst) {
    const std::atomic<float> *lane =
        m_ring + static_cast<size_t>(laneIdx) * m_ringFrames;
    for (size_t i = 0; i < span1; ++i) {
      dst[i] = lane[pos0 + i].load(std::memory_order_relaxed);
    }
    for (size_t i = 0; i < span2; ++i) {
      dst[span1 + i] = lane[i].load(std::memory_order_relaxed);
    }
  };

  float peaks[kMaxChannels] = {0};

  // The latest window of each packet channel.
  if (m_channelSelection == VISUALIZATION_CHANNEL_MERGED) {
    // The average of the captured channels, which is how miniaudio downmixes
    // to mono.
    const int count = std::max(
        1, std::min(m_capturedChannels.load(std::memory_order_relaxed), m_lanes));
    float *out = m_window[0];
    copyLaneWindow(0, out);
    peaks[0] = SoLoud::peakAbsF32(out, windowSize);

    for (int c = 1; c < m_lanes; c++) {
      copyLaneWindow(c, m_laneScratch);
      peaks[c] = SoLoud::peakAbsF32(m_laneScratch, windowSize);
      if (c < count) {
        size_t i = 0;
#if defined(SOLOUD_SIMD_ENABLED)
        for (; i + 4 <= windowSize; i += 4) {
          (soloud_simd::f32x4::loadu(out + i) +
           soloud_simd::f32x4::loadu(m_laneScratch + i))
              .storeu(out + i);
        }
#endif
        for (; i < windowSize; i++) {
          out[i] += m_laneScratch[i];
        }
      }
    }
    if (count > 1) {
      const float scale = 1.0f / static_cast<float>(count);
      size_t i = 0;
#if defined(SOLOUD_SIMD_ENABLED)
      const soloud_simd::f32x4 vScale = soloud_simd::f32x4::splat(scale);
      for (; i + 4 <= windowSize; i += 4) {
        (soloud_simd::f32x4::loadu(out + i) * vScale).storeu(out + i);
      }
#endif
      for (; i < windowSize; i++) {
        out[i] *= scale;
      }
    }
  } else if (m_channelSelection == VISUALIZATION_CHANNEL_ALL) {
    for (int c = 0; c < m_lanes; c++) {
      float *dst = (c < m_activeChannels) ? m_window[c] : m_laneScratch;
      copyLaneWindow(c, dst);
      peaks[c] = SoLoud::peakAbsF32(dst, windowSize);
    }
  } else {
    for (int c = 0; c < m_lanes; c++) {
      float *dst = (c == m_channelSelection) ? m_window[0] : m_laneScratch;
      copyLaneWindow(c, dst);
      peaks[c] = SoLoud::peakAbsF32(dst, windowSize);
    }
  }

  // The audio thread may have written during the copy: a bus writes ahead of
  // the window, but a re-mix rewrites frames up to the playhead, and the ring
  // wraps. Drop any copy made while a block was written; a newer one comes
  // next.
  std::atomic_thread_fence(std::memory_order_acquire);
  if (m_writeSeq.load(std::memory_order_relaxed) != seq) {
    return false;
  }
  m_readEnd = end;
  for (int c = 0; c < m_lanes; c++) {
    m_channelPeak[c].store(peaks[c], std::memory_order_relaxed);
  }

  if (m_waveSamples > 0) {
    for (int c = 0; c < m_activeChannels; c++) {
      std::memcpy(packet + static_cast<size_t>(c) * m_waveSamples, m_window[c],
                  windowSize * sizeof(float));
    }
  }

  if (m_fftSamples > 0) {
    float *fft = packet + static_cast<size_t>(m_activeChannels) * m_waveSamples;
    for (int c = 0; c < m_activeChannels; c++) {
      const float *winSrc = m_window[c];
      size_t i = 0;
#if defined(SOLOUD_SIMD_ENABLED)
      for (; i + 4 <= windowSize; i += 4) {
        (soloud_simd::f32x4::loadu(winSrc + i) *
         soloud_simd::f32x4::loadu(m_windowTable + i))
            .storeu(m_windowedInput + i);
      }
#endif
      for (; i < windowSize; i++) {
        m_windowedInput[i] = winSrc[i] * m_windowTable[i];
      }
      pffft_transform_ordered(
          m_pffftSetup,
          m_windowedInput,
          m_fftOutput,
          m_fftWork,
          PFFFT_FORWARD);
      computeFftMagnitudes(c, fft + static_cast<size_t>(c) * m_fftSamples);
    }
  }
  return true;
}

/// Computes FFT magnitudes normalized to [0.0, 1.0] conforming to the
/// W3C Web Audio API specification for AnalyserNode:
/// - FFT Windowing and Smoothing over Time:
///   https://www.w3.org/TR/webaudio/#fft-windowing-and-smoothing-over-time
/// - AnalyserNode.getByteFrequencyData:
///   https://www.w3.org/TR/webaudio/#dom-analysernode-getbytefrequencydata
///
/// Algorithm:
/// 1. Normalized linear DFT magnitude: |X[k]| = sqrt(real^2 + imag^2) / N
///    (for DC bin 0: |X[0]| = |real[0]| / N).
/// 2. Temporal smoothing on linear magnitude:
///    X_smoothed[k] = tau * X_smoothed_prev[k] + (1 - tau) * |X[k]|
///    where tau is the attack for a bin that rises and the decay for a bin
///    that falls. The W3C smoothing has one tau: attack equal to decay.
/// 3. Conversion to decibels:
///    dB[k] = 20 * log10(X_smoothed[k])
/// 4. Linear scaling from [minDecibels, maxDecibels] to [0.0, 1.0]:
///    val = (dB[k] - minDecibels) / (maxDecibels - minDecibels), clamped to [0.0, 1.0].
void Analyzer::computeFftMagnitudes(int channelIdx, float *magnitudes) {
  const int numBins = m_fftSamples;
  const float norm = 1.0f / static_cast<float>(m_windowSize);
  const float decay = gFftDecay.load(std::memory_order_relaxed);
  const float attack = gFftAttack.load(std::memory_order_relaxed);
  const float minDb = gMinDecibels.load(std::memory_order_relaxed);
  const float maxDb = gMaxDecibels.load(std::memory_order_relaxed);
  const float range = maxDb - minDb;
  const float invRange = (range > 0.0f) ? (1.0f / range) : 1.0f;
  float *smoothed = m_fftSmoothed[channelIdx];

  // Magnitude threshold corresponding to minDecibels (e.g. 10^(-100/20) = 1e-5)
  // Any magnitude below or equal to minMag yields val = 0.0f.
  const float minMag = powf(10.0f, minDb / 20.0f);
  constexpr float kLog2ToDb = 6.020599913279624f;

  // A bin that rises moves by the attack, a bin that falls by the decay.
  auto smoothToward = [&](float prev, float mag) {
    const float tau = mag > prev ? attack : decay;
    return tau * prev + (1.0f - tau) * mag;
  };

  auto normalize = [&](float smoothedMag) {
    if (smoothedMag <= minMag) {
      return 0.0f;
    }
    const float db = kLog2ToDb * soloud_simd::fast_log2(smoothedMag);
    float val = (db - minDb) * invRange;
    if (val < 0.0f) val = 0.0f;
    else if (val > 1.0f) val = 1.0f;
    return val;
  };

  // DC component (bin 0)
  const float dcMag = fabsf(m_fftOutput[0]) * norm;
  smoothed[0] = smoothToward(smoothed[0], dcMag);
  magnitudes[0] = normalize(smoothed[0]);

  int k = 1;
#if defined(SOLOUD_SIMD_ENABLED)
  const soloud_simd::f32x4 vNorm = soloud_simd::f32x4::splat(norm);
  const soloud_simd::f32x4 vDecay = soloud_simd::f32x4::splat(decay);
  const soloud_simd::f32x4 vOneMinusDecay =
      soloud_simd::f32x4::splat(1.0f - decay);
  const soloud_simd::f32x4 vAttack = soloud_simd::f32x4::splat(attack);
  const soloud_simd::f32x4 vOneMinusAttack =
      soloud_simd::f32x4::splat(1.0f - attack);
  for (; k + 4 <= numBins; k += 4) {
    alignas(16) float reArr[4];
    alignas(16) float imArr[4];
    const float *p = m_fftOutput + 2 * k;
    reArr[0] = p[0]; imArr[0] = p[1];
    reArr[1] = p[2]; imArr[1] = p[3];
    reArr[2] = p[4]; imArr[2] = p[5];
    reArr[3] = p[6]; imArr[3] = p[7];
    const soloud_simd::f32x4 re = soloud_simd::f32x4::loadu(reArr);
    const soloud_simd::f32x4 im = soloud_simd::f32x4::loadu(imArr);
    const soloud_simd::f32x4 mag =
        soloud_simd::sqrt(soloud_simd::fma(re, re, im * im)) * vNorm;
    const soloud_simd::f32x4 prev = soloud_simd::f32x4::loadu(smoothed + k);
    // Both smoothings lie between prev and mag, and the one with the
    // smaller factor is the nearer to mag: the attack applies to a bin that
    // rises, so it is the larger of the two when attack <= decay.
    const soloud_simd::f32x4 up = soloud_simd::fma(
        soloud_simd::mul(vOneMinusAttack, mag), vAttack, prev);
    const soloud_simd::f32x4 down = soloud_simd::fma(
        soloud_simd::mul(vOneMinusDecay, mag), vDecay, prev);
    const soloud_simd::f32x4 sm = attack <= decay
                                      ? soloud_simd::max(up, down)
                                      : soloud_simd::min(up, down);
    sm.storeu(smoothed + k);
    magnitudes[k + 0] = normalize(smoothed[k + 0]);
    magnitudes[k + 1] = normalize(smoothed[k + 1]);
    magnitudes[k + 2] = normalize(smoothed[k + 2]);
    magnitudes[k + 3] = normalize(smoothed[k + 3]);
  }
#endif

  // Remaining frequency bins
  for (; k < numBins; k++) {
    const float real = m_fftOutput[2 * k];
    const float imag = m_fftOutput[2 * k + 1];
    const float mag = sqrtf(real * real + imag * imag) * norm;

    // Temporal smoothing on linear magnitude.
    smoothed[k] = smoothToward(smoothed[k], mag);
    magnitudes[k] = normalize(smoothed[k]);
  }
}

void Analyzer::dispatch(const float *packet) {
  const auto callback = gDataCallback.load(std::memory_order_acquire);
  if (callback == nullptr) {
    return;
  }
  callback(*this, packet, m_activeChannels, m_waveSamples, m_fftSamples);
}
