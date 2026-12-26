/*
SoLoud audio engine
Copyright (c) 2013-2018 Jari Komppa

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

   1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.

   2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.

   3. This notice may not be removed or altered from any source
   distribution.
*/

#include "soloud_wav.h"
#include "soloud.h"
#include "soloud_file.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(NO_XIPH_LIBS)
#include "mb_ogg.h"
#endif
#include "dr_flac.h"
#include "dr_mp3.h"
// ###### flutter_soloud local patch (MP3 end of audio) ######
#include "soloud_mp3_length.h"
#include "dr_wav.h"
#include "native_audio_decoder.h"
#include "../../../../simd/simd_pcm.h"
#include <vector>

namespace SoLoud {
WavInstance::WavInstance(Wav *aParent) {
  mParent = aParent;
  mOffset = 0;
}

// ###### flutter_soloud local patch (repeating voice) ######
result Wav::checkRepeat(time aEvery, float aSpeed) {
  if (mData == NULL)
    return INVALID_PARAMETER;
  return RepeatTimeline::periodFrames(aEvery, mBaseSamplerate, aSpeed,
                                      mActualSampleCount) > 0
             ? SO_NO_ERROR
             : INVALID_PARAMETER;
}

// ###### flutter_soloud local patch (reverse) ######
result Wav::checkReverse() {
  return mData != NULL ? SO_NO_ERROR : NOT_IMPLEMENTED;
}

bool WavInstance::canReverse() {
  // The passes of a repetition are laid out forwards on their timeline.
  return mParent->mData != NULL && !mRepeat.isRepeating();
}

uint64_t WavInstance::sourceFrames() { return mParent->mActualSampleCount; }

// ###### flutter_soloud local patch (scratch) ######
unsigned int WavInstance::readFrames(uint64_t aFirst, float *aBuffer,
                                     unsigned int aCount,
                                     unsigned int aStride) {
  if (mParent->mData == NULL || aFirst >= mParent->mActualSampleCount)
    return 0;
  const uint64_t left = mParent->mActualSampleCount - aFirst;
  const unsigned int count =
      left < aCount ? static_cast<unsigned int>(left) : aCount;
  for (unsigned int i = 0; i < mChannels; i++) {
    memcpy(aBuffer + (size_t)i * aStride,
           mParent->mData + (size_t)i * mParent->mSampleCount + aFirst,
           sizeof(float) * count);
  }
  return count;
}

result WavInstance::setRepeat(time aEvery) {
  if (mParent->mData == NULL)
    return INVALID_PARAMETER;
  // ###### flutter_soloud local patch (reverse) ######
  if (mReverse)
    return NOT_IMPLEMENTED;
  // The period is given in output time. The voice reads the source at its
  // play speed, so that many source frames take aEvery seconds to play now;
  // a later change of speed (a Doppler shift included) changes the cadence
  // with the pitch.
  const double period = RepeatTimeline::periodFrames(
      aEvery, mBaseSamplerate,
      mSetRelativePlaySpeed > 0 ? mSetRelativePlaySpeed : 1.0f,
      mParent->mActualSampleCount);
  if (!(period > 0))
    return INVALID_PARAMETER;
  mRepeat.mPeriod = period;
  mRepeat.mPos = mOffset;
  return SO_NO_ERROR;
}

result WavInstance::stopRepeat() {
  if (!mRepeat.isRepeating())
    return INVALID_PARAMETER;
  mRepeat.stop(mParent->mActualSampleCount);
  return SO_NO_ERROR;
}

// Reads a block of a repeating voice: the sum of every pass sounding in it.
unsigned int WavInstance::getRepeatedAudio(float *aBuffer,
                                           unsigned int aSamplesToRead,
                                           unsigned int aBufferSize) {
  unsigned int i;
  for (i = 0; i < mChannels; i++) {
    memset(aBuffer + i * aBufferSize, 0, sizeof(float) * aSamplesToRead);
  }
  const unsigned int channels = mChannels;
  const float *data = mParent->mData;
  const unsigned int stride = mParent->mSampleCount;
  mRepeat.read(aSamplesToRead, mParent->mActualSampleCount,
               [=](unsigned int aTo, unsigned long long aFrom,
                   unsigned int aCount) {
                 for (unsigned int ch = 0; ch < channels; ch++) {
                   float *dst = aBuffer + ch * aBufferSize + aTo;
                   const float *src = data + ch * stride + aFrom;
                   for (unsigned int j = 0; j < aCount; j++)
                     dst[j] += src[j];
                 }
               });
  return aSamplesToRead;
}

unsigned int WavInstance::getAudio(float *aBuffer, unsigned int aSamplesToRead,
                                   unsigned int aBufferSize) {
  if (mParent->mData == NULL)
    return 0;

  // ###### flutter_soloud local patch (repeating voice) ######
  if (mRepeat.isRepeating())
    return getRepeatedAudio(aBuffer, aSamplesToRead, aBufferSize);

  unsigned int i;
  // ###### flutter_soloud local patch (reverse) ######
  // mOffset is the place between what comes before and after it in the
  // sound: backwards, the frames before it are the next to play.
  if (mReverse) {
    const unsigned int count = mOffset < aSamplesToRead ? mOffset : aSamplesToRead;
    for (i = 0; i < mChannels; i++) {
      float *dst = aBuffer + i * aBufferSize;
      const float *src =
          mParent->mData + (size_t)i * mParent->mSampleCount + mOffset;
      for (unsigned int j = 0; j < count; j++)
        dst[j] = *--src;
    }
    mOffset -= count;
    return count;
  }

  unsigned int dataleft = mParent->mActualSampleCount - mOffset;
  unsigned int copylen = dataleft;
  if (copylen > aSamplesToRead)
    copylen = aSamplesToRead;

  for (i = 0; i < mChannels; i++) {
    memcpy(aBuffer + i * aBufferSize,
           mParent->mData + mOffset + i * mParent->mSampleCount,
           sizeof(float) * copylen);
  }

  mOffset += copylen;
  return copylen;
}

result WavInstance::rewind() {
  mOffset = 0;
  mRepeat.mPos = 0;
  mStreamPosition = 0.0f;
  return 0;
}

// ###### flutter_soloud local patch (retroactive re-mix) ######
class WavSourceStateSnapshot : public SourceStateSnapshot {
public:
  unsigned int mOffset;
  // A repeating voice (see WavInstance::setRepeat) reads from its position
  // on the timeline of the repetition instead.
  double mRepeatPeriod;
  unsigned long long mRepeatPos;
};

static const char kWavSnapshotKind = 0;

SourceStateSnapshot *WavInstance::captureSourceState() {
  // The wav data is fully decoded in memory (mParent->mData), so the
  // consumption state is exactly the read offset.
  WavSourceStateSnapshot *s = new WavSourceStateSnapshot();
  s->mKind = &kWavSnapshotKind;
  s->mOffset = mOffset;
  s->mRepeatPeriod = mRepeat.mPeriod;
  s->mRepeatPos = mRepeat.mPos;
  return s;
}

bool WavInstance::captureSourceStateInto(SourceStateSnapshot *aState) {
  if (aState == NULL || aState->mKind != &kWavSnapshotKind)
    return false;
  WavSourceStateSnapshot *s = static_cast<WavSourceStateSnapshot *>(aState);
  s->mOffset = mOffset;
  s->mRepeatPeriod = mRepeat.mPeriod;
  s->mRepeatPos = mRepeat.mPos;
  return true;
}

void WavInstance::restoreSourceState(SourceStateSnapshot *aState) {
  WavSourceStateSnapshot *s = static_cast<WavSourceStateSnapshot *>(aState);
  if (s == NULL)
    return;
  mOffset = s->mOffset;
  mRepeat.mPeriod = s->mRepeatPeriod;
  mRepeat.mPos = s->mRepeatPos;
}

result WavInstance::seek(double aSeconds, float *mScratch,
                         unsigned int mScratchSize) {
  (void)mScratch;
  (void)mScratchSize;
  if (aSeconds <= 0.0) {
    return rewind();
  }
  if (mParent == NULL || mBaseSamplerate <= 0.0f) {
    return INVALID_PARAMETER;
  }
  // flutter_soloud: clamped before the conversion, which is undefined for a
  // value past the range of unsigned int (or a NaN).
  const double target = floor(mBaseSamplerate * aSeconds + 0.5);
  // ###### flutter_soloud local patch (repeating voice) ######
  // A repeating voice has no end: the position is on the timeline of the
  // repetition, and the passes that sound there follow from it.
  if (mRepeat.isRepeating()) {
    if (!(target < 1e15))
      return INVALID_PARAMETER;
    mRepeat.mPos = (unsigned long long)target;
    mStreamPosition = float(target / mBaseSamplerate);
    return SO_NO_ERROR;
  }
  unsigned int pos = mParent->mActualSampleCount;
  if (target < (double)mParent->mActualSampleCount) {
    pos = (unsigned int)target;
  }
  mOffset = pos;
  mStreamPosition = float(pos / mBaseSamplerate);
  return SO_NO_ERROR;
}

bool WavInstance::hasEnded() {
  // ###### flutter_soloud local patch (repeating voice) ######
  // A repeating voice plays until it is stopped, or, once told to start no
  // further pass, until the last one has played.
  if (mRepeat.isRepeating())
    return mRepeat.hasEnded();
  // ###### flutter_soloud local patch (reverse) ######
  if (mReverse)
    return !(mFlags & AudioSourceInstance::LOOPING) && mOffset == 0;
  if (!(mFlags & AudioSourceInstance::LOOPING) &&
      mOffset >= mParent->mActualSampleCount) {
    return 1;
  }
  return 0;
}

Wav::Wav() {
  mData = NULL;
  mSampleCount = 0;
  mActualSampleCount = 0;
}

Wav::~Wav() {
  stop();
  delete[] mData;
}

#define MAKEDWORD(a, b, c, d) (((d) << 24) | ((c) << 16) | ((b) << 8) | (a))

result Wav::loadwav(MemoryFile *aReader) {
  drwav decoder;

  if (!drwav_init_memory(&decoder, aReader->getMemPtr(), aReader->length(),
                         NULL)) {
    return FILE_LOAD_FAILED;
  }

  drwav_uint64 samples = decoder.totalPCMFrameCount;

  if (!samples || decoder.channels == 0) {
    drwav_uninit(&decoder);
    return FILE_LOAD_FAILED;
  }

  mChannels = decoder.channels > MAX_CHANNELS ? MAX_CHANNELS : decoder.channels;
  mData = new float[(size_t)samples * mChannels];
  mBaseSamplerate = (float)decoder.sampleRate;
  mSampleCount = (unsigned int)samples;
  mActualSampleCount = (unsigned int)samples;

  constexpr unsigned int kChunkFrames = 1024;
  if (decoder.channels <= MAX_CHANNELS) {
    float tmp[kChunkFrames * MAX_CHANNELS];
    for (unsigned int i = 0; i < mSampleCount; i += kChunkFrames) {
      unsigned int blockSize =
          (mSampleCount - i) > kChunkFrames ? kChunkFrames : mSampleCount - i;
      unsigned int got =
          (unsigned int)drwav_read_pcm_frames_f32(&decoder, blockSize, tmp);
      if (got < blockSize) {
        memset(tmp + (size_t)got * decoder.channels, 0,
               sizeof(float) * (blockSize - got) * decoder.channels);
      }
      deinterleaveFloatsToPlanar(tmp, mData + i, mSampleCount, blockSize,
                                 mChannels);
    }
  } else {
    std::vector<float> tmp((size_t)kChunkFrames * decoder.channels);
    for (unsigned int i = 0; i < mSampleCount; i += kChunkFrames) {
      unsigned int blockSize =
          (mSampleCount - i) > kChunkFrames ? kChunkFrames : mSampleCount - i;
      unsigned int got = (unsigned int)drwav_read_pcm_frames_f32(
          &decoder, blockSize, tmp.data());
      if (got < blockSize) {
        memset(tmp.data() + (size_t)got * decoder.channels, 0,
               sizeof(float) * (blockSize - got) * decoder.channels);
      }
      for (unsigned int j = 0; j < blockSize; j++) {
        for (unsigned int k = 0; k < mChannels; k++) {
          mData[(size_t)k * mSampleCount + i + j] =
              tmp[(size_t)j * decoder.channels + k];
        }
      }
    }
  }
  drwav_uninit(&decoder);

  return SO_NO_ERROR;
}

result Wav::loadogg(MemoryFile *aReader) {
#if defined(NO_XIPH_LIBS)
  (void)aReader;
  printf("[Wav::loadogg] NO_XIPH_LIBS defined, returning FILE_LOAD_FAILED\n");
  return FILE_LOAD_FAILED;
#else
  MBOggDecoder decoder;
  if (!decoder.open(aReader->getMemPtr(), aReader->length())) {
    printf("[Wav::loadogg] decoder.open failed\n");
    return FILE_LOAD_FAILED;
  }

  mBaseSamplerate = (float)decoder.getSampleRate();
  // ###### flutter_soloud local patch (ogg length bound) ######
  // The frame count is an int here: a length past INT_MAX, which the
  // decoder takes for plausible for a file that size, is decoded to the end
  // of the file like an unknown one.
  const unsigned int length = decoder.getLengthInSamples();
  int totalSamples = length <= (unsigned int)INT_MAX ? (int)length : 0;

  if (decoder.getChannels() <= 0) {
    return FILE_LOAD_FAILED;
  }
  if (decoder.getChannels() > MAX_CHANNELS) {
    mChannels = MAX_CHANNELS;
  } else {
    mChannels = decoder.getChannels();
  }

  if (totalSamples == 0) {
    // Unknown length (e.g. unseekable OGG/FLAC) - accumulate planar channels
    // directly without interleave/deinterleave round-trips.
    std::vector<float> chBuffers[MAX_CHANNELS];
    constexpr unsigned int kChunk = 1024;
    float tmp[kChunk * MAX_CHANNELS];
    while (true) {
      unsigned int got = decoder.read(tmp, kChunk, kChunk);
      if (got == 0) {
        break;
      }
      for (unsigned int ch = 0; ch < mChannels; ch++) {
        const float *chSrc = tmp + (size_t)ch * kChunk;
        chBuffers[ch].insert(chBuffers[ch].end(), chSrc, chSrc + got);
      }
    }
    totalSamples = (int)chBuffers[0].size();
    mData = new float[(size_t)totalSamples * mChannels];
    mSampleCount = (unsigned int)totalSamples;
    for (unsigned int ch = 0; ch < mChannels; ch++) {
      if (totalSamples > 0) {
        memcpy(mData + (size_t)ch * mSampleCount, chBuffers[ch].data(),
               (size_t)totalSamples * sizeof(float));
      }
    }
    mActualSampleCount = (unsigned int)totalSamples;
    return 0;
  }

  mData = new float[(size_t)totalSamples * mChannels];
  mSampleCount = (unsigned int)totalSamples;
  unsigned int decodedSamples =
      decoder.read(mData, (unsigned int)totalSamples, mSampleCount);
  if (decodedSamples < mSampleCount) {
    for (unsigned int ch = 0; ch < mChannels; ch++) {
      memset(mData + (size_t)ch * mSampleCount + decodedSamples, 0,
             sizeof(float) * (mSampleCount - decodedSamples));
    }
  }

  // Set mActualSampleCount to the actual decoded samples.
  // This is necessary because getLengthInSamples() returns
  // the granule position from the last page header, which may not match the
  // actual decoded sample count if the file has an empty final page.
  mActualSampleCount = decodedSamples;

  return 0;
#endif
}

result Wav::loadmp3(MemoryFile *aReader) {
  drmp3 decoder;

  if (!drmp3_init_memory(&decoder, aReader->getMemPtr(), aReader->length(),
                         NULL)) {
    return FILE_LOAD_FAILED;
  }

  // ###### flutter_soloud local patch (MP3 end of audio) ######
  limitMp3ToAudio(decoder);
  drmp3_uint64 samples = drmp3_get_pcm_frame_count(&decoder);

  if (!samples || decoder.channels == 0) {
    drmp3_uninit(&decoder);
    return FILE_LOAD_FAILED;
  }

  mChannels = decoder.channels > MAX_CHANNELS ? MAX_CHANNELS : decoder.channels;
  mData = new float[(size_t)samples * mChannels];
  mBaseSamplerate = (float)decoder.sampleRate;
  mSampleCount = (unsigned int)samples;
  mActualSampleCount = (unsigned int)samples;
  drmp3_seek_to_pcm_frame(&decoder, 0);

  constexpr unsigned int kChunkFrames = 1024;
  unsigned int decodedSamples = 0;
  if (decoder.channels <= MAX_CHANNELS) {
    float tmp[kChunkFrames * MAX_CHANNELS];
    for (unsigned int i = 0; i < mSampleCount; i += kChunkFrames) {
      unsigned int blockSize =
          (mSampleCount - i) > kChunkFrames ? kChunkFrames : mSampleCount - i;
      unsigned int got =
          (unsigned int)drmp3_read_pcm_frames_f32(&decoder, blockSize, tmp);
      if (got < blockSize) {
        memset(tmp + (size_t)got * decoder.channels, 0,
               sizeof(float) * (blockSize - got) * decoder.channels);
      }
      deinterleaveFloatsToPlanar(tmp, mData + i, mSampleCount, blockSize,
                                 mChannels);
      decodedSamples += got;
      if (got < blockSize) {
        break;
      }
    }
  } else {
    std::vector<float> tmp((size_t)kChunkFrames * decoder.channels);
    for (unsigned int i = 0; i < mSampleCount; i += kChunkFrames) {
      unsigned int blockSize =
          (mSampleCount - i) > kChunkFrames ? kChunkFrames : mSampleCount - i;
      unsigned int got = (unsigned int)drmp3_read_pcm_frames_f32(
          &decoder, blockSize, tmp.data());
      if (got < blockSize) {
        memset(tmp.data() + (size_t)got * decoder.channels, 0,
               sizeof(float) * (blockSize - got) * decoder.channels);
      }
      for (unsigned int j = 0; j < blockSize; j++) {
        for (unsigned int k = 0; k < mChannels; k++) {
          mData[(size_t)k * mSampleCount + i + j] =
              tmp[(size_t)j * decoder.channels + k];
        }
      }
      decodedSamples += got;
      if (got < blockSize) {
        break;
      }
    }
  }
  if (decodedSamples < mSampleCount) {
    for (unsigned int ch = 0; ch < mChannels; ch++) {
      memset(mData + (size_t)ch * mSampleCount + decodedSamples, 0,
             sizeof(float) * (mSampleCount - decodedSamples));
    }
  }
  mActualSampleCount = decodedSamples;
  drmp3_uninit(&decoder);

  return SO_NO_ERROR;
}

// ###### flutter_soloud local patch (flac load) ######
// Closes the dr_flac decoder on every return, and when an allocation below
// throws std::bad_alloc.
namespace {
struct DrflacCloser {
  drflac *mDecoder;
  ~DrflacCloser() { drflac_close(mDecoder); }
};
} // namespace

result Wav::loadflac(MemoryFile *aReader) {
  drflac *decoder =
      drflac_open_memory(aReader->mDataPtr, aReader->mDataLength, NULL);

  if (!decoder) {
    return FILE_LOAD_FAILED;
  }
  DrflacCloser closer = {decoder};

  if (decoder->channels == 0) {
    return FILE_LOAD_FAILED;
  }

  mChannels =
      decoder->channels > MAX_CHANNELS ? MAX_CHANNELS : decoder->channels;
  constexpr unsigned int kChunkFrames = 1024;
  std::vector<float> tmp((size_t)kChunkFrames * decoder->channels);

  // A total sample count of 0 in STREAMINFO means "unknown" (streaming
  // encoders): decode to the end of the data.
  drflac_uint64 samples = decoder->totalPCMFrameCount;
  if (samples == 0) {
    std::vector<float> chBuffers[MAX_CHANNELS];
    while (true) {
      unsigned int got = (unsigned int)drflac_read_pcm_frames_f32(
          decoder, kChunkFrames, tmp.data());
      if (got == 0) {
        break;
      }
      if (chBuffers[0].size() + got > 0xFFFFFFFFu) {
        return FILE_LOAD_FAILED;
      }
      for (unsigned int k = 0; k < mChannels; k++) {
        for (unsigned int j = 0; j < got; j++) {
          chBuffers[k].push_back(tmp[(size_t)j * decoder->channels + k]);
        }
      }
    }
    const size_t total = chBuffers[0].size();
    if (total == 0) {
      return FILE_LOAD_FAILED;
    }
    mData = new float[total * mChannels];
    mBaseSamplerate = (float)decoder->sampleRate;
    mSampleCount = (unsigned int)total;
    mActualSampleCount = (unsigned int)total;
    for (unsigned int k = 0; k < mChannels; k++) {
      memcpy(mData + (size_t)k * total, chBuffers[k].data(),
             total * sizeof(float));
    }
    return SO_NO_ERROR;
  }

  if (samples > 0xFFFFFFFFu) {
    return FILE_LOAD_FAILED;
  }
  mData = new float[(size_t)samples * mChannels];
  mBaseSamplerate = (float)decoder->sampleRate;
  mSampleCount = (unsigned int)samples;
  drflac_seek_to_pcm_frame(decoder, 0);

  // A truncated file decodes fewer frames than STREAMINFO promises: the
  // rest is zeroed, and a voice ends at the frames actually decoded (as in
  // loadmp3 and loadogg).
  unsigned int decodedSamples = 0;
  for (unsigned int i = 0; i < mSampleCount; i += kChunkFrames) {
    unsigned int blockSize =
        (mSampleCount - i) > kChunkFrames ? kChunkFrames : mSampleCount - i;
    unsigned int got = (unsigned int)drflac_read_pcm_frames_f32(
        decoder, blockSize, tmp.data());
    if (got < blockSize) {
      memset(tmp.data() + (size_t)got * decoder->channels, 0,
             sizeof(float) * (blockSize - got) * decoder->channels);
    }
    if (decoder->channels <= MAX_CHANNELS) {
      deinterleaveFloatsToPlanar(tmp.data(), mData + i, mSampleCount,
                                 blockSize, mChannels);
    } else {
      for (unsigned int j = 0; j < blockSize; j++) {
        for (unsigned int k = 0; k < mChannels; k++) {
          mData[(size_t)k * mSampleCount + i + j] =
              tmp[(size_t)j * decoder->channels + k];
        }
      }
    }
    decodedSamples += got;
    if (got < blockSize) {
      break;
    }
  }
  if (decodedSamples < mSampleCount) {
    for (unsigned int ch = 0; ch < mChannels; ch++) {
      memset(mData + (size_t)ch * mSampleCount + decodedSamples, 0,
             sizeof(float) * (mSampleCount - decodedSamples));
    }
  }
  mActualSampleCount = decodedSamples;

  return SO_NO_ERROR;
}

// Takes ownership of a native decoder result. Rejects results SoLoud cannot
// represent (sample counts are unsigned int, at most MAX_CHANNELS channels).
static result adoptNativeDecoded(Wav *aWav, DecodedAudioData aDecoded) {
  if (!aDecoded.success || aDecoded.samples == nullptr || aDecoded.sampleCount == 0 ||
      aDecoded.sampleCount > 0xFFFFFFFFu || aDecoded.channels == 0 ||
      aDecoded.channels > MAX_CHANNELS || !(aDecoded.sampleRate > 0.0f)) {
    if (!aDecoded.errorMessage.empty())
      printf("[Wav::loadnative] %s\n", aDecoded.errorMessage.c_str());
    const bool unsupported = !aDecoded.success && aDecoded.formatNotSupported;
    aDecoded.freeSamples();
    // No decoder for the format here (e.g. no FFmpeg on Linux): say so, as
    // the streaming path does, rather than report a corrupt file.
    return unsupported ? FORMAT_NOT_SUPPORTED : FILE_LOAD_FAILED;
  }

  delete[] aWav->mData;
  aWav->mData = aDecoded.samples;
  aWav->mSampleCount = (unsigned int)aDecoded.sampleCount;
  aWav->mActualSampleCount = (unsigned int)aDecoded.sampleCount;
  aWav->mChannels = aDecoded.channels;
  aWav->mBaseSamplerate = aDecoded.sampleRate;
  return SO_NO_ERROR;
}

result Wav::loadnative(MemoryFile *aReader) {
  if (aReader == nullptr || aReader->length() == 0) {
    return INVALID_PARAMETER;
  }

  return adoptNativeDecoded(this, NativeAudioDecoder::decodeMemory(aReader->getMemPtr(), aReader->length()));
}

result Wav::loadnativefile(const char *aFilename) {
  delete[] mData;
  mData = 0;
  mSampleCount = 0;
  mActualSampleCount = 0;
  mChannels = 1;
  return adoptNativeDecoded(this, NativeAudioDecoder::decodeFile(aFilename));
}

result Wav::testAndLoadFile(MemoryFile *aReader) {
  delete[] mData;
  mData = 0;
  mSampleCount = 0;
  mActualSampleCount = 0;
  mChannels = 1;
  int tag = aReader->read32();
  if (tag == MAKEDWORD('O', 'g', 'g', 'S')) {
    return loadogg(aReader);

  } else if (tag == MAKEDWORD('R', 'I', 'F', 'F')) {
    return loadwav(aReader);
  } else if (tag == MAKEDWORD('f', 'L', 'a', 'C')) {
    return loadflac(aReader);
  } else if (loadmp3(aReader) == SO_NO_ERROR) {
    return SO_NO_ERROR;
  }

  // Fallback to native OS decoder for M4A, MP4, AAC, AC3/EAC3, ALAC, etc.
  aReader->seek(0);
  const result nativeResult = loadnative(aReader);
  if (nativeResult == SO_NO_ERROR) {
    return SO_NO_ERROR;
  }
  // Only data that looks like a native format is "not supported here";
  // anything else is a file that could not be loaded.
  if (nativeResult == FORMAT_NOT_SUPPORTED &&
      NativeAudioDecoder::isSupportedNativeFormat(aReader->getMemPtr(),
                                                  aReader->length())) {
    printf("[Wav::testAndLoadFile] -> FORMAT_NOT_SUPPORTED\n");
    return FORMAT_NOT_SUPPORTED;
  }

  printf("[Wav::testAndLoadFile] -> FILE_LOAD_FAILED\n");
  return FILE_LOAD_FAILED;
}

result Wav::load(const char *aFilename) {
  if (aFilename == 0)
    return INVALID_PARAMETER;
  stop();
  DiskFile dr;
  int res = dr.open(aFilename);
  if (res != SO_NO_ERROR)
    return res;
#if !defined(__EMSCRIPTEN__)
  // MP4/M4A containers go straight to the platform decoder by path, avoiding
  // an unnecessary file -> memory round trip (and on Linux/Android, a temp file).
  unsigned char header[8];
  if (dr.read(header, sizeof(header)) == sizeof(header) &&
      NativeAudioDecoder::isM4aOrMp4(header, sizeof(header))) {
    return loadnativefile(aFilename);
  }
  dr.seek(0);
#endif
  return loadFile(&dr);
}

result Wav::loadMem(const unsigned char *aMem, unsigned int aLength, bool aCopy,
                    bool aTakeOwnership) {
  if (aMem == NULL || aLength == 0) {
    if (aTakeOwnership && !aCopy && aMem != NULL) {
      delete[] aMem;
    }
    return INVALID_PARAMETER;
  }
  stop();

  MemoryFile dr;
  dr.openMem(aMem, aLength, aCopy, aTakeOwnership);
  return testAndLoadFile(&dr);
}

result Wav::loadFile(File *aFile) {
  if (!aFile)
    return INVALID_PARAMETER;
  stop();

  MemoryFile mr;
  result res = mr.openFileToMem(aFile);

  if (res != SO_NO_ERROR) {
    return res;
  }
  return testAndLoadFile(&mr);
}

AudioSourceInstance *Wav::createInstance() { return new WavInstance(this); }

double Wav::getLength() {
  if (mBaseSamplerate == 0)
    return 0;
  return mSampleCount / mBaseSamplerate;
}

result Wav::loadRawWave8(unsigned char *aMem, unsigned int aLength,
                         float aSamplerate, unsigned int aChannels) {
  if (aMem == 0 || aLength == 0 || aSamplerate <= 0 || aChannels < 1)
    return INVALID_PARAMETER;
  stop();
  delete[] mData;
  mData = new float[aLength];
  mSampleCount = aLength / aChannels;
  mActualSampleCount = mSampleCount;
  mChannels = aChannels;
  mBaseSamplerate = aSamplerate;
  constexpr float kInv128 = 1.0f / 128.0f;
  for (unsigned int i = 0; i < aLength; i++)
    mData[i] = ((int)aMem[i] - 128) * kInv128;
  return SO_NO_ERROR;
}

result Wav::loadRawWave16(short *aMem, unsigned int aLength, float aSamplerate,
                          unsigned int aChannels) {
  if (aMem == 0 || aLength == 0 || aSamplerate <= 0 || aChannels < 1)
    return INVALID_PARAMETER;
  stop();
  delete[] mData;
  mData = new float[aLength];
  mSampleCount = aLength / aChannels;
  mActualSampleCount = mSampleCount;
  mChannels = aChannels;
  mBaseSamplerate = aSamplerate;
  convertInt16ToFloats(reinterpret_cast<const int16_t *>(aMem), mData, aLength);
  return SO_NO_ERROR;
}

result Wav::loadRawWave(float *aMem, unsigned int aLength, float aSamplerate,
                        unsigned int aChannels, bool aCopy,
                        bool aTakeOwndership) {
  if (aMem == 0 || aLength == 0 || aSamplerate <= 0 || aChannels < 1) {
    if (aTakeOwndership && !aCopy && aMem != 0) {
      delete[] aMem;
    }
    return INVALID_PARAMETER;
  }
  stop();
  delete[] mData;
  if (aCopy == true || aTakeOwndership == false) {
    mData = new float[aLength];
    memcpy(mData, aMem, sizeof(float) * aLength);
  } else {
    mData = aMem;
  }
  mSampleCount = aLength / aChannels;
  mActualSampleCount = mSampleCount;
  mChannels = aChannels;
  mBaseSamplerate = aSamplerate;
  return SO_NO_ERROR;
}
}; // namespace SoLoud
