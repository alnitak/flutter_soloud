#ifndef ANALYZER_H
#define ANALYZER_H

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>

#include "enums.h"
#include "pffft/pffft.h"
#include "soloud/include/soloud_bus.h"

class Analyzer;
class AnalyzerWorker;

/// Hands one analyzed window of [source] to Dart.
///
/// [data] holds [channelCount] wave windows of [waveSamples] floats, followed
/// by [channelCount] FFT windows of [fftSamples] floats. A count is 0 when its
/// kind is not computed. On native [data] is only valid during the call, and a
/// callback that hands Dart a copy reports it with
/// [Analyzer::beginDartDispatch]. On the web it stays valid until the main
/// thread has delivered it, see [Analyzer::tryBeginDispatch].
typedef void (*AnalyzerDataCallback)(Analyzer &source,
                                     const float *data,
                                     int32_t channelCount,
                                     int32_t waveSamples,
                                     int32_t fftSamples);

/// Audio visualizer and frequency analyzer backed by PFFFT.
///
/// One instance analyzes the engine's mixed output ([instance]) and each mixing
/// bus with visualization enabled has its own. Captured audio goes into a
/// lock-free SPSC ring with one lane per channel. On native a single worker
/// thread shared by every instance takes the latest window of each one about
/// every 12 ms, downmixes or picks the selected channel, applies a Blackman
/// window, runs a real FFT, smooths it over time and hands the result to Dart.
/// On the web there are no threads, so the window is analyzed on the audio
/// thread right after it is captured.
///
/// Packets are only produced from new audio: when nothing is captured (a
/// paused or stopped bus, or a stopped device) nothing is sent, rather than
/// the last window again.
///
/// The engine output is captured as the device reads it, so its latest window
/// is what is being heard. A bus is captured when it is mixed, after its own
/// filters and scaled by its volume: with the render-ahead ring that is ahead
/// of the device. Its ring is indexed by engine frame, and the window analyzed
/// is the one that ends at the playhead the device callback publishes
/// ([publishPlayheadFrame]), so a bus is in time with what is heard too, and a
/// new window comes with every device period. A retroactive re-mix writes its
/// frames again, as they now sound.
class Analyzer : public SoLoud::BusAudioTap {
 public:
  static constexpr int kMaxChannels = 8;

  /// The source id of the engine output. A bus uses its bus id, never 0.
  static constexpr int32_t kEngineSourceId = 0;

  /// The analyzer of the engine's mixed output.
  static Analyzer &instance();

  /// [aheadFrames] is how far ahead of the playhead the engine mixes a bus:
  /// its render-ahead ring capacity plus a mix buffer. Only used by a bus
  /// analyzer ([sourceId] not [kEngineSourceId]), to keep the frames up to
  /// the playhead while newer ones are written.
  explicit Analyzer(int32_t sourceId, unsigned int aheadFrames = 0);
  ~Analyzer() override;

  Analyzer(const Analyzer &) = delete;
  Analyzer &operator=(const Analyzer &) = delete;

  /// Start or stop visualization. Starting while running restarts it with
  /// the new settings.
  ///
  /// [enabled] whether visualization is enabled.
  /// [windowSize] power of two from 128 to 8192 (default 256).
  /// [kind] wave only, FFT only, or wave and FFT.
  /// [channel] VISUALIZATION_CHANNEL_MERGED (-1), VISUALIZATION_CHANNEL_ALL
  /// (-2), or a specific channel index below [channels].
  /// [channels] channel count of the analyzed audio.
  ///
  /// Invalid parameters are reported before anything changes.
  PlayerErrors setVisualizationEnabled(
      bool enabled,
      int windowSize = 256,
      VisualizationKind kind = VISUALIZATION_WAVE_AND_FFT,
      int channel = VISUALIZATION_CHANNEL_MERGED,
      int channels = 2);

  /// True if visualization is currently active.
  bool isVisualizationEnabled() const;

  /// The peak (largest absolute sample) of [channel] over the latest analyzed
  /// window, whatever the channel selection. 0 for an invalid channel or
  /// while disabled. Holds its value while nothing is captured.
  float getChannelPeak(int channel) const;

  int32_t sourceId() const { return m_sourceId; }
  int windowSize() const { return m_windowSize; }
  VisualizationKind kind() const { return m_kind; }
  int channelSelection() const { return m_channelSelection; }

  /// Interleaved frames from the audio thread: the engine output, from the
  /// device callback.
  void onAudioData(const float *data, unsigned int frames, int channels);

