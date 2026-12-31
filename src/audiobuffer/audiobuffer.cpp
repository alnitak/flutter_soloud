#include <mutex>
#include <string.h>
#include <thread>
#include <chrono>
#include <utility>

#include "../device_lifecycle_test_hooks.h"
#include "../soloud_common.h"
#include "../simd/simd_pcm.h"
#include "audiobuffer.h"
#include "metadata_ffi.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#ifdef MA_ENABLE_AUDIO_WORKLETS
#include <emscripten/threading.h>
#include <emscripten/webaudio.h>
#endif
#endif

// TODO: readSamplesFromBuffer as for waveform

namespace SoLoud {
namespace {
/// Holds SoLoud's audio mutex for a scope.
class AudioMutexLock {
public:
  explicit AudioMutexLock(Soloud &aSoloud) : mSoloud(aSoloud) {
    mSoloud.lockAudioMutex_internal();
  }
  ~AudioMutexLock() { mSoloud.unlockAudioMutex_internal(); }
  AudioMutexLock(const AudioMutexLock &) = delete;
  AudioMutexLock &operator=(const AudioMutexLock &) = delete;

private:
  Soloud &mSoloud;
};
} // namespace

std::mutex check_buffer_mutex;

#ifdef MA_ENABLE_AUDIO_WORKLETS
// Main-thread entry points for the stream event callbacks. On the
// multi-threaded (AudioWorklet) build the callbacks can fire from the
// AudioWorklet rendering thread, which has no `window` and where
// MAIN_THREAD_ASYNC_EM_ASM would execute in the worklet's own JS realm
// (ReferenceError: window is not defined). The callers route through
// emscripten_audio_worklet_post_function_* so these run on the main
// browser thread.
//
// The posts carry the engine session (getEngineGeneration() in bindings.cpp)
// as the worklet raised them, last, and the web binding drops what an engine
// torn down since posted: a request of a stream that is gone, which a stream
// set up later under the same hash would otherwise take for its own.
extern "C" unsigned int getEngineGeneration();

// Static slot for the metadata struct: heap-allocating it on the audio
// thread could take the contended heap lock, and a futex wait there aborts
// the program. Metadata callbacks are rare (once per stream open), so a
// last-wins static slot is fine.
static AudioMetadataFFI gBsMetadataSlot;

static void bsOnMetadataMainThread(int metadataPtr, int soundHash,
                                   int generation)
{
  EM_ASM(
      {
        var functionName = "dartOnMetadataCallback_" + $1;
        if (typeof window[functionName] === "function") {
          window[functionName]($0, $2); // Call it with the pointer
        } else {
        }
      },
      metadataPtr, soundHash, generation);
}

static void bsOnBufferingMainThread(int isBuffering, int handle, double time,
                                    int soundHash, int generation)
{
  EM_ASM(
      {
        var functionName = "dartOnBufferingCallback_" + $3;
        if (typeof window[functionName] === "function") {
          var buffering = $0 == 1 ? true : false;
          window[functionName](buffering, $1, $2, $4); // Call it
        } else {
          console.log("EM_ASM 'dartOnBufferingCallback_$hash' not found.");
        }
      },
      isBuffering, handle, time, soundHash, generation);
}
#endif // MA_ENABLE_AUDIO_WORKLETS

static void clearPlanarBuffer(float *buffer, unsigned int frames,
                              unsigned int stride, unsigned int channels) {
  if (buffer == nullptr || frames == 0 || channels == 0) {
    return;
  }
  for (unsigned int channel = 0; channel < channels; ++channel) {
    memset(buffer + channel * stride, 0, sizeof(float) * frames);
  }
}

BufferStreamInstance::BufferStreamInstance(BufferStream *aParent) {
  mParent = aParent;
  mOffset = 0;
  samplerateAlreadySet = false;
  // The data of a stream can run out before its end: the mixer fades the
  // sound out and back in around the gap instead of cutting it.
  mFadesGaps = true;
  if (mParent == nullptr) return;
  // The first decode and a reset change these under the buffer mutex.
  std::lock_guard<std::recursive_mutex> lock(mParent->mBuffer.bufferMutex);
  mFormatGeneration = mParent->mFormatGeneration;
  if (mParent->autoTypeSamplerate != 0.f) {
    mBaseSamplerate = mParent->autoTypeSamplerate;
    mSamplerate = mParent->autoTypeSamplerate;
    mChannels = mParent->autoTypeChannels;
    samplerateAlreadySet = true;
  }
}

BufferStreamInstance::~BufferStreamInstance() {}

// ###### flutter_soloud local patch (retroactive re-mix) ######
class BufferStreamSourceStateSnapshot : public SoLoud::SourceStateSnapshot {
public:
  unsigned int mOffset;
  bool samplerateAlreadySet;
  uint64_t formatGeneration;
  // A repeating voice (see BufferStreamInstance::setRepeat) reads from its
  // position on the timeline of the repetition instead of mOffset.
  double mRepeatPeriod;
  unsigned long long mRepeatPos;
};

static const char kBufferStreamSnapshotKind = 0;

SoLoud::SourceStateSnapshot *BufferStreamInstance::captureSourceState() {
  // Only PRESERVED streams keep the consumed data around to re-read.
  if (mParent == nullptr ||
      mParent->mBuffer.bufferingType != BufferingType::PRESERVED) {
    return nullptr;
  }
  auto *s = new BufferStreamSourceStateSnapshot();
  s->mKind = &kBufferStreamSnapshotKind;
  s->mOffset = mOffset;
  s->samplerateAlreadySet = samplerateAlreadySet;
  s->formatGeneration = mFormatGeneration;
  s->mRepeatPeriod = mRepeat.mPeriod;
  s->mRepeatPos = mRepeat.mPos;
  return s;
}

bool BufferStreamInstance::captureSourceStateInto(
    SoLoud::SourceStateSnapshot *aState) {
  if (aState == nullptr || aState->mKind != &kBufferStreamSnapshotKind ||
      mParent == nullptr ||
      mParent->mBuffer.bufferingType != BufferingType::PRESERVED) {
    return false;
  }
  auto *s = static_cast<BufferStreamSourceStateSnapshot *>(aState);
  s->mOffset = mOffset;
  s->samplerateAlreadySet = samplerateAlreadySet;
  s->formatGeneration = mFormatGeneration;
  s->mRepeatPeriod = mRepeat.mPeriod;
  s->mRepeatPos = mRepeat.mPos;
  return true;
}

void BufferStreamInstance::restoreSourceState(
    SoLoud::SourceStateSnapshot *aState) {
  auto *s = static_cast<BufferStreamSourceStateSnapshot *>(aState);
  if (s == nullptr) {
    return;
  }
  mOffset = s->mOffset;
  samplerateAlreadySet = s->samplerateAlreadySet;
  mFormatGeneration = s->formatGeneration;
  mRepeat.mPeriod = s->mRepeatPeriod;
  mRepeat.mPos = s->mRepeatPos;
}

// ###### flutter_soloud local patch (repeating voice) ######
result BufferStreamInstance::setRepeat(SoLoud::time aEvery) {
  if (mParent == nullptr)
    return INVALID_PARAMETER;
  // ###### flutter_soloud local patch (reverse) ######
  if (mReverse)
    return NOT_IMPLEMENTED;
  // Read before the length: when it is not set, that is the whole sound.
  const bool decoding = mParent->mDecodePending;
  float samplerate = 0;
  unsigned int channels = 0;
  unsigned long long frames = 0;
  if (!mParent->repeatFormat(samplerate, channels, frames))
    return NOT_IMPLEMENTED;
  // The period is given in output time. The voice reads the source at its
  // play speed, so that many source frames take aEvery seconds to play now;
  // a later change of speed (a Doppler shift included) changes the cadence
  // with the pitch.
  const double period = SoLoud::RepeatTimeline::periodFrames(
      aEvery, samplerate,
      mSetRelativePlaySpeed > 0 ? mSetRelativePlaySpeed : 1.0f, frames);
  if (!(period > 0))
    return INVALID_PARAMETER;
  mRepeat.mPeriod = period;
  mRepeat.mPos = mOffset / channels;
  mRepeatLength = frames;
  mRepeatDecoding = decoding;
  return SO_NO_ERROR;
}

result BufferStreamInstance::stopRepeat() {
  if (!mRepeat.isRepeating())
    return INVALID_PARAMETER;
  mRepeat.stop(mRepeatLength);
  return SO_NO_ERROR;
}

// Reads a block of a repeating voice: the sum of every pass sounding in it.
// The caller holds the buffer mutex.
unsigned int BufferStreamInstance::getRepeatedAudio(float *aBuffer,
                                                    unsigned int aSamplesToRead,
                                                    unsigned int aBufferSize) {
  clearPlanarBuffer(aBuffer, aSamplesToRead, aBufferSize, mChannels);
  const unsigned int channels = mChannels;
  // Read before what the buffer holds, as in setRepeat().
  const bool growing = mRepeatDecoding;
  if (growing) mRepeatDecoding = mParent->mDecodePending;
  // The stream may hold less than when the repetition started (it was
  // reset): the passes keep their times and play what is there.
  const unsigned long long available =
      mParent->mBuffer.getFloatsBufferSize() / channels;
  if (growing && available > mRepeatLength) {
    // Not so long that more passes sound at once than a repetition may have
    // (RepeatTimeline::periodFrames() refuses it to a sound that is all
    // decoded).
    const double most = mRepeat.mPeriod * SOLOUD_REPEAT_MAX_OVERLAP;
    mRepeatLength = static_cast<double>(available) <= most
                        ? available
                        : static_cast<unsigned long long>(most);
    mRepeat.setLength(mRepeatLength);
  }
  const float *data =
      available == 0
          ? nullptr
          : reinterpret_cast<const float *>(mParent->mBuffer.buffer.data() +
                                            mParent->mBuffer.getReadOffset());
  mRepeat.read(aSamplesToRead, mRepeatLength,
               [=](unsigned int aTo, unsigned long long aFrom,
                   unsigned int aCount) {
                 if (data == nullptr || aFrom >= available)
                   return;
                 if (aFrom + aCount > available)
                   aCount = static_cast<unsigned int>(available - aFrom);
                 for (unsigned int ch = 0; ch < channels; ch++) {
                   float *dst = aBuffer + ch * aBufferSize + aTo;
                   const float *src = data + aFrom * channels + ch;
                   for (unsigned int j = 0; j < aCount; j++)
                     dst[j] += src[j * channels];
                 }
               });
  mStreamPosition = mBaseSamplerate > 0.0f ? mRepeat.mPos / mBaseSamplerate : 0.0;
  return aSamplesToRead;
}

// Takes the format of the stream, once it is known. The caller holds the
// buffer mutex.
void BufferStreamInstance::adoptFormat() {
  // A reset of the stream lets a new source, maybe in another format, be
  // delivered: the format this voice adopted is stale then. Only a reset
  // advances the generation, so seeks and loop restarts keep the adopted
  // format. A voice snapshot keeps the generation too, so restoring one
  // taken before a reset still re-reads the format.
  if (mFormatGeneration != mParent->mFormatGeneration) {
    mFormatGeneration = mParent->mFormatGeneration;
    samplerateAlreadySet = false;
  }

  // When using BufferType::AUTO, samplerate and channels are got from the
  // stream. Hence we need to update them regardless of how are set by
  // setBufferStream. But these parameters need to be set after the play
  // function is called and the instance of this class is created.
  if (!samplerateAlreadySet && mParent->autoTypeSamplerate != 0.f) {
    mBaseSamplerate = mParent->autoTypeSamplerate;
    // The mixing rate includes the voice's relative play speed (doppler
    // too), as updateVoiceRelativePlaySpeed_internal() sets it: adopting the
    // source's format must keep it.
    updateSamplerate_internal();
    mChannels = mParent->autoTypeChannels;
    samplerateAlreadySet = true;
  } else if (mChannels == 0 && mParent->mChannels > 0) {
    mChannels = mParent->mChannels;
  }
}

// ###### flutter_soloud local patch (reverse) ######
bool BufferStreamInstance::canReverse() {
  // A RELEASED stream has discarded what was played, and the passes of a
  // repetition are laid out forwards on their timeline. The rest of the data
  // may still have to arrive: a voice that turns goes back over what it has
  // played.
  return mParent != nullptr && mParent->isValid() &&
         mParent->mBuffer.bufferingType == BufferingType::PRESERVED &&
         !mRepeat.isRepeating();
}

uint64_t BufferStreamInstance::sourceFrames() {
  if (mParent == nullptr || !mParent->isValid())
    return 0;
  std::lock_guard<std::recursive_mutex> lock(mParent->mBuffer.bufferMutex);
  adoptFormat();
  return mChannels > 0 ? mParent->mBuffer.getFloatsBufferSize() / mChannels : 0;
}

// ###### flutter_soloud local patch (scratch) ######
unsigned int BufferStreamInstance::readFrames(uint64_t aFirst, float *aBuffer,
                                              unsigned int aCount,
                                              unsigned int aStride) {
  if (mParent == nullptr || !mParent->isValid() || mChannels == 0)
    return 0;
  std::lock_guard<std::recursive_mutex> lock(mParent->mBuffer.bufferMutex);
  const unsigned int channels = mChannels;
  const uint64_t frames = mParent->mBuffer.getFloatsBufferSize() / channels;
  if (aFirst >= frames)
    return 0;
  const uint64_t left = frames - aFirst;
  const unsigned int count =
      left < aCount ? static_cast<unsigned int>(left) : aCount;
  const float *data =
      reinterpret_cast<const float *>(mParent->mBuffer.buffer.data() +
                                      mParent->mBuffer.getReadOffset()) +
      aFirst * channels;
  for (unsigned int ch = 0; ch < channels; ch++) {
    float *dst = aBuffer + (size_t)ch * aStride;
    for (unsigned int j = 0; j < count; j++)
      dst[j] = data[(size_t)j * channels + ch];
  }
  return count;
}

// ###### flutter_soloud local patch (reverse) ######
// Reads the frames before mOffset, the nearest one first: they are the next
// that a voice which plays backwards plays. They are all there, so it never
// waits for data, and the mixer moves its position, as it does for a Wav. The
// caller holds the buffer mutex.
unsigned int BufferStreamInstance::getReversedAudio(float *aBuffer,
                                                    unsigned int aSamplesToRead,
                                                    unsigned int aBufferSize) {
  const unsigned int channels = mChannels;
  // The stream may hold less than before: it was reset.
  const unsigned int available = static_cast<unsigned int>(
      mParent->mBuffer.getFloatsBufferSize() / channels);
  const unsigned int place = MIN(mOffset / channels, available);
  const unsigned int count = MIN(place, aSamplesToRead);
  const float *data =
      reinterpret_cast<const float *>(mParent->mBuffer.buffer.data() +
                                      mParent->mBuffer.getReadOffset());
  for (unsigned int ch = 0; ch < channels; ch++) {
    float *dst = aBuffer + ch * aBufferSize;
    for (unsigned int j = 0; j < count; j++)
      dst[j] = data[(size_t)(place - 1 - j) * channels + ch];
  }
  mOffset = (place - count) * channels;
  return count;
}

unsigned int BufferStreamInstance::getAudio(float *aBuffer,
                                            unsigned int aSamplesToRead,
                                            unsigned int aBufferSize) {
  if (aBuffer == nullptr || aSamplesToRead == 0) {
    return 0;
  }

  // Check if parent is still valid before accessing it
  if (mParent == nullptr || !mParent->isValid()) {
    clearPlanarBuffer(aBuffer, aSamplesToRead, aBufferSize, mChannels);
    return 0;
  }

  std::lock_guard<std::recursive_mutex> lock(mParent->mBuffer.bufferMutex);
  adoptFormat();

  if (mChannels == 0) {
    clearPlanarBuffer(aBuffer, aSamplesToRead, aBufferSize, mChannels);
    return 0;
  }

  // ###### flutter_soloud local patch (repeating voice) ######
  if (mRepeat.isRepeating())
    return getRepeatedAudio(aBuffer, aSamplesToRead, aBufferSize);

  // ###### flutter_soloud local patch (reverse) ######
  if (mReverse)
    return getReversedAudio(aBuffer, aSamplesToRead, aBufferSize);

  const unsigned int bufferSize =
      static_cast<unsigned int>(mParent->mBuffer.getFloatsBufferSize());
  int samplesToRead = 0;
  if (mOffset < bufferSize) {
    const unsigned int endOffset = mOffset + aSamplesToRead * mChannels;
    if (endOffset <= bufferSize) {
      samplesToRead = static_cast<int>(aSamplesToRead);
    } else {
      samplesToRead = static_cast<int>((bufferSize - mOffset) / mChannels);
    }
  }

  // No decoded samples available to play: zero the output and update the
  // stream position. When the stream has not ended, auto-pause if buffering
  // is needed.
  if (samplesToRead <= 0) {
    clearPlanarBuffer(aBuffer, aSamplesToRead, aBufferSize, mChannels);
    if (mParent->mBuffer.bufferingType == BufferingType::PRESERVED) {
      mStreamPosition = (mBaseSamplerate > 0.0f && mChannels > 0)
                            ? mOffset / (mBaseSamplerate * mChannels)
                            : 0.0;
    } else {
      mStreamPosition = 0;
    }

    if (!mParent->dataIsEnded && mParent->mBufferingTimeNeeds > 0) {
      // A pause the user asked for with a fade may still be fading
      // (DECLICK_PAUSE): it stays the user's, and data that arrives must not
      // resume the voice.
      const bool pausing =
          mDeclickAction == SoLoud::AudioSourceInstance::DECLICK_PAUSE;
      // False when the voice is paused already, or fades out to be stopped.
      bool startsToWait = false;
      if (mParent->mThePlayer != nullptr) {
        startsToWait =
            mParent->mThePlayer->soloud.pauseStarvedVoice_internal(this);
      } else {
        startsToWait = (mFlags & AudioSourceInstance::PAUSED) == 0;
        mFlags |= AudioSourceInstance::PAUSED;
      }

      if (startsToWait) {
        mParent->mIsBuffering = true;

        // The mixer leaves the sound's handle list alone: sounds_mutex
        // guards it, and the mixer must not wait for that. The handle comes
        // from SoLoud's voice table instead, whose audio mutex it holds, and
        // the next buffering check notes the pause in the list
        // (BufferStream::takeBufferingPause()).
        if (!pausing)
          mPausedForBuffering.store(true);
        mParent->callOnBufferingCallback(true, findOwnHandleLocked(),
                                         mStreamPosition);
      }
    }

    return 0;
  }

  // Zero any frames we won't fill, then copy the active frames.
  if (samplesToRead < static_cast<int>(aSamplesToRead)) {
    clearPlanarBuffer(aBuffer, aSamplesToRead, aBufferSize, mChannels);
  }

  float *buffer = reinterpret_cast<float *>(mParent->mBuffer.buffer.data() +
                                            mParent->mBuffer.getReadOffset());
  if (buffer == nullptr) {
    clearPlanarBuffer(aBuffer, aSamplesToRead, aBufferSize, mChannels);
    return 0;
  }

  deinterleaveFloatsToPlanar(buffer + mOffset, aBuffer, aBufferSize,
                             static_cast<unsigned int>(samplesToRead),
                             mChannels);

  const unsigned int totalBytesRead =
      samplesToRead * mChannels * sizeof(float);
  const size_t samplesRemoved = mParent->mBuffer.removeData(totalBytesRead);

  // If buffering type is RELEASED, adjust mSampleCount and don't increment
  // mOffset.
  if (mParent->mBuffer.bufferingType == BufferingType::RELEASED) {
    mParent->mSampleCount -= samplesRemoved;
    mParent->mBytesConsumed += totalBytesRead;
    mStreamPosition = 0;
  } else {
    mOffset += samplesToRead * mChannels;
    // For PRESERVED type, streamPosition advances with the offset.
    mStreamPosition = (mBaseSamplerate > 0.0f && mChannels > 0)
                          ? mOffset / (mBaseSamplerate * mChannels)
                          : 0.0;
  }

  return samplesToRead;
}

SoLoud::handle BufferStreamInstance::findOwnHandleLocked() const {
  if (mParent == nullptr || mParent->mThePlayer == nullptr)
    return 0;
  const SoLoud::Soloud &soloud = mParent->mThePlayer->soloud;
  for (unsigned int i = 0; i < soloud.mHighestVoice; ++i) {
    if (soloud.mVoice[i] == this)
      return soloud.getHandleFromVoice_internal(i);
  }
  return 0;
}

result BufferStreamInstance::seek(double aSeconds, float *mScratch,
                                  unsigned int mScratchSize) {
  (void)mScratch;
  (void)mScratchSize;
  if (aSeconds <= 0.0) {
    rewind();
    return SO_NO_ERROR;
  }
  // Check parent validity before accessing
  if (mParent == nullptr || !mParent->isValid()) {
    return INVALID_PARAMETER;
  }
  if (mParent->mBuffer.bufferingType == BufferingType::RELEASED) {
    // Seeking not supported in RELEASED mode since data is discarded
    // TODO: Support seeking forward in RELEASED mode
    return INVALID_PARAMETER;
  }

  // ###### flutter_soloud local patch (repeating voice) ######
  // A repeating voice has no end: the position is on the timeline of the
  // repetition, and the passes that sound there follow from it.
  if (mRepeat.isRepeating()) {
    const double target = floor(mBaseSamplerate * aSeconds + 0.5);
    if (!(target < 1e15))
      return INVALID_PARAMETER;
    mRepeat.mPos = static_cast<unsigned long long>(target);
    mStreamPosition = static_cast<float>(target / mBaseSamplerate);
    return SO_NO_ERROR;
  }

  // ###### flutter_soloud local patch (reverse) ######
  // Backwards, the offset is what is left to play, which the engine counts
  // too: the frame nearest to aSeconds, among those there (Soloud::seek()).
  if (mReverse) {
    const double frames = static_cast<double>(sourceFrames());
    const double nearest = floor(aSeconds * mBaseSamplerate + 0.5);
    const double place = !(nearest > 0) ? 0 : nearest < frames ? nearest : frames;
    mOffset = static_cast<unsigned int>(place) * mChannels;
    mStreamPosition = mBaseSamplerate > 0.0f ? place / mBaseSamplerate : 0.0;
    return SO_NO_ERROR;
  }

  // For PRESERVED mode the decoded buffer is kept from the start, so we can
  // jump directly to the target sample. Align the offset down to a whole
  // frame: getAudio() consumes data in units of `mChannels` floats, so an
  // unaligned offset would leave an unplayable sub-frame remainder at the
  // end of the buffer and the voice could never reach its end.
  const int pos = static_cast<int>(floor(mBaseSamplerate * mChannels * aSeconds + 0.5));
  mOffset = mChannels > 0 ? pos - (pos % static_cast<int>(mChannels)) : pos;
  mStreamPosition = static_cast<float>(mOffset) / (mBaseSamplerate * mChannels);
  return SO_NO_ERROR;
}

result BufferStreamInstance::rewind() {
  mOffset = 0;
  mRepeat.mPos = 0;
  mStreamPosition = 0.0f;
  return 0;
}

bool BufferStreamInstance::takesFormatFromData() {
  // The type is set once, when the sound is created.
  return mParent != nullptr && mParent->mPCMformat.dataType == BufferType::AUTO;
}

bool BufferStreamInstance::dataFormat(float &aSamplerate,
                                      unsigned int &aChannels) {
  // Published under the audio mutex by the first decode (addData()), and
  // cleared by a reset: then the next data gives it again.
  if (mParent == nullptr || mParent->autoTypeSamplerate == 0.f ||
      mParent->autoTypeChannels == 0)
    return false;
  aSamplerate = mParent->autoTypeSamplerate;
  aChannels = mParent->autoTypeChannels;
  return true;
}

bool BufferStreamInstance::hasEnded() {
  // Check parent validity before accessing
  if (mParent == nullptr || !mParent->isValid()) {
    return true;  // Parent destroyed or invalid, consider ended
  }
  // ###### flutter_soloud local patch (repeating voice) ######
  // A repeating voice plays until it is stopped, or, once told to start no
  // further pass, until the last one has played, which lasts as long as the
  // sound does once it is all decoded.
  if (mRepeat.isRepeating()) {
    return !mRepeatDecoding && mRepeat.hasEnded();
  }
  // ###### flutter_soloud local patch (reverse) ######
  // Backwards, the sound ends at its start, whether its data has all arrived
  // or not.
  if (mReverse) {
    return !(mFlags & AudioSourceInstance::LOOPING) && mOffset == 0;
  }
  if (!mParent->dataIsEnded || mParent->mDecodePending) {
    return false;
  }
  if (mParent->mBuffer.bufferingType == BufferingType::PRESERVED) {
    // `mOffset` advances in whole frames (`mChannels` floats at a time) and
    // getAudio() cannot play a sub-frame remainder, so being within one
    // frame of the end counts as ended. This covers two cases:
    // - `mSampleCount` overshooting the actual decoded data (for compressed
    //   formats it comes from the decoder's frame-count estimate, e.g.
    //   drmp3_get_pcm_frame_count, which may exceed the frames the decoder
    //   really yields: encoder delay/padding, truncated final frame);
    // - a buffer whose float count is not a multiple of `mChannels`.
    // Without this, a voice reaching such a buffer's end underruns forever
    // and is never stopped.
    const unsigned int slack = mChannels > 0 ? mChannels - 1 : 0;
    return mOffset + slack >= mParent->mSampleCount ||
           mOffset + slack >= mParent->mBuffer.getFloatsBufferSize();
  }
  // RELEASED
  return mParent->mBuffer.getFloatsBufferSize() == 0;
}

// //////////////////////////////////////////////////////////////
// //////////////////////////////////////////////////////////////
// //////////////////////////////////////////////////////////////
// //////////////////////////////////////////////////////////////
// //////////////////////////////////////////////////////////////

BufferStream::BufferStream() : mIsDestroyed(false) {}

// ###### flutter_soloud local patch (repeating voice) ######
bool BufferStream::repeatFormat(float &aSamplerate, unsigned int &aChannels,
                                unsigned long long &aFrames) {
  std::lock_guard<std::recursive_mutex> lock(mBuffer.bufferMutex);
  if (!isValid() || mBuffer.bufferingType != BufferingType::PRESERVED ||
      !dataIsEnded)
    return false;
  // As a voice adopts them: the format found in the data, when the stream
  // detects it, or the one the stream was set up with.
  const bool detected = autoTypeSamplerate != 0.f;
  aSamplerate = detected ? autoTypeSamplerate : mBaseSamplerate;
  aChannels = detected ? autoTypeChannels : mChannels;
  if (!(aSamplerate > 0) || aChannels == 0)
    return false;
  aFrames = mBuffer.getFloatsBufferSize() / aChannels;
  return true;
}

result BufferStream::checkRepeat(SoLoud::time aEvery, float aSpeed) {
  float samplerate = 0;
  unsigned int channels = 0;
  unsigned long long frames = 0;
  if (!repeatFormat(samplerate, channels, frames))
    return NOT_IMPLEMENTED;
  return SoLoud::RepeatTimeline::periodFrames(aEvery, samplerate, aSpeed,
                                              frames) > 0
             ? SO_NO_ERROR
             : INVALID_PARAMETER;
}

// ###### flutter_soloud local patch (reverse) ######
result BufferStream::checkReverse() {
  // A voice that starts backwards starts from the end of the sound: the end
  // must be there, with the data that arrived last decoded too.
  float samplerate = 0;
  unsigned int channels = 0;
  unsigned long long frames = 0;
  return !mDecodePending && repeatFormat(samplerate, channels, frames)
             ? SO_NO_ERROR
             : NOT_IMPLEMENTED;
}

void BufferStream::stopBackgroundDecode() {
#ifndef __EMSCRIPTEN__
  mStopBackgroundDecode.store(true);
  if (mBackgroundDecodeThread.joinable()) {
    mBackgroundDecodeThread.join();
  }
  mStopBackgroundDecode.store(false);
#endif
}

BufferStream::~BufferStream() {
  mIsDestroyed.store(true);
  stopBackgroundDecode();
}

PlayerErrors BufferStream::setBufferStream(
    Player *aPlayer, ActiveSound *aParent, unsigned int maxBufferSize,
    BufferingType bufferingType, SoLoud::time bufferingTimeNeeds,
    PCMformat pcmFormat, dartOnBufferingCallback_t onBufferingCallback,
    dartOnMetadataCallback_t onMetadataCallback) {
  /// maxBufferSize must be a number divisible by channels * sizeof(float)
  if (maxBufferSize % (pcmFormat.channels * sizeof(float)) != 0)
    maxBufferSize -= maxBufferSize % (pcmFormat.channels * sizeof(float));

  autoTypeChannels = 0;
  autoTypeSamplerate = 0.f;
  mBytesReceived = 0;
  mUncompressedBytesReceived = 0;
  mSampleCount = 0;
  mBytesConsumed = 0;
  dataIsEnded = false;
  mThePlayer = aPlayer;
  mParent = aParent;
  mPCMformat.sampleRate = pcmFormat.sampleRate;
  mPCMformat.channels = pcmFormat.channels;
  mPCMformat.bytesPerSample = pcmFormat.bytesPerSample;
  mPCMformat.dataType = pcmFormat.dataType;
  mBuffer.clear();
  mBuffer.setSizeInBytes(maxBufferSize);
  mMaxBufferSize = maxBufferSize;
  mBufferingTimeNeeds = bufferingTimeNeeds;
  mChannels = pcmFormat.channels;
  mBaseSamplerate = (float)pcmFormat.sampleRate;
  mOnBufferingCallback.store(onBufferingCallback);
  mOnMetadataCallback.store(onMetadataCallback);
  // Recorded with the callables: the gate retires by generation, so a
  // registration made after a retirement must carry the new one.
  mDartCallbackGeneration.store(dart_callbacks::currentGeneration(),
                                std::memory_order_release);
  buffer = std::vector<unsigned char>();
  mBuffer.setBufferType(bufferingType);
  mIsBuffering = true;
  mIsDestroyed = false;
  // No ICY metadata to strip until the stream asks for it with
  // setBufferIcyMetaInt(): a reset hands this value to the new decoder, and
  // stripping a stream that has none drops audio bytes.
  mIcyMetaInt = 0;

  if (pcmFormat.dataType == BufferType::AUTO) {
    streamDecoder = std::make_unique<StreamDecoder>();
  }

  return PlayerErrors::noError;
}

void BufferStream::resetBuffer() {
  // Joined before either lock below is taken.
  stopBackgroundDecode();
  buffer.clear();
  {
    // The mixer reads the buffer, the counters and the detected format with
    // the audio mutex and the buffer mutex held, taken in that order; so are
    // they here (the caller holds sounds_mutex, taken before both). Only a
    // reset advances the format generation: a voice still playing re-reads
    // the format of whatever is delivered next.
    AudioMutexLock audioLock(mThePlayer->soloud);
    std::lock_guard<std::recursive_mutex> lock(mBuffer.bufferMutex);
    mBuffer.clear();
    mSampleCount = 0;
    mBytesReceived = 0;
    mUncompressedBytesReceived = 0;
    mBytesConsumed = 0;
    dataIsEnded = false;
    mDecodePending = false;
#ifdef __EMSCRIPTEN__
    mFullUnreported = false;
    mNotAdded.clear();
#endif
    mIsBuffering = true;
    autoTypeChannels = 0;
    autoTypeSamplerate = 0.f;
    ++mFormatGeneration;
  }
  if (streamDecoder) {
    streamDecoder = std::make_unique<StreamDecoder>();
    streamDecoder->setBufferIcyMetaInt(mIcyMetaInt);
  }

  // The times first, then the seeks, by handle: a seek takes the audio
  // mutex, and releasing it can dispatch a voice's end on this thread, which
  // takes the voice out of the list (see checkBufferingHoldingSoundsLock()).
  std::vector<SoLoud::handle> handles;
  handles.reserve(mParent->handle.size());
  for (ActiveHandle &h : mParent->handle) {
    h.bufferingTime = 0.0f;
    handles.push_back(h.handle);
  }
  for (const SoLoud::handle handle : handles)
    mThePlayer->soloud.seek(handle, 0.0f);
}

void BufferStream::setDataIsEnded() {
  if (dataIsEnded) return;
  // Signal the decoder that no more data will be added.
  // This must happen BEFORE the final addData call so the decoder
  // knows to flush all remaining audio from its internal buffers.
  if (streamDecoder) {
    streamDecoder->setDataEnded();
  }

  // Trigger an initial bounded decode pass (up to 4096 * 4 samples) on the calling thread.
  addData(nullptr, 0, true);

  buffer.clear();
  // Wake buffering voices on end of input, but do not let the mixer
  // mistake the first bounded decode for the entire stream.
  mDecodePending = streamDecoder && streamDecoder->hasPendingData();
  dataIsEnded = true;
  checkBuffering(0);

#if defined(__EMSCRIPTEN__)
  // The web has no thread for this. What a decoder that works on its own has
  // not given yet comes with takeDecoderOutput().
  drainDecoder();
#else
  // If the decoder has remaining buffered data (e.g. Android MediaCodec with
  // unthrottled incoming chunks), decode them in a background worker thread
  // so Flutter's main UI thread is NEVER blocked!
  if (mDecodePending) {
    stopBackgroundDecode();
    // Adds what a pass has decoded. Returns false when the drain ends there.
    auto add = [this](const std::vector<float> &decoded) {
      size_t added = 0;
      while (true) {
        bool allDataAdded = false;
        size_t written = 0;
        {
          std::lock_guard<std::recursive_mutex> lock(mBuffer.bufferMutex);
          written = mBuffer.addData(BufferType::PCM_F32LE,
                                    decoded.data() + added,
                                    decoded.size() - added, &allDataAdded);
        }
        added += written;
        SOLOUD_TEST_BARRIER(bufferStreamBackgroundDecoded);
        if (written > 0 &&
            !checkBufferingAndCountFromDecodeThread(written * sizeof(float)))
          return false;
        if (allDataAdded) return true;
        // A preserved buffer keeps what it holds: playing it frees no room,
        // and what is left to decode would only be dropped while the voices
        // wait for this drain to end.
        if (mBuffer.bufferingType == BufferingType::PRESERVED) return false;
        // Buffer capacity reached; the rest waits for playback to read and
        // free space.
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (mIsDestroyed.load() || mStopBackgroundDecode.load()) return false;
      }
    };
    auto drain = [this, add]() {
      // The voices wait for this drain to end (mDecodePending), so it gives
      // up on a decoder that fails, or that keeps reporting pending data
      // and yields none for this many passes in a row: 500 waits of 2 ms,
      // at least a second for a slow codec, and longer with one whose
      // decode() waits for output itself, as MediaCodec's does.
      constexpr int kMaxEmptyPasses = 500;
      int emptyPasses = 0;
      while (!mIsDestroyed.load() && !mStopBackgroundDecode.load() &&
             streamDecoder && streamDecoder->hasPendingData()) {
        int sampleRate = (mThePlayer != nullptr) ? mThePlayer->mSampleRate : 44100;
        int channels = (mThePlayer != nullptr) ? mThePlayer->mChannels : 2;
        std::vector<unsigned char> emptyBuf;
        auto [decoded, error] = streamDecoder->decode(
            emptyBuf, &sampleRate, &channels, nullptr, 4096 * 4);

        if (!decoded.empty()) {
          emptyPasses = 0;
          // A platform codec that has just started can give its first audio
          // only here.
          if (autoTypeSamplerate == 0.f && !withSoundsLockFromDecodeThread([&] {
                takeFormatHoldingSoundsLock(sampleRate, channels);
              }))
            break;
          if (!add(decoded))
            break;
        }
        // What a failing decoder returned with its error still plays.
        if (error != DecoderError::NoError)
          break;
        if (decoded.empty()) {
          if (++emptyPasses >= kMaxEmptyPasses)
            break;
          // If decoder didn't produce samples in this pass (waiting on codec output),
          // yield briefly to avoid busy-spinning
          std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
      }
      // Also when the drain gives up: the voices then end where the
      // decoded audio does.
      mDecodePending = false;
    };
    try {
      mBackgroundDecodeThread = std::thread(drain);
    } catch (...) {
      mDecodePending = false;
      throw;
    }
  }
#endif
}

#ifdef __EMSCRIPTEN__
void BufferStream::takeDecoderOutput() {
  if (dataIsEnded)
    drainDecoder();
  // Not for a decoder that has been replaced since it called.
  else if (streamDecoder && streamDecoder->decodesLater())
    mFullUnreported =
        addData(nullptr, 0, true) == PlayerErrors::pcmBufferFull;
}

void BufferStream::drainDecoder() {
  while (mDecodePending) {
    if (mNotAdded.empty()) {
      int sampleRate = (mThePlayer != nullptr) ? mThePlayer->mSampleRate : 44100;
      int channels = (mThePlayer != nullptr) ? mThePlayer->mChannels : 2;
      std::vector<unsigned char> emptyBuf;
      mNotAdded = streamDecoder
                      ->decode(emptyBuf, &sampleRate, &channels, nullptr, 0)
                      .first;
      if (mNotAdded.empty()) {
        // A decoder that works on its own calls again for the rest.
        mDecodePending =
            streamDecoder->decodesLater() && streamDecoder->hasPendingData();
        return;
      }
      if (autoTypeSamplerate == 0.f)
        withSoundsLock(
            [&] { takeFormatHoldingSoundsLock(sampleRate, channels); });
    }

    bool allDataAdded = false;
    size_t written = 0;
    {
      std::lock_guard<std::recursive_mutex> lock(mBuffer.bufferMutex);
      written = mBuffer.addData(BufferType::PCM_F32LE, mNotAdded.data(),
                                mNotAdded.size(), &allDataAdded);
    }
    checkBufferingAndCount(written * sizeof(float));
    if (!allDataAdded &&
        mBuffer.bufferingType == BufferingType::RELEASED) {
      // As on the decode thread: the rest waits for playback to free space.
      mNotAdded.erase(mNotAdded.begin(), mNotAdded.begin() + written);
      EM_ASM({
        var hash = $0;
        var waiting = globalThis._soloudWaitingForRoom;
        if (!waiting) waiting = globalThis._soloudWaitingForRoom = new Set();
        if (waiting.has(hash)) return;
        waiting.add(hash);
        setTimeout(function() {
          waiting.delete(hash);
          Module_soloud._streamDecoderHasOutput(hash);
        }, 20);
      }, mParent->soundHash);
      return;
    }
    mNotAdded.clear();
    // A full preserved buffer takes no more (see setDataIsEnded()).
    mDecodePending = allDataAdded && streamDecoder->hasPendingData();
  }
}
#endif

void BufferStream::setBufferIcyMetaInt(int icyMetaInt) {
  mIcyMetaInt = icyMetaInt;
  if (streamDecoder) {
    streamDecoder->setBufferIcyMetaInt(icyMetaInt);
  }
}

PlayerErrors BufferStream::addData(const void *aData, unsigned int aDataLen,
                                   bool dontAdd) {
  if (dataIsEnded) {
#ifdef __EMSCRIPTEN__
    if (std::exchange(mFullUnreported, false))
      return PlayerErrors::pcmBufferFull;
#endif
    return PlayerErrors::streamEndedAlready;
  }

  size_t bytesWritten = 0;
  bool allDataAdded = false;
  int32_t bufferDataToAdd = 0;

  if (!dontAdd) {
    buffer.insert(buffer.end(), static_cast<const unsigned char *>(aData),
                  static_cast<const unsigned char *>(aData) + aDataLen);
    mBytesReceived += aDataLen;
    // For PCM data we must align the data to the bytes per sample.
    if (mPCMformat.dataType != BufferType::AUTO) {
      int alignment = mPCMformat.bytesPerSample * mPCMformat.channels;
      bufferDataToAdd = (int)(buffer.size() / alignment) * alignment;
    } else {
      // Performing some buffering. We need some data to be added expecially
      // when using opus or mp3.
      if (buffer.size() > 1024 * 4 || (streamDecoder && streamDecoder->hasPendingData()))
      {
        // When using opus,ogg or mp3 we don't need to align.
        bufferDataToAdd = static_cast<int32_t>(buffer.size());
      } else {
        // Return if there is not enough data to add.
        return PlayerErrors::noError;
      }
    }

  } else {
    bufferDataToAdd = static_cast<int32_t>(buffer.size());
  }

  // It's time to decode the data already stored in the buffer
  if (mPCMformat.dataType == BufferType::AUTO) {
    int sampleRate = mThePlayer->mSampleRate;
    int channels = mThePlayer->mChannels;
    // Ogg Opus will decode to the sampleRate and channels of the current engine
    // settings and the AudioSource will be set to use them. For the mp3 this
    // AudioSource will impose the mp3 settings (the engine will convert to its
    // settings).
    const size_t maxSamples = dontAdd ? (4096 * 4) : 0;
#ifdef __EMSCRIPTEN__
    streamDecoder->setSoundHash(mParent->soundHash);
#endif
    SOLOUD_TEST_BARRIER(bufferStreamDecoding);
    auto [decoded, error] = streamDecoder->decode(
        buffer, &sampleRate, &channels, [&](AudioMetadata meta) {
          //   meta.debug();
          if (this->mOnMetadataCallback != nullptr)
            this->callOnMetadataCallback(meta);
        }, maxSamples);

    // Handle decoder errors
    switch (error) {
    case DecoderError::FormatNotSupported:
      fprintf(stderr, "[flutter_soloud] addData: Audio format not supported on this platform.\n");
      return PlayerErrors::audioFormatNotSupported;
    case DecoderError::NoXiphLibs:
      fprintf(stderr, "[flutter_soloud] addData: Xiph libraries (Ogg/Vorbis/Opus) not found.\n");
      return PlayerErrors::xiphLibsNotFound;
    case DecoderError::FailedToCreateDecoder:
      fprintf(stderr, "[flutter_soloud] addData: Failed to create audio decoder.\n");
      return PlayerErrors::failedToCreateOpusDecoder;
    case DecoderError::ErrorReadingOggOpusPage:
      fprintf(stderr, "[flutter_soloud] addData: Failed to decode audio packet (corrupted or truncated page).\n");
      return PlayerErrors::failedToDecodeOpusPacket;
    case DecoderError::CodecError:
      fprintf(stderr, "[flutter_soloud] addData: Platform audio codec failed while decoding.\n");
      return PlayerErrors::failedToDecodeOpusPacket;
    default:
      break;
    }

    if (!decoded.empty()) {
      if (autoTypeSamplerate == 0.f)
        withSoundsLock(
            [&] { takeFormatHoldingSoundsLock(sampleRate, channels); });

      bytesWritten = mBuffer.addData(BufferType::PCM_F32LE, decoded.data(),
                                     decoded.size(), &allDataAdded) *
                     sizeof(float);
    } else {
      // Continue buffering. Maybe we are still adding artwork image data.
      return PlayerErrors::noError;
    }
  } else {
    // PCM data
    bytesWritten = mBuffer.addData(mPCMformat.dataType, buffer.data(),
                                   bufferDataToAdd / mPCMformat.bytesPerSample,
                                   &allDataAdded) *
                   sizeof(float);
    // Remove only the source bytes that were actually converted and written.
    if (bytesWritten > 0) {
      const size_t samplesWritten = bytesWritten / sizeof(float);
      const size_t sourceBytesConsumed =
          samplesWritten * mPCMformat.bytesPerSample;
      buffer.erase(buffer.begin(), buffer.begin() + sourceBytesConsumed);
    }
  }

  if (allDataAdded) {
    checkBufferingAndCount(bytesWritten);
    return PlayerErrors::noError;
  }

  // data has been added to the buffer, but not all because reached its full
  // capacity. So mark this stream as ended and no more data can be added.
  // Like setDataIsEnded(), drain even a buffer shorter than the threshold.
  // Publish the final sample count before waking the mixer, in the same
  // hold of sounds_mutex as the check (see checkBufferingAndCount()).
  withSoundsLock([&] {
    countAdded(bytesWritten);
    dataIsEnded = true;
    checkBufferingHoldingSoundsLock(0);
  });
  return PlayerErrors::pcmBufferFull;
}

void BufferStream::takeFormatHoldingSoundsLock(int aSamplerate,
                                               int aChannels) {
  // Publish the format only after decoding. Buffering checks read it under
  // sounds_mutex, voice initialization under the audio mutex and stream
  // readers under the buffer mutex.
  AudioMutexLock audioLock(mThePlayer->soloud);
  std::lock_guard<std::recursive_mutex> lock(mBuffer.bufferMutex);
  if (aSamplerate != -1) {
    mPCMformat.sampleRate = aSamplerate;
    mBaseSamplerate = static_cast<float>(aSamplerate);
    autoTypeSamplerate = static_cast<float>(aSamplerate);
  }
  if (aChannels != -1) {
    mPCMformat.channels = aChannels;
    mChannels = aChannels;
    autoTypeChannels = aChannels;
  }
}

void BufferStream::countAdded(size_t bytesWritten) {
  mUncompressedBytesReceived += bytesWritten;
  mSampleCount += static_cast<unsigned int>(bytesWritten / sizeof(float));
}

void BufferStream::withSoundsLock(const std::function<void()> &work) {
  if (mThePlayer == nullptr)
    work();
  else
    mThePlayer->runWithSoundsLock(work);
}

void BufferStream::checkBufferingAndCount(size_t bytesWritten) {
  // The check adds [bytesWritten] to the length it reads: count them after.
  withSoundsLock([&] {
    checkBufferingHoldingSoundsLock(static_cast<unsigned int>(bytesWritten));
    SOLOUD_TEST_BARRIER(bufferStreamChecked);
    countAdded(bytesWritten);
  });
}

void BufferStream::checkBuffering(unsigned int afterAddingBytesCount) {
  if (mThePlayer == nullptr) return;
  mThePlayer->runWithSoundsLock(
      [&] { checkBufferingHoldingSoundsLock(afterAddingBytesCount); });
}

#ifndef __EMSCRIPTEN__
bool BufferStream::withSoundsLockFromDecodeThread(
    const std::function<void()> &work) {
  if (mThePlayer == nullptr) {
    work();
    return true;
  }
  // A reset or a disposal holds sounds_mutex while it stops this thread and
  // waits for it, so the thread only tries the mutex, and gives up once it
  // is being stopped. A disposal marks the stream destroyed under the mutex,
  // before it releases it to destroy the sound: checked again once the
  // mutex is held, so the sound's handle list is never read as it goes.
  const auto stopping = [this] {
    return mIsDestroyed.load() || mStopBackgroundDecode.load();
  };
  return mThePlayer->runWithSoundsLock(work, stopping);
}

bool BufferStream::checkBufferingAndCountFromDecodeThread(
    size_t bytesWritten) {
  return withSoundsLockFromDecodeThread([&] {
    checkBufferingHoldingSoundsLock(static_cast<unsigned int>(bytesWritten));
    countAdded(bytesWritten);
  });
}
#endif

bool BufferStream::takeBufferingPause(SoLoud::handle aHandle) {
  if (mThePlayer == nullptr) return false;
  SoLoud::Soloud &soloud = mThePlayer->soloud;
  bool taken = false;
  soloud.lockAudioMutex_internal();
  const int voice = soloud.getVoiceFromHandle_internal(aHandle);
  if (voice >= 0 && soloud.mVoice[voice] != nullptr &&
      soloud.mVoice[voice]->mAudioSourceID == mAudioSourceID) {
    taken = static_cast<BufferStreamInstance *>(soloud.mVoice[voice])
                ->mPausedForBuffering.exchange(false);
  }
  SOLOUD_TEST_BARRIER(bufferingPauseTaken);
  soloud.unlockAudioMutex_internal();
  return taken;
}

/// Check if some handles was paused for buffering and unpause them or restart
/// them if needed after adding [afterAddingBytesCount] bytes.
void BufferStream::checkBufferingHoldingSoundsLock(
    unsigned int afterAddingBytesCount) {
  std::lock_guard<std::mutex> lock(check_buffer_mutex);

  if (mThePlayer == nullptr || mParent == nullptr) return;
  if (mBaseSamplerate == 0.0f || mChannels == 0) return;

  // If a handle reaches the end and data is not ended, we have to wait for it
  // to have enough data to reach [mBufferingTimeNeeds] and restart playing it.
  SoLoud::time currBufferTime = getLength();
  SOLOUD_TEST_BARRIER(bufferCheckLengthRead);
  SoLoud::time addedDataTime =
      (afterAddingBytesCount / sizeof(float)) /
      (mBaseSamplerate * mChannels);
  SoLoud::time totalDataTime = currBufferTime + addedDataTime;

  // The voices by handle, each looked up again in the list after every call
  // below that takes the audio mutex: releasing it can dispatch a voice's
  // end on this thread, and the removeHandle() of that erases the voice
  // from mParent->handle (sounds_mutex is recursive). An index or a
  // reference into the list kept across such a call can point past its
  // end, or at the next voice.
  std::vector<SoLoud::handle> handles;
  handles.reserve(mParent->handle.size());
  for (const ActiveHandle &h : mParent->handle) handles.push_back(h.handle);
  const auto entryOf = [this](SoLoud::handle handle) -> ActiveHandle * {
    for (ActiveHandle &h : mParent->handle)
      if (h.handle == handle) return &h;
    return nullptr;
  };

  for (const SoLoud::handle handle : handles) {
    if (!mThePlayer->isValidHandle(handle)) continue;
    ActiveHandle *entry = entryOf(handle);
    if (entry == nullptr) continue; // Ended meanwhile.
    const SoLoud::time pauseDueAt = entry->pauseDueAt;

    SOLOUD_TEST_BARRIER(bufferCheckReadingPosition);
    // Under the audio mutex, as the pause below: getPosition() returns the
    // position from before the mix block under way, which may carry the
    // voice past the end of the data buffered before this delivery. Read
    // from before the block with the pause from after it, the voice would
    // seem further from that end than it is, and play on into an underrun
    // instead of pausing to buffer.
    SoLoud::time pos = mBuffer.bufferingType == BufferingType::RELEASED
                           ? getStreamTimeConsumed()
                           : mThePlayer->getPositionLocked(handle);
    SOLOUD_TEST_BARRIER(bufferCheckPositionRead);
    // Under the audio mutex, as in PullBufferStream::checkBuffering():
    // getPause() returns the state from before the mix block under way, in
    // which the mixer may pause the voice to wait for data. (The mixer does
    // that under the buffer mutex, which a delivery takes too; this read does
    // not depend on it.)
    bool isPaused = mThePlayer->getPauseLocked(handle);
    // ###### flutter_soloud local patch (reverse) ######
    // A voice that plays backwards has all that it plays: it waits for no
    // data, and one that was waiting when it turned goes on.
    // Nor does one that is scratched, wherever the finger takes it.
    const bool reversed = mThePlayer->soloud.getReverse(handle) ||
                          mThePlayer->soloud.isScratched(handle);
    // A pause set with schedulePause() can come due as the voice pauses to
    // wait for data, and then it holds the voice.
    const bool pauseIsDue = pauseDueAt != MAX_DOUBLE &&
                            pauseDueAt <= mThePlayer->getStreamTime(handle);
    // Paused by the mixer for running out of data. Asked with the pause read,
    // as in PullBufferStream::checkBuffering().
    const bool pauseTaken = takeBufferingPause(handle);
    entry = entryOf(handle);
    if (entry == nullptr) continue;
    if (pauseTaken) entry->isBufferingPaused = true;
    if (pauseIsDue) entry->isBufferingPaused = false;
    SoLoud::time availableAhead =
        reversed ? MAX_DOUBLE
                 : totalDataTime >= pos ? (totalDataTime - pos) : 0.0;

    // This handle needs to wait for [mBufferingTimeNeeds]. Pause it.
    // Pause when:
    // 1) The play position has reached the end of the data that was already
    //    buffered before this addData() call, OR
    // 2) The stream is currently buffering and does not yet have enough audio
    //    ahead of the playhead.
    const bool needsBuffering =
        !dataIsEnded && (mBufferingTimeNeeds > 0) &&
        (availableAhead < mBufferingTimeNeeds) &&
        (pos >= currBufferTime || mIsBuffering);

    if (needsBuffering && !isPaused) {
      entry->bufferingTime = totalDataTime;
      mThePlayer->setPause(handle, true, false);
      isPaused = true;
      mIsBuffering = true;
      callOnBufferingCallback(true, handle, totalDataTime);
    } else if (availableAhead >= mBufferingTimeNeeds) {
      // This handle has reached [mBufferingTimeNeeds]. Unpause it if it was
      // paused by the buffering mechanism.
      // Also respect a pause of the user, made now or scheduled: do not
      // automatically resume even when enough data is buffered.
      if (isPaused && entry->isBufferingPaused) {
        entry->bufferingTime = totalDataTime;
        mThePlayer->setPause(handle, false, false);
        isPaused = false;
        mIsBuffering = false;
        callOnBufferingCallback(false, handle, totalDataTime);
      } else if (isPaused) {
        if (mIsBuffering) {
          entry->bufferingTime = totalDataTime;
          mIsBuffering = false;
          callOnBufferingCallback(false, handle, totalDataTime);
        }
      } else if (!isPaused && mIsBuffering) {
        mIsBuffering = false;
      }
    }

    // If data is ended and the handle is paused to wait for more, unpause it
    // to listen to the rest of the data. One the user paused stays paused.
    // The pauses above take the audio mutex.
    entry = entryOf(handle);
    if (entry == nullptr) continue;
    if (dataIsEnded && isPaused && entry->isBufferingPaused) {
      entry->bufferingTime = MAX_DOUBLE;
      mThePlayer->setPause(handle, false, false);
      isPaused = false;
      callOnBufferingCallback(false, handle, totalDataTime);
    }
  }
}

void BufferStream::callOnMetadataCallback(AudioMetadata &metadata) {
  // Gated, not merely null-checked: a bare load-then-call can invoke a
  // callable whose isolate has gone away between the two. The pass also
  // blocks a concurrent retirement from returning mid-invocation.
  const dart_callbacks::InvocationPass pass;
  if (!pass.isLive(mDartCallbackGeneration.load(std::memory_order_acquire)))
    return;
  auto metadataCb = mOnMetadataCallback.load();
  if (metadataCb != nullptr) {
    AudioMetadataFFI ffi = this->convertMetadataToFFI(metadata);
    // metadata.debug();
#ifdef __EMSCRIPTEN__
    // Call the Dart callback stored on globalThis, if it exists.
    // The `dartOnMetadataCallback_$hash` function is created in
    // `setBufferStream()` in `bindings_player_web.dart` and it's
    // meant to call the Dart callback passed to `setBufferStream()`.
    // It will pass the JS pointer to the AudioMetadata struct.
#ifdef MA_ENABLE_AUDIO_WORKLETS
    if (!emscripten_is_main_browser_thread()) {
      // No heap allocation on the audio thread (see gBsMetadataSlot).
      gBsMetadataSlot = ffi;
      emscripten_audio_worklet_post_function_sig(
          EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)bsOnMetadataMainThread, "iii",
          (int)(uintptr_t)&gBsMetadataSlot, (int)mParent->soundHash,
          (int)getEngineGeneration());
      return;
    }
    bsOnMetadataMainThread((int)(uintptr_t)&ffi, (int)mParent->soundHash,
                           (int)getEngineGeneration());
#else
    // Single-threaded build: everything runs on the main browser thread.
    auto *ffiPtr = static_cast<AudioMetadataFFI *>(malloc(sizeof(ffi)));
    if (ffiPtr == nullptr) return;
    *ffiPtr = ffi;
    MAIN_THREAD_ASYNC_EM_ASM(
        {
          // Compose the function name for this soundHash
          var functionName = "dartOnMetadataCallback_" + $1;
          if (typeof window[functionName] === "function") {
            window[functionName]($0); // Call it with the pointer
          } else {
          }
          Module_soloud._free($0);
        },
        ffiPtr, mParent->soundHash);
#endif
#else
    // The receiver frees it with nativeFree().
    auto *ffiPtr = static_cast<AudioMetadataFFI *>(malloc(sizeof(ffi)));
    if (ffiPtr == nullptr) return;
    *ffiPtr = ffi;
    metadataCb(ffiPtr);
#endif
  }
}

void BufferStream::callOnBufferingCallback(bool isBuffering,
                                           unsigned int handle, double time) {
  // Scoped around the invocation only: `mIsBuffering` below is native state
  // and must keep tracking the stream whether or not a Dart isolate is
  // listening.
  {
    // Gated, not merely null-checked: a bare load-then-call can invoke a
    // callable whose isolate has gone away between the two. The pass also
    // blocks a concurrent retirement from returning mid-invocation.
    const dart_callbacks::InvocationPass pass;
    auto bufferingCb =
        pass.isLive(mDartCallbackGeneration.load(std::memory_order_acquire))
            ? mOnBufferingCallback.load()
            : nullptr;
    if (bufferingCb != nullptr) {
#ifdef __EMSCRIPTEN__
    // Call the Dart callback stored on globalThis, if it exists.
    // The `dartOnBufferingCallback_$hash` function is created in
    // `setBufferStream()` in `bindings_player_web.dart` and it's
    // meant to call the Dart callback passed to `setBufferStream()`.
    // This event is used for this.
#ifdef MA_ENABLE_AUDIO_WORKLETS
    if (!emscripten_is_main_browser_thread()) {
      // See bsOnBufferingMainThread: on the AudioWorklet rendering thread
      // `window` does not exist. All arguments are passed by value.
      emscripten_audio_worklet_post_function_sig(
          EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)bsOnBufferingMainThread,
          "iidii", (int)isBuffering, (int)handle, time,
          (int)mParent->soundHash, (int)getEngineGeneration());
      return;
    }
    bsOnBufferingMainThread((int)isBuffering, (int)handle, time,
                            (int)mParent->soundHash,
                            (int)getEngineGeneration());
#else
    MAIN_THREAD_ASYNC_EM_ASM(
        {
          // Compose the function name for this soundHash
          var functionName = "dartOnBufferingCallback_" + $3;
          if (typeof window[functionName] === "function") {
            var buffering = $0 == 1 ? true : false;
            window[functionName](buffering, $1, $2); // Call it
          } else {
            console.log("EM_ASM 'dartOnBufferingCallback_$hash' not found.");
          }
        },
        isBuffering, handle, time, mParent->soundHash);
#endif
#else
      bufferingCb(isBuffering, handle, time);
#endif
    }
  }
  mIsBuffering = isBuffering;
}

