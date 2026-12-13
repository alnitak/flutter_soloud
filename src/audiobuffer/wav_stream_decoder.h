#ifndef WAV_STREAM_DECODER_H
#define WAV_STREAM_DECODER_H

#include "stream_decoder.h"
#include <vector>

#include "../soloud/src/audiosource/wav/dr_wav.h"

/// Wrapper class for WAV stream decoder using dr_wav
class WavDecoderWrapper : public IDecoderWrapper {
public:
  WavDecoderWrapper();

  ~WavDecoderWrapper() override;

  bool initializeDecoder(int engineSamplerate, int engineChannels) override;

  // Call this when no more data will be added to signal end-of-stream
  void setDataEnded() override;

  std::pair<std::vector<float>, DecoderError>
  decode(std::vector<unsigned char> &buffer, int *sampleRate,
         int *channels, size_t maxOutputSamples = 0) override;

  bool hasPendingData() const override;

  bool canSeekToTime(double seconds) const override;
  uint64_t timeToByteOffset(double seconds) override;
  void prepareForSeek(uint64_t targetSample, uint64_t byteOffset) override;
  double getDuration() const override;

  static bool checkForValidWavHeader(const std::vector<unsigned char> &buffer);

private:
  void cleanup();

  static size_t on_read(void *pUserData, void *pBufferOut, size_t bytesToRead);
  static drwav_bool32 on_seek(void *pUserData, int offset,
                              drwav_seek_origin origin);

  drwav decoder;
  bool isInitialized;
  std::vector<unsigned char> audioData;
  size_t m_read_pos;
  bool mDataEnded; // Signals that no more data will be added
  bool mDrained;

  /// Header bytes of the WAV file (everything before the data chunk). Kept
  /// across out-of-buffer seeks so the decoder can reinitialize from a
  /// mid-stream chunk.
  std::vector<unsigned char> mHeader;

  /// What the header tells about the data chunk, 0 until it has been read.
  /// Kept across out-of-buffer seeks, as [mHeader]: between one and its data
  /// there is no decoder, and the offset of another seek must still be the
  /// one of a frame. Data that starts between two frames decodes to noise.
  uint64_t mDataPos = 0;
  uint32_t mSampleRate = 0;
  /// The smallest piece of data that can be decoded on its own: a frame, or
  /// for ADPCM a block of them.
  uint32_t mBlockBytes = 0;
  uint32_t mBlockFrames = 1;
  /// The duration in seconds, or -1 when the header does not tell it.
  double mDuration = -1.0;

  /// Frames still to drop: after a seek into an ADPCM block, the ones from
  /// the start of the block to the target.
  uint64_t mSkipFrames = 0;

  /// Target sample (interleaved samples) to seek to after the next decoder
  /// initialization.
  uint64_t mPendingSeekTargetSample = 0;

  /// Byte offset in the file of the first data byte fed after the seek.
  uint64_t mPendingSeekByteOffset = 0;

  /// The "data" chunk size is 0xFFFFFFFF: the length is not known.
  bool mUnknownLength = false;
};

#endif // WAV_STREAM_DECODER_H