  /// SoLoud::BusAudioTap: planar frames that leave a bus, after its filters,
  /// starting at engine frame [aFrame], on the audio thread. They are stored
  /// scaled by [aGain], the bus volume.
  void onBusAudio(const float *aBuffer,
                  unsigned int aSamples,
                  unsigned int aStride,
                  unsigned int aChannels,
                  long long aFrame,
                  float aGain) override;

  /// The engine frame at the end of what the device has read, from the
  /// device callback (SoLoud::Soloud::ringPlayheadFrame_internal()), or -1
  /// when the device reads what is mixed at once (no render-ahead ring). The
  /// bus analyzers analyze up to it.
  static void publishPlayheadFrame(long long frame);

  /// Set the FFT smoothing of every analyzer, each factor in [0.0, 1.0]:
  /// [decay] for a bin that falls, [attack] for a bin that rises. 0 follows
  /// the new magnitude at once, 1 never moves. With [attack] equal to
  /// [decay] this is the smoothing of the W3C Web Audio API AnalyserNode.
  /// An analyzer with a smoothing of its own ([setOwnSmoothing]) ignores it.
  static void setSmoothing(float decay, float attack = 0.0f);

  /// Give this analyzer an FFT smoothing of its own, in place of the one
  /// every analyzer shares ([setSmoothing]). Takes effect with the next
  /// window, running or not.
  void setOwnSmoothing(float decay, float attack = 0.0f);

  /// Go back to the smoothing every analyzer shares.
  void clearOwnSmoothing();

  /// Set the FFT decibel range [minDecibels, maxDecibels] for magnitude
  /// normalization, for every analyzer. Conforms to W3C Web Audio API
  /// (default: minDecibels = -100.0f, maxDecibels = -30.0f).
  static void setMinMaxDecibels(float minDecibels, float maxDecibels);

  /// Set the callback every analyzer hands its windows to.
  static void setDataCallback(AnalyzerDataCallback callback);

  /// Disable every analyzer, the engine output's and the buses', and stop the
  /// worker thread. The bus analyzers stay attached to their buses, disabled,
  /// until the buses release them.
  ///
  /// [shouldDisable], when given, is checked under the lock that enabling an
  /// analyzer takes, and nothing is disabled unless it returns true.
  static void disableAll(const std::function<bool()> &shouldDisable = nullptr);

  /// Native: called by the data callback, on the worker thread, with the copy
  /// of the packet it is handing Dart. Until Dart reports that copy done
  /// ([finishDartDispatch]) the worker leaves this analyzer alone, so an
  /// isolate that falls behind (a long frame, a paused debugger) is sent
  /// fewer, newer packets rather than a queue that grows without bound.
  void beginDartDispatch(const float *copy);

  /// Native: Dart is done with [copy], which the caller then frees. Lets the
  /// analyzer that sent it send its next packet, unless it has since been
  /// disabled or restarted, or the dispatch abandoned.
  ///
  /// A copy is only freed after this returns, and only one analyzer can hold
  /// a given address while it is allocated, so the match is unambiguous.
  ///
  /// Takes the lock that enabling takes, so it must not be called from the
  /// data callback: the worker holds its own lock there, which comes after.
  static void finishDartDispatch(const float *copy);

  /// Native: forget every packet in flight to Dart. For when the Dart callable
  /// they were sent to is replaced or retired: a closed NativeCallable drops
  /// its pending calls, so those copies would never be reported done (and
  /// leak, at most one per analyzer). Takes no lock.
  static void abandonDartDispatches();

#ifdef SOLOUD_ANALYZER_TEST_HOOKS
  /// How many passes over the enabled analyzers the worker has made.
  static uint64_t workerPassesForTest();
#endif

  /// Web (AudioWorklet) only: identifies this run of the analyzer across the
  /// hop to the main thread. Changes every time visualization is enabled.
  uint32_t serial() const { return m_serial; }

  /// Web (AudioWorklet) only: claim the in-flight dispatch before posting a
  /// window to the main thread. While claimed nothing new is analyzed, so the
  /// posted window stays untouched.
  bool tryBeginDispatch() {
    bool expected = false;
    return m_dispatchInFlight.compare_exchange_strong(
        expected, true, std::memory_order_acq_rel);
  }

  /// Web (AudioWorklet) only, on the main thread: release the dispatch claimed
  /// by the analyzer [sourceId] at [serial]. Returns false when that analyzer
  /// has since been disabled, destroyed or restarted: the posted window may
  /// then be gone and must not be read.
  static bool finishWebDispatch(int32_t sourceId, uint32_t serial);

 private:
  friend class AnalyzerWorker;

  using Clock = std::chrono::steady_clock;

