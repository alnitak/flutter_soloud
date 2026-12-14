#ifndef MP3_STREAM_DECODER_H
#define MP3_STREAM_DECODER_H

#include <cstring>
#include <deque>
#include <iostream>
#include <vector>

// #define DR_MP3_IMPLEMENTATION
#include "../soloud/src/audiosource/wav/dr_mp3.h"

#include "icy_metadata.h"
#include "stream_decoder.h"

/// Wrapper class for MP3 stream decoder using dr_mp3
class MP3DecoderWrapper : public IDecoderWrapper {
public:
  MP3DecoderWrapper();

  ~MP3DecoderWrapper();

  bool initializeDecoder(int engineSamplerate, int engineChannels) override;

  // call this only once before decoding
  void setIcyMetaInt(int icyMetaInt);

  // Call this when the stream ends to clean up internal state
  void cleanup();

  // Call this when no more data will be added to signal end-of-stream
  void setDataEnded() override;

  /// Restart the codec and the input at [byteOffset] in the file, keeping the
  /// seek table built from the start of the file.
  void prepareForSeek(uint64_t targetSample, uint64_t byteOffset) override;

  std::pair<std::vector<float>, DecoderError>
  decode(std::vector<unsigned char> &buffer, int *samplerate,
         int *channels, size_t maxOutputSamples = 0) override;

  bool hasPendingData() const override;

  bool canSeekToTime(double seconds) const override;
  uint64_t timeToByteOffset(double seconds) override;
  double getDuration() const override;
  void setTotalAudioSizeBytes(uint64_t size) override;

  static bool checkForValidFrames(const std::vector<unsigned char> &buffer);

  /// Size in bytes of the MPEG audio frame whose 4-byte header is at [h]
  /// (padding included), or 0 when [h] is not a valid header or the frame is
  /// free format. [pcmFrames], when given, receives the PCM frames per
  /// channel the frame decodes to.
  static size_t mpegFrameBytes(const unsigned char *h, int *pcmFrames = nullptr);

  /// The drmp3_init() calls made since the construction or the last
  /// cleanup(), successful or not. For the tests.
  size_t initAttempts() const { return mInitAttempts; }

  drmp3 decoder;

private:
  static size_t on_read(void *pUserData, void *pBufferOut, size_t bytesToRead);
  static drmp3_bool32 on_seek(void *pUserData, int offset,
                              drmp3_seek_origin origin);
  static void on_meta(void *pUserData, const drmp3_metadata *pMetadata);

  bool isInitialized;
  std::vector<unsigned char> audioData;
  size_t m_read_pos;
  /// Absolute stream offset of audioData[0]. The buffer is a sliding window
  /// over the stream: consumed bytes are discarded and this base is advanced
  /// accordingly, so dr_mp3 always works in window-relative positions.
  uint64_t m_audioDataBaseOffset;
  /// Value of m_audioDataBaseOffset in effect when mSeekPoints was built;
  /// added to seek point byte positions to get absolute stream offsets.
  uint64_t m_seekTableBaseOffset;
  /// Sample rate of the frames mSeekPoints counts in; 0 without a table.
  uint32_t m_seekTableSampleRate = 0;
  /// Set by prepareForSeek(): the data now starts mid-file, where a seek
  /// table built from it would count time from the seek, not the file start.
  bool mAfterSeek = false;
  /// Size of the ID3v2 tag detected at initialization (0 when absent).
  size_t m_id3Size;
  int mIcyMetaInt;
  IcyStripState mIcy;
  bool ID3TagsFound;
  bool mDataEnded; // Signals that no more data will be added
  bool mDrained;   // True when decoder has finished draining after mDataEnded
  /// Size of audioData when drmp3_init() last failed, 0 when it has not
  /// failed since the data restarted. A failed attempt reads all the
  /// buffered bytes: the next one waits for the buffer to grow by a
  /// quarter, or the data to end, so data fed in small pieces that does not
  /// sync is not scanned again on every call (quadratic time).
  size_t mFailedInitSize = 0;
  size_t mInitAttempts = 0;
  uint64_t mTotalAudioSizeBytes;

  /// True when the bytes not decoded yet (in dr_mp3's buffer, then in
  /// audioData) hold whole MPEG frames for at least [pcmFrames] PCM frames,
  /// plus the header of the frame after them. dr_mp3 (minimp3) skips the
  /// bytes of a frame that is not complete as garbage, so a new frame is
  /// decoded only once this holds or the data has ended.
  bool wholeFramesAvailable(uint64_t pcmFrames) const;

  void buildSeekTable();
  double estimateBitrateFromFirstFrame() const;
  double parseDurationFromXingVbri() const;
  /// The duration told by the first frame, which must still be at the start
  /// of audioData; -1 when it tells none.
  double durationFromFirstFrame() const;
  /// durationFromFirstFrame() as of the initialization: a large first chunk
  /// is decoded, and its first frame discarded, before the duration is asked
  /// for.
  double mDuration = -1.0;
  Mp3Metadata mCachedMp3Metadata;
  bool mMetadataEmitted;
  mutable std::vector<drmp3_seek_point> mSeekPoints;
};

#endif // MP3_STREAM_DECODER_H