void BufferStream::clearDartCallbacks() {
  mDartCallbackGeneration.store(dart_callbacks::kNoGeneration,
                                std::memory_order_release);
  mOnBufferingCallback.store(nullptr);
  mOnMetadataCallback.store(nullptr);
}

BufferingType BufferStream::getBufferingType() { return mBuffer.bufferingType; }

SoLoud::time BufferStream::getLength() {
  std::lock_guard<std::recursive_mutex> lock(mBuffer.bufferMutex);
  if (mBaseSamplerate == 0 || mUncompressedBytesReceived == 0)
    return 0;
  // the internal buffer always stores float samples
  return (mUncompressedBytesReceived / sizeof(float)) /
         (mBaseSamplerate * mPCMformat.channels);
}

/// Get the time consumed by this stream of type RELEASED
SoLoud::time BufferStream::getStreamTimeConsumed() {
  // the internal buffer always stores float samples
  return (double)(mBytesConsumed / sizeof(float)) /
         (mBaseSamplerate * mPCMformat.channels);
}

AudioMetadataFFI
BufferStream::convertMetadataToFFI(const AudioMetadata &metadata) {
  AudioMetadataFFI ffi = {};

  // Set detected type
  switch (metadata.type) {
  case BUFFER_OGG_OPUS:
    ffi.detectedType = DetectedTypeFFI::OGG_OPUS;
    break;
  case BUFFER_OGG_VORBIS:
    ffi.detectedType = DetectedTypeFFI::OGG_VORBIS;
    break;
  case BUFFER_OGG_FLAC:
    ffi.detectedType = DetectedTypeFFI::OGG_FLAC;
    break;
  case BUFFER_MP3_WITH_ID3:
    ffi.detectedType = DetectedTypeFFI::MP3_WITH_ID3;
    break;
  case BUFFER_MP3_STREAM:
    ffi.detectedType = DetectedTypeFFI::MP3_STREAM;
    break;
  case BUFFER_WAV:
    ffi.detectedType = DetectedTypeFFI::WAV;
    break;
  case BUFFER_M4A:
    ffi.detectedType = DetectedTypeFFI::M4A;
    break;
  case BUFFER_AAC:
    ffi.detectedType = DetectedTypeFFI::AAC;
    break;
  case BUFFER_AC3:
    ffi.detectedType = DetectedTypeFFI::AC3;
    break;
  case BUFFER_EAC3:
    ffi.detectedType = DetectedTypeFFI::EAC3;
    break;
  default:
    ffi.detectedType = DetectedTypeFFI::UNKNOWN;
  }

  // Convert MP3 metadata
  copyMetadataString(ffi.mp3Metadata.title, metadata.mp3Metadata.title);
  copyMetadataString(ffi.mp3Metadata.artist, metadata.mp3Metadata.artist);
  copyMetadataString(ffi.mp3Metadata.album_artist, metadata.mp3Metadata.albumArtist);
  copyMetadataString(ffi.mp3Metadata.album, metadata.mp3Metadata.album);
  copyMetadataString(ffi.mp3Metadata.date, metadata.mp3Metadata.date);
  copyMetadataString(ffi.mp3Metadata.genre, metadata.mp3Metadata.genre);
  copyMetadataString(ffi.mp3Metadata.composer, metadata.mp3Metadata.composer);
  copyMetadataString(ffi.mp3Metadata.comment, metadata.mp3Metadata.comment);
  copyMetadataString(ffi.mp3Metadata.track, metadata.mp3Metadata.track);
  copyMetadataString(ffi.mp3Metadata.disc, metadata.mp3Metadata.disc);
  copyMetadataString(ffi.mp3Metadata.stream_url, metadata.mp3Metadata.streamUrl);
  ffi.mp3Metadata.sample_rate = metadata.mp3Metadata.sampleRate;
  ffi.mp3Metadata.channels = metadata.mp3Metadata.channels;
  ffi.mp3Metadata.bitrate = metadata.mp3Metadata.bitrate;

  // Convert OGG metadata
  copyMetadataString(ffi.oggMetadata.vendor, metadata.oggMetadata.vendor);
  ffi.oggMetadata.commentsCount =
      MIN((int)metadata.oggMetadata.comments.size(), MAX_COMMENTS);

  int i = 0;
  for (const auto &comment : metadata.oggMetadata.comments) {
    if (i >= MAX_COMMENTS)
      break;
    copyMetadataString(ffi.oggMetadata.comments[i].key, comment.first);
    copyMetadataString(ffi.oggMetadata.comments[i].value, comment.second);
    i++;
  }

  // Convert Vorbis info
  ffi.oggMetadata.vorbisInfo = {metadata.oggMetadata.vorbisInfo.version,
                                metadata.oggMetadata.vorbisInfo.channels,
                                metadata.oggMetadata.vorbisInfo.rate,
                                metadata.oggMetadata.vorbisInfo.bitrate_upper,
                                metadata.oggMetadata.vorbisInfo.bitrate_nominal,
                                metadata.oggMetadata.vorbisInfo.bitrate_lower,
                                metadata.oggMetadata.vorbisInfo.bitrate_window};

  // Convert Opus info
  ffi.oggMetadata.opusInfo = {
      metadata.oggMetadata.opusInfo.version,
      metadata.oggMetadata.opusInfo.channels,
      metadata.oggMetadata.opusInfo.pre_skip,
      metadata.oggMetadata.opusInfo.input_sample_rate,
      metadata.oggMetadata.opusInfo.output_gain,
      metadata.oggMetadata.opusInfo.mapping_family,
      metadata.oggMetadata.opusInfo.stream_count,
      metadata.oggMetadata.opusInfo.coupled_count,
      {},
      (int)metadata.oggMetadata.opusInfo.channel_mapping.size()};

  // Convert Flac info
  ffi.oggMetadata.flacInfo = {metadata.oggMetadata.flacInfo.min_blocksize,
                              metadata.oggMetadata.flacInfo.max_blocksize,
                              metadata.oggMetadata.flacInfo.min_framesize,
                              metadata.oggMetadata.flacInfo.max_framesize,
                              metadata.oggMetadata.flacInfo.sample_rate,
                              metadata.oggMetadata.flacInfo.channels,
                              metadata.oggMetadata.flacInfo.bits_per_sample,
                              metadata.oggMetadata.flacInfo.total_samples};

  // Also populate FLAC info for raw FLAC streams
  if (metadata.type == BUFFER_FLAC) {
    ffi.detectedType = DetectedTypeFFI::OGG_FLAC;
  }

  // Copy channel mapping
  for (size_t i = 0; i < metadata.oggMetadata.opusInfo.channel_mapping.size() &&
                     i < MAX_CHANNEL_MAPPING;
       i++) {
    ffi.oggMetadata.opusInfo.channel_mapping[i] =
        metadata.oggMetadata.opusInfo.channel_mapping[i];
  }

  // Convert AAC metadata
  copyMetadataString(ffi.aacMetadata.title, metadata.aacMetadata.title);
  copyMetadataString(ffi.aacMetadata.artist, metadata.aacMetadata.artist);
  copyMetadataString(ffi.aacMetadata.album_artist, metadata.aacMetadata.albumArtist);
  copyMetadataString(ffi.aacMetadata.album, metadata.aacMetadata.album);
  copyMetadataString(ffi.aacMetadata.date, metadata.aacMetadata.date);
  copyMetadataString(ffi.aacMetadata.genre, metadata.aacMetadata.genre);
  copyMetadataString(ffi.aacMetadata.composer, metadata.aacMetadata.composer);
  copyMetadataString(ffi.aacMetadata.comment, metadata.aacMetadata.comment);
  copyMetadataString(ffi.aacMetadata.track, metadata.aacMetadata.track);
  copyMetadataString(ffi.aacMetadata.disc, metadata.aacMetadata.disc);
  copyMetadataString(ffi.aacMetadata.stream_url, metadata.aacMetadata.streamUrl);
  ffi.aacMetadata.sample_rate = metadata.aacMetadata.sampleRate;
  ffi.aacMetadata.channels = metadata.aacMetadata.channels;
  strncpy(ffi.aacMetadata.profile, metadata.aacMetadata.profile.c_str(),
          sizeof(ffi.aacMetadata.profile) - 1);
  ffi.aacMetadata.bitrate = metadata.aacMetadata.bitrate;
  ffi.aacMetadata.frame_length = metadata.aacMetadata.frameLength;

  // Convert M4A metadata
  copyMetadataString(ffi.m4aMetadata.title, metadata.m4aMetadata.title);
  copyMetadataString(ffi.m4aMetadata.artist, metadata.m4aMetadata.artist);
  copyMetadataString(ffi.m4aMetadata.album_artist, metadata.m4aMetadata.albumArtist);
  copyMetadataString(ffi.m4aMetadata.album, metadata.m4aMetadata.album);
  copyMetadataString(ffi.m4aMetadata.date, metadata.m4aMetadata.date);
  copyMetadataString(ffi.m4aMetadata.genre, metadata.m4aMetadata.genre);
  copyMetadataString(ffi.m4aMetadata.composer, metadata.m4aMetadata.composer);
  copyMetadataString(ffi.m4aMetadata.comment, metadata.m4aMetadata.comment);
  copyMetadataString(ffi.m4aMetadata.track, metadata.m4aMetadata.track);
  copyMetadataString(ffi.m4aMetadata.disc, metadata.m4aMetadata.disc);
  strncpy(ffi.m4aMetadata.codec, metadata.m4aMetadata.codec.c_str(),
          sizeof(ffi.m4aMetadata.codec) - 1);
  ffi.m4aMetadata.sample_rate = metadata.m4aMetadata.sampleRate;
  ffi.m4aMetadata.channels = metadata.m4aMetadata.channels;
  ffi.m4aMetadata.bitrate = metadata.m4aMetadata.bitrate;

  // Convert AC3 metadata
  ffi.ac3Metadata.sample_rate = metadata.ac3Metadata.sampleRate;
  ffi.ac3Metadata.channels = metadata.ac3Metadata.channels;
  ffi.ac3Metadata.bitrate = metadata.ac3Metadata.bitrate;
  ffi.ac3Metadata.bsid = metadata.ac3Metadata.bsid;
  ffi.ac3Metadata.bsmod = metadata.ac3Metadata.bsmod;
  ffi.ac3Metadata.acmod = metadata.ac3Metadata.acmod;
  ffi.ac3Metadata.lfeon = metadata.ac3Metadata.lfeOn ? 1 : 0;
  ffi.ac3Metadata.frame_size = metadata.ac3Metadata.frameSize;

  // Convert EAC3 metadata
  ffi.eac3Metadata.sample_rate = metadata.eac3Metadata.sampleRate;
  ffi.eac3Metadata.channels = metadata.eac3Metadata.channels;
  ffi.eac3Metadata.bitrate = metadata.eac3Metadata.bitrate;
  ffi.eac3Metadata.bsid = metadata.eac3Metadata.bsid;
  ffi.eac3Metadata.stream_type = metadata.eac3Metadata.streamType;
  ffi.eac3Metadata.substream_id = metadata.eac3Metadata.substreamId;
  ffi.eac3Metadata.acmod = metadata.eac3Metadata.acmod;
  ffi.eac3Metadata.lfeon = metadata.eac3Metadata.lfeOn ? 1 : 0;
  ffi.eac3Metadata.frame_size = metadata.eac3Metadata.frameSize;
  ffi.eac3Metadata.num_blocks = metadata.eac3Metadata.numBlocks;

  return ffi;
}

AudioSourceInstance *BufferStream::createInstance() {
  return new BufferStreamInstance(this);
}
}; // namespace SoLoud