  PlayerErrors enableLocked(int windowSize,
                            VisualizationKind kind,
                            int channel,
                            int channels);
  void disableLocked(bool stopIdleWorker);
  void cleanupBuffers();

  /// Stores [frames] frames from engine frame [frame], or right after the
  /// newest one when [frame] is -1, scaled by [gain].
  void capture(const float *data,
               unsigned int frames,
               size_t frameStep,
               size_t channelStep,
               int channels,
               long long frame,
               float gain);
  bool admitCapture();
  bool pickWindow(size_t &pos0, long long &end, uint32_t &seq);
  bool isDartDispatchInFlight() const;
  bool analyzeLatestWindow(float *packet);
  void computeFftMagnitudes(int channelIdx, float *magnitudes);
  void dispatch(const float *packet);
#ifdef __EMSCRIPTEN__
  void analyzeOnAudioThread();
#endif

  const int32_t m_sourceId;
  const unsigned int m_aheadFrames;

  std::atomic<bool> m_running{false};
  std::atomic<int> m_inFlightAudioCallbacks{0};
  // Web (AudioWorklet): see tryBeginDispatch().
  std::atomic<bool> m_dispatchInFlight{false};
  uint32_t m_serial{0};
  // Native: the copy Dart has not reported done yet, and the abandonment
  // epoch it was sent in. See beginDartDispatch().
  std::atomic<const float *> m_dartPacket{nullptr};
  std::atomic<uint32_t> m_dartDispatchEpoch{0};

  int m_windowSize{256};
  VisualizationKind m_kind{VISUALIZATION_WAVE_AND_FFT};
  int m_channelSelection{VISUALIZATION_CHANNEL_MERGED};
  // Channels stored in the ring: every channel of the analyzed audio.
  int m_lanes{0};
  // Channels in a packet: one, or every lane with VISUALIZATION_CHANNEL_ALL.
  int m_activeChannels{0};
  int m_waveSamples{0};
  int m_fftSamples{0};

  // Ring buffer, m_lanes lanes of m_ringFrames frames each, indexed by engine
  // frame (the frame modulo m_ringFrames), written by the audio thread only.
  // The analyzing thread reads frames the audio thread may be overwriting
  // (and then drops the torn copy, see m_writeSeq), so the samples are
  // relaxed atomics: plain loads and stores on every target.
  std::atomic<float> *m_ring{nullptr};
  size_t m_ringFrames{0};
  // Odd while the audio thread writes (a seqlock), so a copy of the window
  // made meanwhile can be dropped.
  alignas(64) std::atomic<uint32_t> m_writeSeq{0};
  // The frame after the newest one written, and the first one written, or
  // -1 before any.
  std::atomic<long long> m_writtenEnd{-1};
  std::atomic<long long> m_firstFrame{-1};
  // Set by the first bus capture: the window then ends at the playhead.
  std::atomic<bool> m_followsPlayhead{false};
  // Channel count of the latest capture, for downmixing.
  std::atomic<int> m_capturedChannels{0};
  // End of the latest analyzed window, or -1. Only touched by the thread
  // analyzing.
  alignas(64) long long m_readEnd{-1};
  // Aligned scratch lane buffer for contiguous ring reads / peak detection.
  float *m_laneScratch{nullptr};

  // PFFFT setup, precomputed window table and SIMD aligned work buffers.
  PFFFT_Setup *m_pffftSetup{nullptr};
  float *m_windowTable{nullptr};
  float *m_windowedInput{nullptr};
  float *m_fftOutput{nullptr};
  float *m_fftWork{nullptr};
  // Time-domain window of each packet channel.
  float *m_window[kMaxChannels]{nullptr};
  // Smoothed linear FFT magnitudes of each packet channel.
  float *m_fftSmoothed[kMaxChannels]{nullptr};

  // Packets handed to the callback. The web alternates two of them so the
  // one in flight to the main thread is never rewritten.
#ifdef __EMSCRIPTEN__
  static constexpr int kPacketBuffers = 2;
#else
  static constexpr int kPacketBuffers = 1;
#endif
  float *m_packet[kPacketBuffers]{nullptr};
  int m_packetIndex{0};

  std::atomic<float> m_channelPeak[kMaxChannels];

  // This analyzer's own FFT smoothing. The decay is negative while it uses
  // the shared one; the attack is always a valid factor, so whatever pair a
  // window reads while they change is one that can be applied.
  std::atomic<float> m_ownDecay{-1.0f};
  std::atomic<float> m_ownAttack{0.0f};

  // When the worker may next send a packet. Only touched under its lock.
  Clock::time_point m_nextDispatch{};
};

#endif // ANALYZER_H
