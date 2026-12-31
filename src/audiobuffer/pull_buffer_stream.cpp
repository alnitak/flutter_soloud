#include "pull_buffer_stream.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <optional>

#include "../device_lifecycle_test_hooks.h"
#include "../soloud_common.h"
#include "metadata_ffi.h"
#include "realtime_ring_buffer.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/emscripten.h>
#ifdef MA_ENABLE_AUDIO_WORKLETS
#include <emscripten/threading.h>
#include <emscripten/webaudio.h>
#endif
#endif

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

static void onBufferingMainThread(int isBuffering, int handle, double time,
                                  int soundHash, int generation)
{
  EM_ASM(
      {
        var functionName = "dartOnBufferingCallback_" + $3;
        if (typeof window[functionName] === "function") {
          window[functionName]($0 == 1 ? true : false, $1, $2, $4);
        }
      },
      isBuffering, handle, time, soundHash, generation);
}

// Static slot for the metadata struct: heap-allocating it on the audio
// thread could take the contended heap lock, and a futex wait there aborts
// the program. Metadata callbacks are rare (once per stream open), so a
// last-wins static slot is fine.
static AudioMetadataFFI gMetadataSlot;

static void onMetadataMainThread(int metadataPtr, int soundHash,
                                 int generation)
{
  EM_ASM(
      {
        var functionName = "dartOnMetadataCallback_" + $1;
        if (typeof window[functionName] === "function") {
          window[functionName]($0, $2);
        }
      },
      metadataPtr, soundHash, generation);
}

static void onMoreDataIsNeededMainThread(double offset, int soundHash,
                                         int generation)
{
  EM_ASM(
      {
        var functionName = "dartOnMoreDataIsNeededCallback_" + $1;
        if (typeof window[functionName] === "function") {
          // Pass the offset as a JS Number. On the web Dart `int` is a
          // double-precision float, so large offsets may lose precision, but
          // this avoids BigInt conversion errors from EM_ASM with uint64_t.
          window[functionName]($0, $2);
        }
      },
      offset, soundHash, generation);
}

static void onAudioDurationMainThread(double duration, int soundHash,
                                      int generation)
{
  EM_ASM(
      {
        var functionName = "dartOnAudioDurationCallback_" + $1;
        if (typeof window[functionName] === "function") {
          window[functionName]($0, $2);
        }
      },
      duration, soundHash, generation);
}
#endif // MA_ENABLE_AUDIO_WORKLETS

PullBufferStreamInstance::PullBufferStreamInstance(PullBufferStream *aParent)
    : mParent(aParent) {
  // The data of a stream can run out before its end: the mixer fades the
  // sound out and back in around the gap instead of cutting it.
  mFadesGaps = true;
  // Looping, it waits for that data too, instead of starting over.
  mWaitsForData = true;
  if (mParent != nullptr) {
    // Seed the format so the first callbacks use valid values even when the
    // decode mutex is contended (see getAudio). A delivery's first decode
    // sets it under the decode mutex; play() creates the instance before it
    // takes the audio mutex, so it may wait for that decode here.
    std::lock_guard<std::mutex> lock(mParent->mDecodeMutex);
    mBaseSamplerate = static_cast<float>(mParent->mPCMformat.sampleRate);
    mSamplerate = mBaseSamplerate;
    mChannels = mParent->mPCMformat.channels;
    // An earlier voice has played the stream, or a part of it: this one
    // starts at 0, so the stream does too. Left as it is, one that has ended
    // would end this voice at once, and one that was stopped would go on from
    // there. With no other voice nothing reads the stream, so it can start
    // over without the audio mutex.
    if (mParent->mInstanceCount++ == 0) mStartedOver = rewindLocked();
    mParent->mInstance = this;
    // The wait for data of an earlier voice does not concern this one.
    mParent->mPausedForBuffering.store(false);
    mParent->mIsBuffering.store(false);
  }
}

PullBufferStreamInstance::~PullBufferStreamInstance() {
  if (mParent != nullptr) {
    // Not the pointer of a voice started since.
    PullBufferStreamInstance *self = this;
    mParent->mInstance.compare_exchange_strong(self, nullptr);
    --mParent->mInstanceCount;
  }
}

unsigned int PullBufferStreamInstance::getAudio(float *aBuffer,
                                                unsigned int aSamplesToRead,
                                                unsigned int aBufferSize) {
  if (aBuffer == nullptr || mChannels == 0 || aSamplesToRead == 0) {
    return 0;
  }

  if (mParent == nullptr || !mParent->isValid()) {
    for (unsigned int ch = 0; ch < mChannels; ++ch) {
      std::memset(aBuffer + ch * aBufferSize, 0, sizeof(float) * aSamplesToRead);
    }
    return 0;
  }

  // A seek or a rewind that found a delivery decoding (see deferMove()) is
  // applied by the first block that gets the decode mutex. Until then the
  // voice plays silence, not the audio from before the move, and reports the
  // block as read, so that a looping voice is not rewound over a deferred
  // seek.
  if (mParent->mDeferredMove.load(std::memory_order_acquire) !=
      PullStreamMove::None) {
    std::unique_lock<std::mutex> lock(mParent->mDecodeMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
      for (unsigned int ch = 0; ch < mChannels; ++ch) {
        std::memset(aBuffer + ch * aBufferSize, 0,
                    sizeof(float) * aSamplesToRead);
      }
      // Not audio: what follows this silence fades in.
      mGapSilence = true;
      return aSamplesToRead;
    }
    const PullStreamMove move = mParent->mDeferredMove.load();
    if (move == PullStreamMove::Rewind) {
      rewindLocked();
      mStreamPosition = 0.0;
    } else if (move == PullStreamMove::Seek) {
      seekLocked(mParent->mDeferredSeekTime.load(std::memory_order_relaxed));
    }
    // The blocks of silence moved SoLoud's count of the frames read too.
    mSourceSamplePosition =
        static_cast<uint64_t>(std::floor(mStreamPosition * mBaseSamplerate));
  }

  // A seek whose target has no offset in the stream yet. The voice waits for
  // it in silence, at the target: what the stream decodes meanwhile comes
  // before the target. Once the data has ended there is no delivery left to
  // decode the rest, so the mixer does, a little on every block.
  if (mParent->mSeekUnresolved.load(std::memory_order_acquire)) {
    mParent->tryDecodePendingData();
    if (mParent->mSeekUnresolved.load(std::memory_order_acquire)) {
      for (unsigned int ch = 0; ch < mChannels; ++ch) {
        std::memset(aBuffer + ch * aBufferSize, 0,
                    sizeof(float) * aSamplesToRead);
      }
      mStreamPosition = mParent->mPendingSeekTime;
      if (!mParent->mDataIsEnded.load() || mParent->mDecoderOwes.load())
        pauseForBuffering();
      mParent->requestMoreDataIfNeeded(/*aFromMixer*/ true);
      return 0;
    }
  }

  // Refresh the stream format under the decode mutex: the main thread updates
  // mPCMformat when the decoder reports the real sample rate/channels. If the
  // mutex is contended, keep the last known values for this callback.
  {
    std::unique_lock<std::mutex> lock(mParent->mDecodeMutex, std::try_to_lock);
    if (lock.owns_lock()) {
      mBaseSamplerate = static_cast<float>(mParent->mPCMformat.sampleRate);
      // The mixing rate includes the voice's relative play speed (doppler
      // too), as updateVoiceRelativePlaySpeed_internal() sets it: the format
      // read on every block must keep it.
      updateSamplerate_internal();
      mChannels = mParent->mPCMformat.channels;
    }
  }

  // A play position a delivery resolved for a pending seek (see
  // PullBufferStream::moveVoiceLocked()). The mixer owns the position, so it
  // applies it here, before this block advances it. Looked for after
  // mSeekUnresolved, which the delivery clears last: the audio of the target
  // never plays with the position still to come.
  if (mParent->mStreamPositionPending.exchange(false,
                                               std::memory_order_acquire)) {
    mStreamPosition =
        mParent->mPendingStreamPosition.load(std::memory_order_relaxed);
    mSourceSamplePosition =
        static_cast<uint64_t>(std::floor(mStreamPosition * mBaseSamplerate));
  }

  // Move any decoded samples that did not fit earlier into the circular
  // buffer so they become available for playback.
  mParent->drainBacklog();
  mParent->tryDecodePendingData();

  const size_t availableFrames =
      mParent->mCircularBuffer.available() / mChannels;
  const size_t framesToRequest =
      std::min<size_t>(aSamplesToRead, availableFrames);

  // No decoded samples available: zero the whole output buffer and ask for
  // more data. Do not call checkBuffering here: it runs on the audio thread
  // and would deadlock when calling getPause/getPosition.
  if (framesToRequest == 0) {
    for (unsigned int ch = 0; ch < mChannels; ++ch) {
      std::memset(aBuffer + ch * aBufferSize, 0, sizeof(float) * aSamplesToRead);
    }
    SOLOUD_TEST_BARRIER(pullBufferFoundEmpty);
    // The data ran out before the end of the stream: the voice waits for
    // more, paused. Left playing, it would play silence while its position
    // ran on past its audio, and only a delivery that found the buffer low
    // would report buffering. Once the data has ended, what is left of it is
    // being decoded, or the voice is ending: it waits only for a decoder that
    // works on its own.
    if (!mParent->mDataIsEnded.load() || mParent->mDecoderOwes.load())
      pauseForBuffering();
    mParent->requestMoreDataIfNeeded(/*aFromMixer*/ true);
    return 0;
  }

  // Pull and de-interleave samples directly from the circular buffer into the
  // planar layout the SoLoud mixer expects without an intermediate scratch copy.
  const size_t readFrames = mParent->mCircularBuffer.readPlanar(
      aBuffer, aBufferSize, framesToRequest, mChannels);
  SOLOUD_TEST_BARRIER(pullSamplesRead);
  const size_t readSamples = readFrames * mChannels;
  mParent->mDecodedSamplesRead += readSamples;

  // Zero any frames that were not filled.
  for (unsigned int ch = 0; ch < mChannels; ++ch) {
    std::memset(aBuffer + ch * aBufferSize + readFrames, 0,
                sizeof(float) * (aSamplesToRead - readFrames));
  }

  // Do not call checkBuffering from the audio thread: getPause/getPosition
  // acquire the Soloud mixer lock and would deadlock with the thread that
  // is currently calling getAudio(). Buffering checks are done when the user
  // adds data or marks the end of the stream (main thread).
  mParent->requestMoreDataIfNeeded(/*aFromMixer*/ true);
  return static_cast<unsigned int>(readFrames);
}

result PullBufferStreamInstance::seek(double aSeconds, float *aScratch,
                                      unsigned int aScratchSize) {
  if (mParent == nullptr || !mParent->isValid()) {
    return INVALID_PARAMETER;
  }

  // Clamp to the beginning; negative seeks are treated as 0.
  if (aSeconds <= 0.0) {
    rewind();
    return SO_NO_ERROR;
  }

  {
    // Held for the whole seek, so a delivery decoding on another thread never
    // has the decoder, the buffers or the offsets reset under it. SoLoud
    // applies seeks with its audio mutex held, often on the mixer, which must
    // never wait for a delivery's decode: a seek that finds the mutex held
    // is left for the mixer's next getAudio() to apply.
    std::unique_lock<std::mutex> lock(mParent->mDecodeMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
      deferMove(PullStreamMove::Seek, aSeconds);
      return SO_NO_ERROR;
    }
    seekLocked(aSeconds);
  }

  mParent->requestMoreDataIfNeeded(/*aFromMixer*/ true);
  return SO_NO_ERROR;
}

void PullBufferStreamInstance::seekLocked(double aSeconds) {
  // This seek supersedes one deferred earlier.
  mParent->mDeferredMove.store(PullStreamMove::None);

  const double totalLength = mParent->getLengthLocked();
  if (totalLength > 0.0 && aSeconds > totalLength) {
    aSeconds = totalLength;
  }

  // Seek to the start of a frame: a time between two frames must not move
  // the read position into the middle of one, which swaps the channels.
  const uint64_t targetSample = mParent->sampleAtLocked(aSeconds);

  bool didInBufferSeek = false;

  // Move decoded samples that did not fit earlier into the circular buffer so
  // they become part of the seekable range.
  mParent->drainBacklogLocked();

  // The visual red bar is the circular-buffer window:
  // [read + available - capacity, read + available]. As the playhead advances,
  // read grows and available shrinks, so the window stays steady until new
  // data is decoded. Seeking anywhere inside this window should be in-buffer.
  const uint64_t bufferedEnd =
      mParent->mDecodedSamplesRead + mParent->mCircularBuffer.available();
  const uint64_t bufferedStart = bufferedEnd > mParent->mCircularBuffer.capacity()
      ? bufferedEnd - mParent->mCircularBuffer.capacity()
      : 0;

  // mBufferStartTime marks the logical start of valid decoded data (set by
  // out-of-buffer seeks). The physical circular buffer can still hold older
  // samples before this point, so clamp the seek window to the logical start
  // to prevent seeking into stale decoded audio.
  const uint64_t logicalStartSamples = mParent->mBufferStartTime > 0.0
      ? mParent->sampleAtLocked(mParent->mBufferStartTime)
      : 0;
  const uint64_t effectiveStart = std::max(bufferedStart, logicalStartSamples);

  if (targetSample >= effectiveStart && targetSample <= bufferedEnd) {
    if (targetSample >= mParent->mDecodedSamplesRead) {
      // Forward in-buffer seek: advance the read pointer to the target.
      const size_t advance = targetSample - mParent->mDecodedSamplesRead;
      const size_t before = mParent->mCircularBuffer.available();
      mParent->mCircularBuffer.advanceRead(advance);
      const size_t after = mParent->mCircularBuffer.available();
      mParent->mDecodedSamplesRead += before - after;
    } else {
      // Backward in-buffer seek: restore samples that are still physically
      // in the circular buffer. rewindRead() enforces the safe rewind limit
      // (before the first wrap it will not cross into uninitialized data).
      const size_t desiredRewind =
          mParent->mDecodedSamplesRead - targetSample;
      const size_t rewound = mParent->mCircularBuffer.rewindRead(desiredRewind);
      if (rewound == desiredRewind) {
        mParent->mDecodedSamplesRead = targetSample;
      } else {
        // Not enough data is still physically present; fall through to the
        // out-of-buffer seek path.
      }
    }
    if (mParent->mDecodedSamplesRead == targetSample) {
      mStreamPosition = aSeconds;
      mParent->mWaitingForData.store(false);
      didInBufferSeek = true;
      // This seek replaces one still waiting for its offset, which would
      // move the voice away once it is known.
      if (mParent->mSeekUnresolved.load()) {
        mParent->mPendingSeek.store(false);
        mParent->mSeekUnresolved.store(false, std::memory_order_release);
      }
    }
  }

  if (!didInBufferSeek) {
    // Out-of-buffer seek: move the play head to the target, request data
    // from the encoded byte offset, and mark a pending seek.
    const uint64_t newOffset =
        mParent->timeToEncodedByteOffsetLocked(aSeconds);

    if (newOffset == 0) {
      // The stream does not yet know how to map this time to an encoded byte
      // offset: the data that tells it is still to come.
      beginUnresolvedSeekLocked(aSeconds);
    } else {
      SOLOUD_TEST_BARRIER(pullSeekDiscarding);
      // Discard the currently buffered decoded range without zeroing the
      // underlying memory, matching the circular-buffer plan.
      mParent->resetBufferWindow(targetSample, targetSample, aSeconds,
                                 newOffset, newOffset);
      mStreamPosition = aSeconds;
      mParent->mPendingSeek.store(true);
      mParent->mPendingSeekTime = aSeconds;
      mParent->mPendingSeekByteOffset = newOffset;
      mParent->mSeekUnresolved.store(false, std::memory_order_release);
      mParent->mDataIsEnded.store(false);
      mParent->mDecoderDrained.store(false);
      mParent->mWaitingForData.store(false);
      mParent->resetDecoderForSeek(targetSample, newOffset);
      if (mParent->mAudioSizeBytes > 0 &&
          newOffset >= mParent->mAudioSizeBytes) {
        // A seek to (or past) the end: there is no data to request at or
        // past the declared size, so nothing would complete the seek. End
        // the data instead, so the voice ends.
        mParent->mPendingSeek.store(false);
        mParent->mDataIsEnded.store(true);
        mParent->mDecoderDrained.store(true);
      } else {
        // The buffer was just discarded, so this leaves the seek pending
        // until data at the target has been decoded.
        mParent->applyPendingSeek(/*aUnderAudioMutex*/ true);
      }
    }
  }

  // This seek decides the play position: drop one a delivery resolved for
  // an earlier seek that the mixer has not applied yet.
  mParent->mStreamPositionPending.store(false, std::memory_order_relaxed);
}

void PullBufferStreamInstance::beginUnresolvedSeekLocked(double aSeconds) {
  PullBufferStream &stream = *mParent;
  const uint64_t targetSample = stream.sampleAtLocked(aSeconds);
  mStreamPosition = aSeconds;
  if (targetSample < stream.mDecodedSamplesWritten -
                         stream.mDecodedBacklog.size()) {
    // Decoded already, and no longer in the buffer: only the start of the
    // stream leads there.
    stream.restartFeedLocked();
  }
  stream.mPendingSeek.store(true);
  stream.mPendingSeekTime = aSeconds;
  stream.mPendingSeekByteOffset = 0;
  stream.mSeekUnresolved.store(true, std::memory_order_release);

  // What is buffered comes before the target. The backlog may reach it: it
  // goes through the same way as samples decoded now.
  std::vector<float> backlog;
  backlog.swap(stream.mDecodedBacklog);
  stream.mDecodedBacklogSize.store(0, std::memory_order_relaxed);
  stream.mDecodedSamplesWritten -= backlog.size();
  stream.mCircularBuffer.advanceRead(stream.mCircularBuffer.available());
  stream.mDecodedSamplesRead = stream.mDecodedSamplesWritten.load();
  stream.mBufferStartTime =
      stream.timeOfSampleLocked(stream.mDecodedSamplesWritten);
  if (!backlog.empty()) {
    stream.storeDecodedLocked(backlog.data(), backlog.size(),
                              /*aUnderAudioMutex*/ true);
  }
}

result PullBufferStreamInstance::rewind() {
  if (mParent == nullptr || !mParent->isValid()) {
    return INVALID_PARAMETER;
  }
  {
    // As in seek(): held so a delivery never decodes into a half-reset
    // stream, or with a decoder this replaces, and only tried: the mixer
    // rewinds a looping voice at its end and on a short read.
    std::unique_lock<std::mutex> lock(mParent->mDecodeMutex, std::try_to_lock);
    if (!lock.owns_lock()) {
      deferMove(PullStreamMove::Rewind, 0.0);
      return SO_NO_ERROR;
    }
    rewindLocked();
  }
  mStreamPosition = 0.0;
  mParent->requestMoreDataIfNeeded(/*aFromMixer*/ true);
  return SO_NO_ERROR;
}

bool PullBufferStreamInstance::rewindLocked() {
  mParent->mDeferredMove.store(PullStreamMove::None);
  // Nothing has been played since the start, so the buffer already holds the
  // stream from 0: what a delivery that a deferred rewind waited for decoded,
  // say. Discarding it would only ask for the same data again. A seek that
  // is still unresolved has not moved the feed either.
  const bool atStart =
      mParent->mDecodedSamplesRead == 0 && mParent->mBufferStartTime == 0.0 &&
      (!mParent->mPendingSeek.load() || mParent->mSeekUnresolved.load());
  if (!atStart) mParent->restartFeedLocked();
  mParent->mPendingSeek.store(false);
  mParent->mPendingSeekTime = 0.0;
  mParent->mPendingSeekByteOffset = 0;
  mParent->mSeekUnresolved.store(false, std::memory_order_release);
  mParent->mStreamPositionPending.store(false, std::memory_order_relaxed);
  return !atStart;
}

void PullBufferStreamInstance::deferMove(PullStreamMove aMove,
                                         double aSeconds) {
  // SoLoud's audio mutex is held, as for every seek and rewind, so a later
  // move simply replaces this one. The voice reports the new position now;
  // getAudio() plays silence until it has applied the move.
  mParent->mDeferredSeekTime.store(aSeconds, std::memory_order_relaxed);
  mParent->mDeferredMove.store(aMove, std::memory_order_release);
  mStreamPosition = aSeconds;
}

void PullBufferStreamInstance::pauseForBuffering() {
  if (mFlags & AudioSourceInstance::PAUSED) return;
  // A voice fading to a stop (stop() with a fade) is ending: paused, it
  // would leave the mix, and the mixer would stop it at once, after a report
  // of buffering that nothing would end. It plays silence to the end of its
  // fade instead.
  if (mDeclickAction == AudioSourceInstance::DECLICK_STOP) return;
  // The position is where the audio stopped: SoLoud reads a block of the
  // source only once it has played the one before, so that is the end of
  // what the voice read. The block the mixer padded with silence when the
  // data ran out within it, and the one mixing now, which is dropped from
  // the position update (the voice tail patch in
  // Soloud::mixVoicesLocked_internal()), do not move it, however the blocks
  // of the mixer and of the source fall. While a seek is unresolved, the
  // position is its target, which the samples read do not tell.
  if (!mParent->mSeekUnresolved.load(std::memory_order_acquire) &&
      mBaseSamplerate > 0.0f && mChannels > 0) {
    mStreamPosition =
        static_cast<double>(mParent->mDecodedSamplesRead.load()) /
        (static_cast<double>(mBaseSamplerate) * mChannels);
  }
  // A pause the user asked for with a fade may still be fading
  // (DECLICK_PAUSE): it stays the user's, so data that arrives must not
  // resume the voice.
  const bool pausing = mDeclickAction == AudioSourceInstance::DECLICK_PAUSE;
  // As BufferStreamInstance::getAudio() does, with the audio mutex the mixer
  // holds. The buffering check of a delivery resumes the voice
  // (PullBufferStream::checkBuffering()); it reads the pause under the mutex,
  // once this block has ended.
  if (mParent->mThePlayer != nullptr)
    mParent->mThePlayer->soloud.pauseStarvedVoice_internal(this);
  else
    mFlags |= AudioSourceInstance::PAUSED;
  if (!pausing) mParent->mPausedForBuffering.store(true);
  // Reported once per wait, as by the buffering check, with the time it
  // reports: the audio buffered, none.
  if (!mParent->mIsBuffering.exchange(true))
    mParent->callOnBufferingCallback(true, findOwnHandleLocked(), 0.0);
}

SoLoud::handle PullBufferStreamInstance::findOwnHandleLocked() const {
  if (mParent == nullptr || mParent->mThePlayer == nullptr) return 0;
  const SoLoud::Soloud &soloud = mParent->mThePlayer->soloud;
  for (unsigned int i = 0; i < soloud.mHighestVoice; ++i) {
    if (soloud.mVoice[i] == this) return soloud.getHandleFromVoice_internal(i);
  }
  return 0;
}

bool PullBufferStreamInstance::takesFormatFromData() {
  // The type is set once, when the stream is set up.
  return mParent != nullptr && mParent->mPCMformat.dataType == BufferType::AUTO;
}

bool PullBufferStreamInstance::dataFormat(float &aSamplerate,
                                          unsigned int &aChannels) {
  // The first decode sets it under the audio mutex
  // (decodePendingDataLocked()); before that mPCMformat is the declared one.
  if (mParent == nullptr || !mParent->mMetadataReceived.load() ||
      mParent->mPCMformat.sampleRate == 0 || mParent->mPCMformat.channels == 0)
    return false;
  aSamplerate = static_cast<float>(mParent->mPCMformat.sampleRate);
  aChannels = mParent->mPCMformat.channels;
  return true;
}

bool PullBufferStreamInstance::hasEnded() {
  if (mParent == nullptr || !mParent->isValid()) {
    return true;
  }
  // A deferred seek or rewind still has to reopen the stream.
  if (mParent->mDeferredMove.load() != PullStreamMove::None) {
    return false;
  }
  return mParent->playedToTheEnd();
}

// /////////////////////////////////////////////////////////////////////////////
// PullBufferStream
// /////////////////////////////////////////////////////////////////////////////

PullBufferStream::PullBufferStream() = default;

PullBufferStream::~PullBufferStream() = default;

bool PullBufferStream::playedToTheEnd() const {
  // The data having ended is not enough: what is left of it may still be
  // decoding, on a delivery that holds the decode mutex, while the mixer
  // finds the buffer empty.
  return isDataEnded() && mDecoderDrained.load() && mCircularBuffer.empty() &&
         mDecodedBacklogSize.load(std::memory_order_relaxed) == 0;
}

uint64_t PullBufferStream::sampleAtLocked(double aSeconds) const {
  const double frame = std::floor(aSeconds * mPCMformat.sampleRate);
  // Written so that a NaN fails too. The conversion of a value an integer
  // cannot hold is undefined; no stream is this long.
  if (!(frame > 0.0)) return 0;
  return static_cast<uint64_t>(std::min(frame, 1e15)) * mPCMformat.channels;
}

double PullBufferStream::timeOfSampleLocked(uint64_t aSample) const {
  const double samplesPerSecond = static_cast<double>(mPCMformat.sampleRate) *
                                  static_cast<double>(mPCMformat.channels);
  return samplesPerSecond > 0.0
             ? static_cast<double>(aSample) / samplesPerSecond
             : 0.0;
}

void PullBufferStream::restartFeedLocked() {
  SOLOUD_TEST_BARRIER(pullSeekDiscarding);
  // Discard the currently buffered decoded range without zeroing the
  // underlying memory so the circular buffer can continue from the start.
  resetBufferWindow(0, 0, 0.0, 0, 0);
  // This discards even a completely delivered stream. Reopen the feed as an
  // out-of-buffer seek does: otherwise hasEnded() sees an empty ended buffer,
  // so the voice stops (or, looping, stays silent), and every later delivery
  // is refused. This covers the mixer's rewind of a looping voice at its end
  // too.
  mDataIsEnded.store(false);
  mDecoderDrained.store(false);
  if (mPCMformat.dataType == BufferType::AUTO && mStreamDecoder) {
    replaceDecoderLocked();
  }
  mWaitingForData.store(false);
}

void PullBufferStream::replaceDecoderLocked() {
  mStreamDecoder = std::make_unique<StreamDecoder>();
  mStreamDecoder->setTotalAudioSizeBytes(mAudioSizeBytes);
  mDecoderOwes.store(false);
  mDecoderBusy.store(false);
}

void PullBufferStream::resetBufferWindow(uint64_t decodedSamplesRead,
                                         uint64_t decodedSamplesWritten,
                                         double bufferStartTime,
                                         uint64_t totalReceivedBytes,
                                         uint64_t sequentialReadOffset) {
  mCircularBuffer.advanceRead(mCircularBuffer.available());
  mEncodedBuffer.clear();
  mDecodedBacklog.clear();
  mDecodedBacklogSize.store(0, std::memory_order_relaxed);
  mDecodedSamplesRead = decodedSamplesRead;
  mDecodedSamplesWritten = decodedSamplesWritten;
  mBufferStartTime = bufferStartTime;
  mTotalReceivedBytes = totalReceivedBytes;
  mSequentialReadOffset = sequentialReadOffset;
}

void PullBufferStream::resetProbeState() {
  mProbedDuration = 0.0;
  mTailProbeChunkSeen = false;
  mDurationProbeTailRangeStart = 0;
  mDurationProbeTailRangeEnd = 0;
  mNextTailOffset = 0;
  mTailProbeMisses = 0;
  mSeekTableBuildChunks = 0;
  mTailProbeBuffer.clear();
}

void PullBufferStream::resetDecoderForSeek(uint64_t targetSample,
                                           uint64_t byteOffset) {
  if (mPCMformat.dataType != BufferType::AUTO || !mStreamDecoder) return;
  const DetectedType type = mStreamDecoder->getWrapperType();
  if (type == DetectedType::BUFFER_OGG_OPUS ||
      type == DetectedType::BUFFER_OGG_VORBIS ||
      type == DetectedType::BUFFER_WAV ||
      type == DetectedType::BUFFER_MP3_STREAM ||
      type == DetectedType::BUFFER_MP3_WITH_ID3 ||
      type == DetectedType::BUFFER_FLAC) {
    mStreamDecoder->prepareForSeek(targetSample, byteOffset);
  } else {
    replaceDecoderLocked();
  }
}

PlayerErrors PullBufferStream::setPullBufferStream(
    Player *aPlayer, ActiveSound *aParent,
    unsigned int bufferSizeBytes, double bufferTriggerPosition,
    unsigned int sampleRate, unsigned int channels, BufferType format,
    uint64_t audioSizeBytes,
    dartOnBufferingCallback_t onBufferingCallback,
    dartOnMetadataCallback_t onMetadataCallback,
    dartOnMoreDataIsNeededCallback_t onMoreDataIsNeededCallback,
    dartOnAudioDurationCallback_t onAudioDurationCallback) {
  if (aPlayer == nullptr || aParent == nullptr) {
    return PlayerErrors::nullPointer;
  }
  // Written so a NaN position fails too. A size past INT32_MAX is a negative
  // Dart int: allocating it would reserve gigabytes (and abort on the web).
  if (bufferSizeBytes == 0 || bufferSizeBytes > INT32_MAX ||
      !(bufferTriggerPosition >= 0.0 && bufferTriggerPosition <= 1.0)) {
    return PlayerErrors::invalidParameter;
  }
  if (sampleRate == 0 || channels == 0) {
    return PlayerErrors::invalidParameter;
  }
  if (audioSizeBytes == 0) {
    return PlayerErrors::invalidParameter;
  }

  mThePlayer = aPlayer;
  mParent = aParent;
  mBufferTriggerPosition = bufferTriggerPosition;
  mAudioSizeBytes = audioSizeBytes;
  // Bytes per sample of the incoming data. The decoded output is always
  // float, but the PCM decode path needs the input width to frame the
  // encoded buffer correctly (and getLength() needs it for PCM durations).
  unsigned int bytesPerSample = 4;
  switch (format) {
  case BufferType::PCM_S8:
    bytesPerSample = 1;
    break;
  case BufferType::PCM_S16LE:
    bytesPerSample = 2;
    break;
  default:
    // PCM_F32LE, PCM_S32LE and AUTO (decoders output float) are 4 bytes.
    bytesPerSample = 4;
    break;
  }
  mPCMformat = {sampleRate, channels, bytesPerSample, format};
  // A voice takes its format from these when it starts (SoLoud's
  // AudioSourceInstance::init()), over what PullBufferStreamInstance's
  // constructor seeded: until the first decode updates them, they must be
  // the declared format, not SoLoud's default of 44.1 kHz mono.
  mBaseSamplerate = static_cast<float>(sampleRate);
  mChannels = channels;
  mTotalReceivedBytes = 0;
  mSequentialReadOffset = 0;
  mDecodedSamplesRead = 0;
  mDecodedSamplesWritten = 0;
  mBufferStartTime = 0.0;
  mDataIsEnded.store(false);
  mDecoderDrained.store(false);
  mIsBuffering.store(false);
  mWaitingForData.store(false);
  mMetadataReceived.store(false);
  mPendingSeek.store(false);
  mPendingSeekTime = 0.0;
  mPendingSeekByteOffset = 0;
  mSeekUnresolved.store(false);
  mOnBufferingCallback.store(onBufferingCallback);
  mOnMetadataCallback.store(onMetadataCallback);
  mOnMoreDataIsNeededCallback.store(onMoreDataIsNeededCallback);
  mOnAudioDurationCallback.store(onAudioDurationCallback);
  // Recorded with the callables: the gate retires by generation, so a
  // registration made after a retirement must carry the new one.
  mDartCallbackGeneration.store(dart_callbacks::currentGeneration(),
                                std::memory_order_release);
  mDurationProbeState = DurationProbeState::None;
  resetProbeState();

  // Align buffer size to a whole number of float frames.
  const size_t frameSize = channels * sizeof(float);
  size_t capacitySamples = bufferSizeBytes / sizeof(float);
  if (frameSize > 0) {
    capacitySamples = (bufferSizeBytes / frameSize) * channels;
  }
  mCircularBuffer.setCapacity(capacitySamples);

  mEncodedBuffer.clear();
  mDecodeScratch.clear();

  if (format == BufferType::AUTO) {
    replaceDecoderLocked();
    mDurationProbeState = DurationProbeState::Probing;
  } else {
    // PCM formats: duration is known from the declared size and format.
    mStreamDecoder.reset();
    const double bytesPerSecond = static_cast<double>(sampleRate) *
                                  static_cast<double>(channels) *
                                  static_cast<double>(mPCMformat.bytesPerSample);
    if (bytesPerSecond > 0.0) {
      mProbedDuration = static_cast<double>(audioSizeBytes) / bytesPerSecond;
    }
    mDurationProbeState = DurationProbeState::Done;
    finishDurationProbe(mProbedDuration);
  }
  {
    // Nothing else uses the stream yet; locked only to keep the rule that
    // deferred callbacks are taken under the decode mutex.
    std::unique_lock<std::mutex> lock(mDecodeMutex);
    DeferredCallbacks callbacks = takeDeferredCallbacksLocked();
    lock.unlock();
    deliverDeferredCallbacks(callbacks);
  }

// On the web the Dart callback is stored on globalThis after the WASM call
// returns, so we cannot request data from inside the C++ call. The web binding
// triggers the initial request manually once the callback is registered.
#ifndef __EMSCRIPTEN__
  // Immediately request the first chunk so the caller can start loading data.
  requestMoreDataIfNeeded();
#endif

  return PlayerErrors::noError;
}

void PullBufferStream::resetPullBufferStream() {
  {
    // Held so the mixer, which decodes and drains under it, and a delivery
    // never find the decoder or the buffers replaced mid-use.
    std::lock_guard<std::mutex> lock(mDecodeMutex);
    // The mixer takes samples from the circular buffer and counts them as
    // read with only the audio mutex held (getAudio() must not wait for a
    // delivery decoding under the decode mutex). Holding the audio mutex
    // keeps a reset from landing between that read and its count, which
    // would leave the reset stream claiming samples it does not have. It is
    // taken after the decode mutex, so that a reset waiting for a delivery's
    // decode does not hold the mixer up meanwhile: nothing holding the audio
    // mutex waits for the decode mutex (see its declaration).
    AudioMutexLock audioLock(mThePlayer->soloud);
    mCircularBuffer.clear();
    mEncodedBuffer.clear();
    mDecodeScratch.clear();
    mDecodedBacklog.clear();
    mDecodedBacklogSize.store(0, std::memory_order_relaxed);
    mTotalReceivedBytes = 0;
    mSequentialReadOffset = 0;
    mDecodedSamplesRead = 0;
    mDecodedSamplesWritten = 0;
    mBufferStartTime = 0.0;
    mDataIsEnded.store(false);
    mDecoderDrained.store(false);
    mIsBuffering.store(false);
    mWaitingForData.store(false);
    mMetadataReceived.store(false);
    mPendingSeek.store(false);
    mPendingSeekTime = 0.0;
    mPendingSeekByteOffset = 0;
    mSeekUnresolved.store(false);
    mSeekCompletedSinceCheck.store(false);
    mStreamPositionPending.store(false, std::memory_order_relaxed);
    mDeferredMove.store(PullStreamMove::None);
    mDeferredCallbacks = DeferredCallbacks();
    resetProbeState();
    if (mPCMformat.dataType == BufferType::AUTO) {
      replaceDecoderLocked();
      mDurationProbeState = DurationProbeState::Probing;
    } else {
      mDurationProbeState = DurationProbeState::Done;
    }
  }
  requestMoreDataIfNeeded();
}

void PullBufferStream::setDataIsEndedLocked() {
  if (mStreamDecoder) {
    mStreamDecoder->setDataEnded();
  }
  // Decode any remaining encoded data. Some formats need several passes (or
  // all data to be present) before they can produce decoded samples.
  size_t lastCircularSize = 0;
  size_t lastBacklogSize = 0;
  do {
    lastCircularSize = mCircularBuffer.available();
    lastBacklogSize = mDecodedBacklog.size();
    decodePendingDataLocked();
  } while (mCircularBuffer.available() != lastCircularSize ||
           mDecodedBacklog.size() != lastBacklogSize);
  mDataIsEnded.store(true);

  // If the decoder now knows the duration (e.g. small Ogg files), report it.
  if (mDurationProbeState != DurationProbeState::Done && mStreamDecoder &&
      mStreamDecoder->getDuration() > 0.0) {
    finishDurationProbe(mStreamDecoder->getDuration());
  }
  // addAudioData(), the only caller, runs the buffering check once it has
  // released the decode mutex.
}

void PullBufferStream::getBufferTimeRange(double &startTime, double &endTime) const {
  std::lock_guard<std::mutex> lock(mDecodeMutex);
  startTime = getBufferStartTimeLocked();
  endTime = getBufferEndTimeLocked();
}

double PullBufferStream::getBufferStartTimeLocked() const {
  const unsigned int sampleRate = mPCMformat.sampleRate;
  const unsigned int channels = mPCMformat.channels;
  if (sampleRate == 0 || channels == 0) return 0.0;

  // The decoded window is the actual contents of the circular buffer. As the
  // playhead consumes samples, mDecodedSamplesRead advances and
  // mCircularBuffer.available() shrinks by the same amount, so their sum (the
  // decoded end) stays constant until new data is loaded. The red bar drawn
  // from [startTime, endTime] therefore stays steady and the playhead moves
  // inside it until the trigger position requests more data.
  const double endTime = getBufferEndTimeLocked();
  const double startTimeFromCapacity =
      endTime - static_cast<double>(mCircularBuffer.capacity()) /
                    static_cast<double>(sampleRate * channels);

  // Out-of-buffer seeks set mBufferStartTime to the logical start of the valid
  // decoded window. Clamp the computed start to it so the red bar never shows
  // stale decoded audio to the left of the playhead.
  // During normal playback the sliding capacity-based window is used from the
  // start, so the red bar stays steady as the playhead advances.
  double startTime = startTimeFromCapacity;
  if (mBufferStartTime > 0.0) {
    startTime = std::max(startTime, mBufferStartTime);
  }

  const double totalLength = getLengthLocked();
  if (totalLength > 0.0) {
    return std::max(0.0, std::min(startTime, totalLength));
  }
  return std::max(0.0, startTime);
}

double PullBufferStream::getBufferEndTimeLocked() const {
  const unsigned int sampleRate = mPCMformat.sampleRate;
  const unsigned int channels = mPCMformat.channels;
  if (sampleRate == 0 || channels == 0) return 0.0;
  // The mixer takes samples from the circular buffer before it adds them to
  // mDecodedSamplesRead, without the decode mutex, so the sum of the two can
  // come out a block short. The samples written minus the backlog not yet in
  // the buffer is the same end, and both change only under the decode mutex
  // held here.
  const double endTime = static_cast<double>(mDecodedSamplesWritten -
                                              mDecodedBacklog.size()) /
                         static_cast<double>(sampleRate * channels);
  const double totalLength = getLengthLocked();
  if (totalLength > 0.0) {
    return std::min(endTime, totalLength);
  }
  return endTime;
}

PlayerErrors PullBufferStream::addAudioData(const void *aData,
                                            unsigned int aDataLen,
                                            uint64_t aOffset) {
  if (mDataIsEnded.load()) {
    return PlayerErrors::streamEndedAlready;
  }
  if (aDataLen == 0) {
    DeferredCallbacks callbacks;
    {
      std::lock_guard<std::mutex> lock(mDecodeMutex);
      decodePendingDataLocked();
      callbacks = takeDeferredCallbacksLocked();
    }
    deliverDeferredCallbacks(callbacks);
    // A seek this decode completed resumes playback through the check.
    if (mSeekCompletedSinceCheck.load())
      checkBuffering();
    return PlayerErrors::noError;
  }

  bool isSequential = false;
  {
    // The decoder and the bookkeeping below are guarded by the decode mutex
    // (see its declaration). It is released between queueing the bytes and
    // decoding them, so the mixer can decode them meanwhile.
    std::unique_lock<std::mutex> lock(mDecodeMutex);

    // A chunk at kAppendOffset continues the feed wherever it stands. Any
    // other offset, 0 included, is where the chunk lies in the stream: a seek
    // to the start, or a looping voice at its end, asks for offset 0 too.
    isSequential =
        (aOffset == kAppendOffset || aOffset == mSequentialReadOffset);

    // A chunk that neither continues the feed nor is one the duration probe
    // asked for (below) is not data the stream waits for: the answer to a
    // request that a seek, a rewind or a reset has replaced since (several
    // seeks in quick succession, say), or a tail chunk still in flight when
    // the probe finished. Fed to the decoder, it would play where the feed
    // stands, in place of the audio there. It is dropped, and ends the wait
    // only if it answers the last request: otherwise the data of that request
    // is still on its way. (Without a probe the tail range is empty.)
    const bool forTailProbe =
        mDurationProbeState == DurationProbeState::TailRequested &&
        aOffset >= mDurationProbeTailRangeStart.load() &&
        aOffset < mDurationProbeTailRangeEnd.load();
    if (!isSequential && !forTailProbe) {
      const bool answersLastRequest = aOffset == mLastRequestedOffset;
      SOLOUD_DEBUG_LOG(
          "[PullBuffer] addAudioData dropped len=%u offset=%llu "
          "expected=%llu\n",
          aDataLen, static_cast<unsigned long long>(aOffset),
          static_cast<unsigned long long>(mSequentialReadOffset));
      lock.unlock();
      if (answersLastRequest) mWaitingForData.store(false);
      requestMoreDataIfNeeded();
      return PlayerErrors::noError;
    }

    uint64_t effectiveOffset = aOffset;
    if (aOffset == kAppendOffset) {
      effectiveOffset = mSequentialReadOffset;
    }

    const auto *bytes = static_cast<const unsigned char *>(aData);

    // A chunk inside the requested Ogg tail-probe range that does not
    // continue the sequential feed is the probe's alone: it is not stored in
    // the circular buffer, only read for the duration and discarded. One that
    // does continue the feed is played like any other, wherever it lies, and
    // read for the duration too if it holds what the probe is waiting for
    // (below): taking it for the probe's alone would leave the feed waiting
    // for the same offset without end.
    if (forTailProbe && !isSequential) {
      mTotalReceivedBytes += aDataLen;
      feedTailProbe(bytes, aDataLen, aOffset, /*aProbeOnly*/ true);
      SOLOUD_DEBUG_LOG(
          "[PullBuffer] addAudioData tail probe len=%u offset=%llu "
          "nextTailOffset=%llu\n",
          aDataLen, static_cast<unsigned long long>(aOffset),
          static_cast<unsigned long long>(mNextTailOffset));
      // A seek that was waiting for the duration to find its byte offset.
      applyPendingSeek();
      DeferredCallbacks callbacks = takeDeferredCallbacksLocked();
      lock.unlock();
      deliverDeferredCallbacks(callbacks);
      mWaitingForData.store(false);
      requestMoreDataIfNeeded();
      return PlayerErrors::noError;
    }

    mEncodedBuffer.insert(mEncodedBuffer.end(), bytes, bytes + aDataLen);
    mTotalReceivedBytes += aDataLen;
    if (isSequential && effectiveOffset == mSequentialReadOffset) {
      mSequentialReadOffset += aDataLen;
    }
    if (mDurationProbeState == DurationProbeState::TailRequested &&
        isSequential) {
      feedTailProbe(bytes, aDataLen, effectiveOffset, /*aProbeOnly*/ false);
      // A seek that was waiting for the duration to find its byte offset.
      // It discards this chunk and asks for the data at its target.
      if (mDurationProbeState == DurationProbeState::Done) applyPendingSeek();
    }
    if (mDurationProbeState == DurationProbeState::BuildingSeekTable) {
      ++mSeekTableBuildChunks;
    }
  }
  SOLOUD_TEST_BARRIER(pullDataQueued);

  DeferredCallbacks callbacks;
  {
    std::lock_guard<std::mutex> lock(mDecodeMutex);
    // If the sequential feed has reached the declared end of the file, mark
    // the stream as ended so the decoder can flush its final frames and the
    // voice can finish cleanly. Callers no longer need to explicitly call
    // setDataIsEnded once the total audioSizeBytes is known.
    if (mSequentialReadOffset >= mAudioSizeBytes) {
      setDataIsEndedLocked();
    }

    decodePendingDataLocked();

    // After decoding the first sequential chunk, try to determine the total
    // duration from the format header for formats that provide it.
    if (mDurationProbeState == DurationProbeState::Probing && isSequential) {
      probeDurationFromFirstChunk();
    }
    callbacks = takeDeferredCallbacksLocked();
    // New data has arrived, so we are no longer waiting for the previous
    // request. Reset before the buffering check: both it and the call below
    // ask for more, and the second must find the request of the first.
    mWaitingForData.store(false);
  }

  // With the decode mutex released: the callbacks run Dart synchronously on
  // the web, and the check calls into the Player.
  deliverDeferredCallbacks(callbacks);
  checkBuffering();
  requestMoreDataIfNeeded();
  return PlayerErrors::noError;
}

#ifdef __EMSCRIPTEN__
void PullBufferStream::takeDecoderOutput() {
  DeferredCallbacks callbacks;
  {
    std::lock_guard<std::mutex> lock(mDecodeMutex);
    // Not the decoder that called: replaced since.
    if (!mStreamDecoder || !mStreamDecoder->decodesLater()) return;
    decodeOnceLocked(/*aUnderAudioMutex*/ false, /*aDecoderHoldsMore*/ true);
    callbacks = takeDeferredCallbacksLocked();
  }
  // As for a delivery.
  deliverDeferredCallbacks(callbacks);
  checkBuffering();
  requestMoreDataIfNeeded();
}
#endif

void PullBufferStream::probeDurationFromFirstChunk() {
  if (mDurationProbeState != DurationProbeState::Probing) return;
  if (!mStreamDecoder) return;

  const DetectedType type = mStreamDecoder->getWrapperType();
  switch (type) {
  case DetectedType::BUFFER_FLAC:
  case DetectedType::BUFFER_OGG_FLAC:
  case DetectedType::BUFFER_WAV:
  case DetectedType::BUFFER_MP3_WITH_ID3:
  case DetectedType::BUFFER_MP3_STREAM: {
    const double duration = mStreamDecoder->getDuration();
    if (duration > 0.0) {
      finishDurationProbe(duration);
    }
    break;
  }
  case DetectedType::BUFFER_OGG_VORBIS:
  case DetectedType::BUFFER_OGG_OPUS: {
    // Ogg durations are not in the header; request the last 64 KB of the
    // file and read the granule position of the final Ogg page.
    // For files that fit in 64 KB, do not switch to tail probing; the
    // duration will be reported once the whole stream is decoded.
    if (mAudioSizeBytes > 65536) {
      const uint64_t tailOffset = mAudioSizeBytes - 65536;
      mDurationProbeTailRangeStart.store(tailOffset);
      mDurationProbeTailRangeEnd.store(mAudioSizeBytes);
      mNextTailOffset.store(tailOffset);
      mSeekTableBuildChunks = 0;
      mDurationProbeState = DurationProbeState::BuildingSeekTable;
      // The delivery running this probe asks for the next chunk once it has
      // released the decode mutex.
    }
    break;
  }
  default:
    // Format not yet detected or unsupported; wait for more data.
    break;
  }
}

#if !defined(NO_XIPH_LIBS)
/// Extract the total duration from the final (EOS) Ogg page contained in a tail
/// chunk. Returns a negative value if the EOS page is not yet present.
static double extractOggDurationFromTail(const std::vector<unsigned char> &tail,
                                         int sampleRate, int preSkip) {
  if (tail.empty() || sampleRate <= 0) return -1.0;
  ogg_sync_state oy;
  ogg_page og;
  ogg_sync_init(&oy);
  ogg_int64_t lastGranule = -1;
  size_t bytesWritten = 0;
  const unsigned char *data = tail.data();
  const size_t size = tail.size();
  int ret;
  while (bytesWritten < size) {
    char *buffer = ogg_sync_buffer(&oy, size - bytesWritten);
    const size_t toWrite = size - bytesWritten;
    memcpy(buffer, data + bytesWritten, toWrite);
    ogg_sync_wrote(&oy, toWrite);
    bytesWritten += toWrite;
    while ((ret = ogg_sync_pageout(&oy, &og)) != 0) {
      if (ret == 1) {
        const ogg_int64_t granule = ogg_page_granulepos(&og);
        if (granule >= 0) {
          lastGranule = granule;
        }
        if (ogg_page_eos(&og)) {
          ogg_sync_clear(&oy);
          if (lastGranule < 0) return -1.0;
          const ogg_int64_t samples = lastGranule - preSkip;
          if (samples <= 0) return 0.0;
          return static_cast<double>(samples) /
                 static_cast<double>(sampleRate);
        }
      }
      // ret == -1 indicates a sync loss in the middle of the tail data (the
      // tail can start inside a page); keep calling pageout to resync.
    }
  }
  ogg_sync_clear(&oy);
  return -1.0;
}
#endif

void PullBufferStream::feedTailProbe(const unsigned char *aData,
                                     unsigned int aDataLen, uint64_t aOffset,
                                     bool aProbeOnly) {
  if (mDurationProbeState != DurationProbeState::TailRequested) return;
  // The probe reads the tail in order: only the bytes from the offset it is
  // waiting for are of use. They can start anywhere in a chunk of the
  // sequential feed.
  const uint64_t next = mNextTailOffset.load();
  const uint64_t end = aOffset + aDataLen;
  if (aOffset <= next && next < end) {
    mTailProbeBuffer.insert(mTailProbeBuffer.end(), aData + (next - aOffset),
                            aData + aDataLen);
    mNextTailOffset.store(end);
    mTailProbeMisses = 0;
    probeDurationFromOggTail(aOffset);
  } else if (aProbeOnly) {
    // An answer the probe cannot use (a repeated chunk, one out of order).
    ++mTailProbeMisses;
  }
  if (mDurationProbeState != DurationProbeState::TailRequested) return;
  // The probe must end, or its tail would be asked for, and the chunks in
  // its range taken for it, for as long as the stream lives: when the whole
  // tail has arrived without the last page (a truncated file, or not Ogg
  // data), or the answers keep being of no use, the duration stays unknown
  // and the stream plays on to the end of its data.
  if (mNextTailOffset.load() >= mDurationProbeTailRangeEnd.load() ||
      mTailProbeMisses >= kMaxTailProbeMisses) {
    mTailProbeBuffer.clear();
    mTailProbeBuffer.shrink_to_fit();
    mDurationProbeState = DurationProbeState::None;
  }
}

void PullBufferStream::probeDurationFromOggTail(uint64_t aOffset) {
  (void)aOffset;
#if !defined(NO_XIPH_LIBS)
  if (mDurationProbeState != DurationProbeState::TailRequested) return;
  if (mTailProbeBuffer.empty()) return;

  // Use the decoder wrapper to obtain the correct granule sample rate and
  // any header pre-skip (Opus). Fall back to the decoded PCM sample rate if
  // the wrapper does not provide a granule rate.
  int sampleRate = 0;
  int preSkip = 0;
  if (mStreamDecoder) {
    sampleRate = mStreamDecoder->granuleSampleRate();
    preSkip = mStreamDecoder->preSkip();
  }
  if (sampleRate <= 0) {
    sampleRate = static_cast<int>(mPCMformat.sampleRate);
  }

  const double duration =
      extractOggDurationFromTail(mTailProbeBuffer, sampleRate, preSkip);
  if (duration >= 0.0) {
    mTailProbeBuffer.clear();
    mTailProbeChunkSeen = true;
    finishDurationProbe(duration);
  }
#else
  // Ogg support is not available in this build; leave the duration unknown.
  mDurationProbeState = DurationProbeState::Done;
#endif
}

void PullBufferStream::finishDurationProbe(double duration) {
  mProbedDuration = duration;
  mDurationProbeState = DurationProbeState::Done;
  mDeferredCallbacks.hasDuration = true;
  mDeferredCallbacks.duration = duration;
}

PullBufferStream::DeferredCallbacks
PullBufferStream::takeDeferredCallbacksLocked() {
  DeferredCallbacks taken;
  std::swap(taken, mDeferredCallbacks);
  return taken;
}

void PullBufferStream::deliverDeferredCallbacks(DeferredCallbacks &aCallbacks) {
  for (AudioMetadata &metadata : aCallbacks.metadata)
    callOnMetadataCallback(metadata);
  if (aCallbacks.hasDuration)
    callOnAudioDurationCallback(aCallbacks.duration);
}

void PullBufferStream::decodePendingDataLocked(bool aUnderAudioMutex) {
  // One pass gives no more than the circular buffer can hold. On the way to
  // the target of an unresolved seek nothing is kept, so a delivery goes on
  // with what the decoder still has: left there, it would pile up while the
  // voice waits. The mixer does one pass, and a short one (decodeOnceLocked()).
  bool decoderHoldsMore = false;
  do {
    const uint64_t writtenBefore = mDecodedSamplesWritten;
    decodeOnceLocked(aUnderAudioMutex, decoderHoldsMore);
    decoderHoldsMore = mDecodedSamplesWritten != writtenBefore;
  } while (!aUnderAudioMutex && decoderHoldsMore && mSeekUnresolved.load());
}

void PullBufferStream::decodeOnceLocked(bool aUnderAudioMutex,
                                        bool aDecoderHoldsMore) {
  // First, move any previously decoded samples that did not fit into the
  // circular buffer. If the circular buffer is still full, we cannot accept
  // any newly decoded samples either, so stop here.
  drainBacklogLocked();
  // A decoder that gives its audio later gives all it has, to the main thread
  // only, when it says so: what does not fit waits in the backlog, for the
  // mixer to move.
  const bool decodesLater = mStreamDecoder && mStreamDecoder->decodesLater();
  if (!mDecodedBacklog.empty() && !decodesLater) {
    SOLOUD_DEBUG_LOG(
        "[PullBuffer] decodePendingData: buffer full, backlog=%zu\n",
        mDecodedBacklog.size());
    return;
  }

  // Maximum number of decoded samples the circular buffer can still accept.
  size_t maxAllowedSamples =
      mDecodedSamplesRead + mCircularBuffer.capacity() > mDecodedSamplesWritten
          ? (mDecodedSamplesRead + mCircularBuffer.capacity()) - mDecodedSamplesWritten
          : 0;
  if (maxAllowedSamples == 0 && !decodesLater) {
    return;
  }
  // With an unresolved seek the whole buffer is free on every pass: the mixer
  // must not spend a block on decoding all of that.
  if (aUnderAudioMutex && mSeekUnresolved.load()) {
    const size_t quarterSecond =
        static_cast<size_t>(mPCMformat.sampleRate / 4) * mPCMformat.channels;
    maxAllowedSamples =
        std::min(maxAllowedSamples,
                 std::max<size_t>(quarterSecond, mPCMformat.channels));
  }

  if (mPCMformat.dataType == BufferType::AUTO) {
    if (!mStreamDecoder) {
      if (mDataIsEnded.load()) mDecoderDrained.store(true);
      return;
    }

    // dr_mp3 can fail to decode the next frame when only a tiny chunk of
    // encoded data is available, especially with 1 KB input chunks. Wait until
    // we have at least a few kilobytes (or the stream has ended) before asking
    // the decoder to produce more frames.
    constexpr size_t kMinEncodedBufferForDecode = 16 * 1024;
    if (mEncodedBuffer.size() < kMinEncodedBufferForDecode &&
        !mDataIsEnded.load() && !aDecoderHoldsMore) {
      return;
    }

    int sampleRate = mThePlayer->mSampleRate;
    int channels = mThePlayer->mChannels;
#ifdef __EMSCRIPTEN__
    mStreamDecoder->setSoundHash(mParent->soundHash);
#endif
    auto [decoded, error] = mStreamDecoder->decode(
        mEncodedBuffer, &sampleRate, &channels, [&](AudioMetadata meta) {
          // Reported once the caller has released the decode mutex.
          if (this->mOnMetadataCallback != nullptr)
            this->mDeferredCallbacks.metadata.push_back(std::move(meta));
        }, maxAllowedSamples);
    SOLOUD_TEST_BARRIER(pullDecoding);
    // Asked again: the first data makes the decoder.
    if (mStreamDecoder->decodesLater()) {
      mDecoderOwes.store(mStreamDecoder->hasPendingData());
      mDecoderBusy.store(mStreamDecoder->isBusy());
    }
    // With room in the buffer and nothing more to give, after the end of the
    // data (an error too: it would keep the voice from ever ending).
    if (decoded.empty() && mDataIsEnded.load() && !mDecoderOwes.load())
      mDecoderDrained.store(true);

    switch (error) {
    case DecoderError::FormatNotSupported:
      return; // Caller will continue to retry or fail eventually.
    case DecoderError::NoXiphLibs:
      return;
    case DecoderError::FailedToCreateDecoder:
      return;
    case DecoderError::ErrorReadingOggOpusPage:
      return;
    case DecoderError::CodecError:
      return;
    default:
      break;
    }

    if (!decoded.empty()) {
      if (!mMetadataReceived.load()) {
        // A play() of this stream reads the format while it creates the
        // voice: PullBufferStreamInstance's constructor under the decode
        // mutex, and SoLoud's AudioSourceInstance::init() under the audio
        // mutex. It is taken after the decode mutex, as in reset().
        std::optional<AudioMutexLock> audioLock;
        if (!aUnderAudioMutex) audioLock.emplace(mThePlayer->soloud);
        if (sampleRate != -1) {
          mPCMformat.sampleRate = static_cast<unsigned int>(sampleRate);
          mBaseSamplerate = static_cast<float>(sampleRate);
        }
        if (channels != -1) {
          mPCMformat.channels = static_cast<unsigned int>(channels);
          mChannels = static_cast<unsigned int>(channels);
        }
        mMetadataReceived.store(true);
      }
      storeDecodedLocked(decoded.data(), decoded.size(), aUnderAudioMutex);
      // Once decoded, the encoded data is consumed from the pending buffer.
      mEncodedBuffer.clear();

      // For formats whose duration becomes known only after decoding (e.g.
      // small Ogg files once the EOS page is seen), report it now. Before the
      // pending seek, which can need it to find its offset: tried without it,
      // the seek would wait for the next chunk.
      if (mDurationProbeState == DurationProbeState::Probing &&
          mStreamDecoder && mStreamDecoder->getDuration() > 0.0) {
        finishDurationProbe(mStreamDecoder->getDuration());
      }
      applyPendingSeek(aUnderAudioMutex);
      // Such a decoder does not call again with nothing to give. The samples
      // are in the buffer by now, for a mixer that finds this set.
      if (mStreamDecoder && mStreamDecoder->decodesLater() &&
          mDataIsEnded.load() && !mDecoderOwes.load())
        mDecoderDrained.store(true);
    }
  } else {
    // Raw PCM: convert to float and write into the circular buffer.
    const size_t frameSize = mPCMformat.bytesPerSample * mPCMformat.channels;
    const size_t framesToProcess = std::min(
        mEncodedBuffer.size() / frameSize,
        maxAllowedSamples / mPCMformat.channels);
    if (framesToProcess == 0) {
      // With room in the buffer: what is left is less than a frame.
      if (mDataIsEnded.load()) mDecoderDrained.store(true);
      return;
    }

    const size_t samples = framesToProcess * mPCMformat.channels;
    mDecodeScratch.resize(samples * sizeof(float));
    float *floatData = reinterpret_cast<float *>(mDecodeScratch.data());

    const auto *src = mEncodedBuffer.data();
    switch (mPCMformat.dataType) {
    case BufferType::PCM_F32LE:
      std::memcpy(floatData, src, samples * sizeof(float));
      break;
    case BufferType::PCM_S8:
      convertS8ToFloats(reinterpret_cast<const int8_t *>(src), floatData,
                        static_cast<unsigned int>(samples));
      break;
    case BufferType::PCM_S16LE: {
      if ((reinterpret_cast<uintptr_t>(src) & 1u) == 0) {
        convertInt16ToFloats(reinterpret_cast<const int16_t *>(src), floatData,
                             static_cast<unsigned int>(samples));
      } else {
        for (size_t i = 0; i < samples; ++i) {
          int16_t s = 0;
          std::memcpy(&s, src + i * 2, sizeof(int16_t));
          floatData[i] = static_cast<float>(s) * (1.0f / 32768.0f);
        }
      }
      break;
    }
    case BufferType::PCM_S32LE: {
      if ((reinterpret_cast<uintptr_t>(src) & 3u) == 0) {
        convertInt32ToFloats(reinterpret_cast<const int32_t *>(src), floatData,
                             static_cast<unsigned int>(samples));
      } else {
        for (size_t i = 0; i < samples; ++i) {
          int32_t s = 0;
          std::memcpy(&s, src + i * 4, sizeof(int32_t));
          floatData[i] = static_cast<float>(s) * (1.0f / 2147483648.0f);
        }
      }
      break;
    }
    default:
      break;
    }
    SOLOUD_TEST_BARRIER(pullDecoding);

    storeDecodedLocked(floatData, samples, aUnderAudioMutex);
    mEncodedBuffer.erase(mEncodedBuffer.begin(),
                         mEncodedBuffer.begin() + framesToProcess * frameSize);
    mMetadataReceived.store(true);
    SOLOUD_DEBUG_LOG(
        "[PullBuffer] decodePendingData PCM frames=%zu backlog=%zu\n",
        framesToProcess, mDecodedBacklog.size());
    applyPendingSeek(aUnderAudioMutex);
  }
}

void PullBufferStream::storeDecodedLocked(const float *aSamples, size_t aCount,
                                          bool aUnderAudioMutex) {
  const bool seeking = mSeekUnresolved.load();
  if (seeking) {
    const uint64_t start = mDecodedSamplesWritten;
    const uint64_t target = sampleAtLocked(mPendingSeekTime);
    const size_t dropped =
        target > start
            ? static_cast<size_t>(std::min<uint64_t>(target - start, aCount))
            : 0;
    aSamples += dropped;
    aCount -= dropped;
    // The mixer does not read meanwhile (see mSeekUnresolved), so the read
    // position is this thread's to move. The samples dropped never were in
    // the buffer: a seek must not look for them there.
    mDecodedSamplesWritten += dropped;
    mDecodedSamplesRead = mDecodedSamplesWritten.load();
    mBufferStartTime = timeOfSampleLocked(mDecodedSamplesWritten);
  }

  // Account for every sample the decoder produced, even if the circular
  // buffer cannot hold them all right now.
  mDecodedSamplesWritten += aCount;
  // After what waits already, if anything does.
  const size_t written =
      mDecodedBacklog.empty() ? mCircularBuffer.write(aSamples, aCount) : 0;
  if (written < aCount) {
    mDecodedBacklog.insert(mDecodedBacklog.end(), aSamples + written,
                           aSamples + aCount);
    mDecodedBacklogSize.store(mDecodedBacklog.size(),
                              std::memory_order_relaxed);
  }

  if (seeking && aCount > 0) {
    // Decoding has reached the target before its offset was known.
    moveVoiceLocked(mPendingSeekTime, aUnderAudioMutex);
    mPendingSeek.store(false);
    mSeekCompletedSinceCheck.store(true);
    mSeekUnresolved.store(false, std::memory_order_release);
  }
}

void PullBufferStream::moveVoiceLocked(double aSeconds,
                                       bool aUnderAudioMutex) {
  if (aUnderAudioMutex) {
    if (auto *instance = mInstance.load(); instance != nullptr) {
      instance->mStreamPosition = aSeconds;
      instance->mSourceSamplePosition = static_cast<uint64_t>(
          std::floor(aSeconds * mPCMformat.sampleRate));
    }
    return;
  }
  // The mixer advances the voice's position every block, so a delivery must
  // not write it: the mixer's next getAudio() applies this.
  mPendingStreamPosition.store(aSeconds, std::memory_order_relaxed);
  mStreamPositionPending.store(true, std::memory_order_release);
}

void PullBufferStream::tryDecodePendingData() {
  // Only the mixer calls this, from getAudio(), with the audio mutex held.
  std::unique_lock<std::mutex> lock(mDecodeMutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
#ifdef MA_ENABLE_AUDIO_WORKLETS
  // The browser's decoder is not for the audio thread, nor made there: the
  // delivery of the first data makes it, on the main one.
  if (mStreamDecoder && !emscripten_is_main_browser_thread() &&
      (mStreamDecoder->decodesLater() ||
       mStreamDecoder->getWrapperType() == DetectedType::BUFFER_UNKNOWN))
    return;
#endif
  decodePendingDataLocked(/*aUnderAudioMutex*/ true);
  DeferredCallbacks callbacks = takeDeferredCallbacksLocked();
  lock.unlock();
  deliverDeferredCallbacks(callbacks);
}

void PullBufferStream::applyPendingSeek(bool aUnderAudioMutex) {
  if (!mPendingSeek.load()) return;

  // If we haven't resolved the encoded byte offset yet, try again now that
  // more data may have arrived.
  if (mPendingSeekByteOffset == 0) {
    // The decoder already has the rest of the file, the target included:
    // decoding on gets there with no new request.
    if (mSequentialReadOffset >= mAudioSizeBytes) return;
    // Past the end, now that the duration is known: to the end.
    const double target = mProbedDuration > 0.0
                              ? std::min(mPendingSeekTime, mProbedDuration)
                              : mPendingSeekTime;
    const uint64_t newOffset = timeToEncodedByteOffsetLocked(target);
    if (newOffset == 0) {
      // Still unknown; the caller will request more data to build the table.
      return;
    }

    // The offset is now known. Move the play head to the target and reset the
    // decoder so that the next incoming data is decoded from the new offset.
    const uint64_t targetSample = sampleAtLocked(target);
    resetBufferWindow(targetSample, targetSample, target, newOffset, newOffset);
    moveVoiceLocked(target, aUnderAudioMutex);
    resetDecoderForSeek(targetSample, newOffset);
    mPendingSeekByteOffset = newOffset;
    mDataIsEnded.store(false);
    mDecoderDrained.store(false);
    mWaitingForData.store(false);
    if (newOffset >= mAudioSizeBytes) {
      // To the end, as in seekLocked(): there is no data to ask for. The
      // buffering check that follows resumes the voice, which ends.
      mPendingSeek.store(false);
      mDataIsEnded.store(true);
      mDecoderDrained.store(true);
      mSeekCompletedSinceCheck.store(true);
    }
    mSeekUnresolved.store(false, std::memory_order_release);
    if (!mPendingSeek.load()) return;
  }

  if (mCircularBuffer.available() == 0) {
    // Need fresh data at the requested offset before the seek can be satisfied.
    return;
  }

  mPendingSeek.store(false);
  SOLOUD_TEST_BARRIER(pullSeekCompleted);
  // The play head was already moved by seek() or by the offset-resolution block
  // above; now that data is here, normal playback can resume. The buffering
  // check that resumes it is left to the delivery that brought the data (see
  // checkBuffering()): this can run on the mixer, and under mDecodeMutex.
  mSeekCompletedSinceCheck.store(true);
}

void PullBufferStream::drainBacklog() {
  // The audio thread calls this while the SoLoud mixer lock is held, and must
  // not wait for a delivery that is decoding. Use a try-lock; if the decode
  // mutex is busy, the backlog will be drained on the next audio callback.
  std::unique_lock<std::mutex> lock(mDecodeMutex, std::try_to_lock);
  if (!lock.owns_lock()) return;
  drainBacklogLocked();
}

void PullBufferStream::drainBacklogLocked() {
  if (mDecodedBacklog.empty()) return;

  size_t written = mCircularBuffer.write(mDecodedBacklog.data(),
                                          mDecodedBacklog.size());
  if (written > 0) {
    mDecodedBacklog.erase(mDecodedBacklog.begin(),
                          mDecodedBacklog.begin() + written);
    mDecodedBacklogSize.store(mDecodedBacklog.size(),
                              std::memory_order_relaxed);
  }
}

void PullBufferStream::requestMoreDataIfNeeded(bool aFromMixer) {
  uint64_t offset = 0;
  {
    std::unique_lock<std::mutex> lock(mDecodeMutex, std::defer_lock);
    if (aFromMixer) {
      // The mixer never waits for a delivery, which asks for more itself once
      // it is done.
      if (!lock.try_lock()) return;
    } else {
      lock.lock();
    }
    if (!nextDataRequestLocked(offset)) return;
    mLastRequestedOffset = offset;
  }
  // Called after releasing the decode mutex: on the web's main thread the
  // callback runs Dart synchronously, and Dart may deliver data from it.
  callOnMoreDataIsNeededCallback(offset);
}

bool PullBufferStream::nextDataRequestLocked(uint64_t &aOffset) {
  auto callback = mOnMoreDataIsNeededCallback.load();
  if (callback == nullptr) return false;
  // Disposed while a pinned delivery finishes (see pin()).
  if (mIsDestroyed.load()) return false;
  if (mDataIsEnded.load()) return false;
  if (mWaitingForData.load()) return false;
  // Asked for again once it gives the audio of what it has.
  if (mDecoderBusy.load()) return false;
  // The sequential feed has already reached the declared end of the file;
  // there is no more data to request.
  if (mSequentialReadOffset >= mAudioSizeBytes) return false;

  // A pending seek has the highest priority so it can resolve quickly and
  // does not get stuck behind the duration-probe tail. Once the seek offset
  // is known, mSequentialReadOffset is already set to that offset, so
  // requesting it continues the stream from the seek point.
  if (mPendingSeek.load()) {
    // A seek whose byte offset is still unknown resolves once the duration
    // is (see timeToEncodedByteOffsetLocked()), so the tail probe that finds
    // it comes first, and does not wait for the seek table: the voice is
    // silent until then. Sequential requests would get there too, but only
    // by downloading and decoding everything before the target.
    if (mPendingSeekByteOffset == 0 &&
        mDurationProbeState == DurationProbeState::BuildingSeekTable) {
      mDurationProbeState = DurationProbeState::TailRequested;
      mSeekTableBuildChunks = 0;
    }
    if (mPendingSeekByteOffset == 0 &&
        mDurationProbeState == DurationProbeState::TailRequested &&
        mNextTailOffset.load() < mDurationProbeTailRangeEnd.load()) {
      aOffset = mNextTailOffset.load();
      mWaitingForData.store(true);
      SOLOUD_DEBUG_LOG(
          "[PullBuffer] requestMoreDataIfNeeded tail for pending seek "
          "offset=%llu\n",
          static_cast<unsigned long long>(aOffset));
      return true;
    }
    aOffset = mSequentialReadOffset;
    mWaitingForData.store(true);
    SOLOUD_DEBUG_LOG(
        "[PullBuffer] requestMoreDataIfNeeded pending seek offset=%llu\n",
        static_cast<unsigned long long>(aOffset));
    return true;
  }

  // While building the Ogg seek table, request a few sequential chunks before
  // switching to the tail probe so short seeks are covered early on.
  if (mDurationProbeState == DurationProbeState::BuildingSeekTable) {
    const bool seekTableReady =
        mStreamDecoder && mStreamDecoder->canSeekToTime(1.0);
    const bool decoderBlocked =
        mDecodedBacklogSize.load(std::memory_order_relaxed) > 0;
    if (seekTableReady || mSeekTableBuildChunks >= kMaxSeekTableBuildChunks ||
        decoderBlocked) {
      mDurationProbeState = DurationProbeState::TailRequested;
      mSeekTableBuildChunks = 0;
      return nextDataRequestLocked(aOffset);
    }
    mWaitingForData.store(true);
    aOffset = mSequentialReadOffset;
    SOLOUD_DEBUG_LOG(
        "[PullBuffer] requestMoreDataIfNeeded build seek table offset=%llu\n",
        static_cast<unsigned long long>(aOffset));
    return true;
  }

  // If the available data is below the ahead threshold, request more.
  // Include the backlog so decoded-but-not-yet-buffered samples count toward
  // the target and we do not get stuck when the circular buffer is tiny.
  const size_t availablePlusBacklog =
      mCircularBuffer.available() +
      mDecodedBacklogSize.load(std::memory_order_relaxed);
  const size_t capacity = mCircularBuffer.capacity();
  if (capacity == 0) return false;
  const double fraction = std::clamp(mBufferTriggerPosition, 0.0, 1.0);
  const size_t aheadThresholdSamples =
      static_cast<size_t>((1.0 - fraction) * capacity);

  // While probing the Ogg tail for the duration, keep playback fed: only when
  // the decoded buffer is comfortably ahead do we spend a request on the
  // tail, otherwise we fall through to the normal sequential request.
  if (mDurationProbeState == DurationProbeState::TailRequested &&
      availablePlusBacklog > aheadThresholdSamples) {
    if (mNextTailOffset.load() >= mDurationProbeTailRangeEnd.load()) {
      return false;
    }
    mWaitingForData.store(true);
    aOffset = mNextTailOffset.load();
    SOLOUD_DEBUG_LOG(
        "[PullBuffer] requestMoreDataIfNeeded tail offset=%llu\n",
        static_cast<unsigned long long>(aOffset));
    return true;
  }

  if (availablePlusBacklog > aheadThresholdSamples) {
    return false;
  }

  mWaitingForData.store(true);
  aOffset = mSequentialReadOffset;
  SOLOUD_DEBUG_LOG(
      "[PullBuffer] requestMoreDataIfNeeded offset=%llu "
      "availablePlusBacklog=%zu capacity=%zu\n",
      static_cast<unsigned long long>(aOffset), availablePlusBacklog, capacity);
  return true;
}

void PullBufferStream::pin() {
  std::lock_guard<std::mutex> lock(mPinMutex);
  ++mPins;
}

void PullBufferStream::unpin() {
  std::lock_guard<std::mutex> lock(mPinMutex);
  if (--mPins == 0) mUnpinned.notify_all();
}

void PullBufferStream::waitUntilUnpinned() {
  std::unique_lock<std::mutex> lock(mPinMutex);
  mUnpinned.wait(lock, [this] { return mPins == 0; });
}

void PullBufferStream::checkBuffering() {
  SOLOUD_TEST_BARRIER(pullBufferingCheckEntered);
  // The sound's handle list is read and the voice paused under sounds_mutex,
  // which a play() and a voice's end hold while they update the list, taken
  // before the audio mutex as everywhere. A delivery runs this pinned and
  // without it (see pin()); once the sound is disposed its voices are gone.
  std::lock_guard<std::recursive_mutex> soundsLock(mThePlayer->sounds_mutex);
  if (!isValid()) return;
  if (mParent == nullptr || mParent->handle.empty()) return;

  // The figures the decision needs, read under the decode mutex; the Player
  // calls below run without it (see its declaration).
  float baseSamplerate = 0.0f;
  unsigned int channels = 0;
  size_t availableSamples = 0;
  size_t backlogSamples = 0;
  size_t capacitySamples = 0;
  double triggerPosition = 0.0;
  {
    std::lock_guard<std::mutex> lock(mDecodeMutex);
    mSeekCompletedSinceCheck.store(false);
    baseSamplerate = mBaseSamplerate;
    channels = mPCMformat.channels;
    availableSamples = mCircularBuffer.available();
    backlogSamples = mDecodedBacklog.size();
    capacitySamples = mCircularBuffer.capacity();
    triggerPosition = mBufferTriggerPosition;
  }
  if (baseSamplerate == 0.0f || channels == 0) return;

  const size_t availablePlusBacklog = availableSamples + backlogSamples;
  const double availableTime =
      static_cast<double>(availablePlusBacklog) /
      (static_cast<double>(baseSamplerate) * static_cast<double>(channels));

  // Pause when the decoded audio is nearly exhausted; resume once we have a
  // comfortable amount ahead again. The backlog is counted as available so
  // tiny decoded buffers do not keep the stream paused indefinitely.
  // The thresholds are capped relative to the circular buffer capacity so
  // very small buffers can still reach the resume threshold and start playing.
  const double bufferCapacityTime =
      static_cast<double>(capacitySamples) /
      (static_cast<double>(baseSamplerate) * static_cast<double>(channels));
  const double kBufferingResumeTime = std::min(0.5, bufferCapacityTime * 0.8);
  const double kBufferingPauseTime = std::min(0.05, bufferCapacityTime * 0.1);
  // The pause cuts a sound that is playing and the resume starts it at full
  // level, both heard as a click: the voice fades out before the first, over
  // no more than the audio it still has, and in after the second.
  const double kBufferingFadeTime = 0.01;
  // The stream stops asking for data once this much is buffered (see
  // nextDataRequestLocked()), and with a small buffer or a high trigger
  // position that can be less than the resume time: waiting for that would
  // never end. Nor does it once the data has ended: what is left plays.
  const size_t aheadThresholdSamples = static_cast<size_t>(
      (1.0 - std::clamp(triggerPosition, 0.0, 1.0)) * capacitySamples);
  const bool canResume = availableTime >= kBufferingResumeTime ||
                         availablePlusBacklog > aheadThresholdSamples ||
                         (mDataIsEnded.load() && !mDecoderOwes.load());

  SoLoud::handle handle = mParent->handle[0].handle;
  const SoLoud::time pauseDueAt = mParent->handle[0].pauseDueAt;
  // Under the audio mutex, not the state getPause() returns, which is from
  // before the mix block under way: in that block the mixer may have found
  // the buffer empty and be about to pause the voice to wait for data
  // (pauseForBuffering()). Read as playing, the voice would be neither
  // paused nor resumed here; paused by the mixer after this check, with the
  // buffer this delivery filled, it would ask for no more data and wait for
  // ever. Read once the block has ended, the pause is seen and resumed.
  const bool isPaused = mThePlayer->getPauseLocked(handle);
  // A pause set with schedulePause() can come due as the voice pauses to wait
  // for data, and then it holds the voice.
  const bool pauseIsDue = pauseDueAt != MAX_DOUBLE &&
                          pauseDueAt <= mThePlayer->getStreamTime(handle);
  // Releasing the audio mutex can dispatch the voice's end on this thread,
  // and the removeHandle() of that takes it out of mParent->handle (see
  // BufferStream::checkBufferingHoldingSoundsLock()). An ended voice needs
  // nothing more.
  if (mParent->handle.empty() || mParent->handle[0].handle != handle) return;
  // Paused by the mixer for running out of data (see mPausedForBuffering).
  // Asked with the pause read: before, it would miss one made in the block
  // under way, and the voice would wait for ever.
  if (takeBufferingPause()) mParent->handle[0].isBufferingPaused = true;
  if (pauseIsDue) mParent->handle[0].isBufferingPaused = false;

  if (!mDataIsEnded.load() && availableTime < kBufferingPauseTime &&
      !isPaused &&
      // When the circular buffer is very small (e.g., 100 KB), decoded data may
      // be backlogged for a short time. Do not pause while we still have a
      // backlog that is being drained, otherwise playback never starts.
      backlogSamples == 0) {
    mThePlayer->setPause(handle, true, false,
                         std::min(kBufferingFadeTime, availableTime));
    // Reported once per wait: a voice the user unpaused while it waited is
    // still in the same one.
    if (!mIsBuffering.exchange(true))
      callOnBufferingCallback(true, handle, availableTime);
    requestMoreDataIfNeeded();
  } else if (canResume && isPaused && mParent->handle[0].isBufferingPaused) {
    mThePlayer->setPause(handle, false, false, kBufferingFadeTime);
    mIsBuffering.store(false);
    callOnBufferingCallback(false, handle, availableTime);
  } else if (canResume && mIsBuffering.exchange(false)) {
    // The user paused the voice while it waited, and it stays paused, or
    // unpaused it before the data came: the wait is over all the same.
    callOnBufferingCallback(false, handle, availableTime);
  }
}

void PullBufferStream::callOnBufferingCallback(bool isBuffering,
                                               unsigned int handle,
                                               double time) {
  // Gated, not merely null-checked: a bare load-then-call can invoke a
  // callable whose isolate has gone away between the two. The pass also
  // blocks a concurrent retirement from returning mid-invocation.
  const dart_callbacks::InvocationPass pass;
  if (!pass.isLive(mDartCallbackGeneration.load(std::memory_order_acquire)))
    return;
  auto callback = mOnBufferingCallback.load();
  if (callback == nullptr) return;
#ifdef __EMSCRIPTEN__
#ifdef MA_ENABLE_AUDIO_WORKLETS
  // These callbacks can fire from the audio thread; see the comment at
  // onBufferingMainThread. All arguments are passed by value.
  if (!emscripten_is_main_browser_thread()) {
    emscripten_audio_worklet_post_function_sig(
        EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)onBufferingMainThread, "iidii",
        (int)isBuffering, (int)handle, time, (int)mParent->soundHash,
        (int)getEngineGeneration());
    return;
  }
  onBufferingMainThread((int)isBuffering, (int)handle, time,
                        (int)mParent->soundHash, (int)getEngineGeneration());
#else
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        var functionName = "dartOnBufferingCallback_" + $3;
        if (typeof window[functionName] === "function") {
          var buffering = $0 == 1 ? true : false;
          window[functionName](buffering, $1, $2);
        }
      },
      isBuffering, handle, time, mParent->soundHash);
#endif
#else
  callback(isBuffering, handle, time);
#endif
}

void PullBufferStream::callOnMetadataCallback(AudioMetadata &metadata) {
  // Gated, not merely null-checked: a bare load-then-call can invoke a
  // callable whose isolate has gone away between the two. The pass also
  // blocks a concurrent retirement from returning mid-invocation.
  const dart_callbacks::InvocationPass pass;
  if (!pass.isLive(mDartCallbackGeneration.load(std::memory_order_acquire)))
    return;
  auto callback = mOnMetadataCallback.load();
  if (callback == nullptr) return;

  AudioMetadataFFI ffi = convertMetadataToFFI(metadata);
#ifdef __EMSCRIPTEN__
#ifdef MA_ENABLE_AUDIO_WORKLETS
  if (!emscripten_is_main_browser_thread()) {
    // No heap allocation on the audio thread (see gMetadataSlot).
    gMetadataSlot = ffi;
    emscripten_audio_worklet_post_function_sig(
        EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)onMetadataMainThread, "iii",
        (int)(uintptr_t)&gMetadataSlot, (int)mParent->soundHash,
        (int)getEngineGeneration());
    return;
  }
  onMetadataMainThread((int)(uintptr_t)&ffi, (int)mParent->soundHash,
                       (int)getEngineGeneration());
#else
  // Single-threaded build: the audio callback runs on the main browser
  // thread, so MAIN_THREAD_ASYNC_EM_ASM executes synchronously. Keep the
  // heap-allocated struct for symmetry with the async delivery.
  auto *ffiPtr = static_cast<AudioMetadataFFI *>(malloc(sizeof(ffi)));
  if (ffiPtr == nullptr) return;
  *ffiPtr = ffi;
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        var functionName = "dartOnMetadataCallback_" + $1;
        if (typeof window[functionName] === "function") {
          window[functionName]($0);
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
  callback(ffiPtr);
#endif
}

void PullBufferStream::callOnMoreDataIsNeededCallback(uint64_t offset) {
  // Gated, not merely null-checked: a bare load-then-call can invoke a
  // callable whose isolate has gone away between the two. The pass also
  // blocks a concurrent retirement from returning mid-invocation.
  const dart_callbacks::InvocationPass pass;
  if (!pass.isLive(mDartCallbackGeneration.load(std::memory_order_acquire)))
    return;
  auto callback = mOnMoreDataIsNeededCallback.load();
  if (callback == nullptr) return;

#ifdef __EMSCRIPTEN__
#ifdef MA_ENABLE_AUDIO_WORKLETS
  if (!emscripten_is_main_browser_thread()) {
    emscripten_audio_worklet_post_function_sig(
        EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)onMoreDataIsNeededMainThread,
        "dii", static_cast<double>(offset), (int)mParent->soundHash,
        (int)getEngineGeneration());
    return;
  }
  onMoreDataIsNeededMainThread(static_cast<double>(offset),
                               (int)mParent->soundHash,
                               (int)getEngineGeneration());
#else
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        var functionName = "dartOnMoreDataIsNeededCallback_" + $1;
        if (typeof window[functionName] === "function") {
          // Pass the offset as a JS Number. On the web Dart `int` is a
          // double-precision float, so large offsets may lose precision, but
          // this avoids BigInt conversion errors from EM_ASM with uint64_t.
          window[functionName]($0);
        }
      },
      static_cast<double>(offset), mParent->soundHash);
#endif
#else
  callback(offset);
#endif
}

void PullBufferStream::callOnAudioDurationCallback(double duration) {
  // Gated, not merely null-checked: a bare load-then-call can invoke a
  // callable whose isolate has gone away between the two. The pass also
  // blocks a concurrent retirement from returning mid-invocation.
  const dart_callbacks::InvocationPass pass;
  if (!pass.isLive(mDartCallbackGeneration.load(std::memory_order_acquire)))
    return;
  auto callback = mOnAudioDurationCallback.load();
  if (callback == nullptr) return;

#ifdef __EMSCRIPTEN__
#ifdef MA_ENABLE_AUDIO_WORKLETS
  if (!emscripten_is_main_browser_thread()) {
    emscripten_audio_worklet_post_function_sig(
        EMSCRIPTEN_AUDIO_MAIN_THREAD, (void *)onAudioDurationMainThread,
        "dii", duration, (int)mParent->soundHash,
        (int)getEngineGeneration());
    return;
  }
  onAudioDurationMainThread(duration, (int)mParent->soundHash,
                            (int)getEngineGeneration());
#else
  MAIN_THREAD_ASYNC_EM_ASM(
      {
        var functionName = "dartOnAudioDurationCallback_" + $1;
        if (typeof window[functionName] === "function") {
          window[functionName]($0);
        }
      },
      duration, mParent->soundHash);
#endif
#else
  callback(duration);
#endif
}

void PullBufferStream::clearDartCallbacks() {
  mDartCallbackGeneration.store(dart_callbacks::kNoGeneration,
                                std::memory_order_release);
  mOnBufferingCallback.store(nullptr);
  mOnMetadataCallback.store(nullptr);
  mOnMoreDataIsNeededCallback.store(nullptr);
  mOnAudioDurationCallback.store(nullptr);
}

AudioSourceInstance *PullBufferStream::createInstance() {
  auto *instance = new PullBufferStreamInstance(this);
  // Asked for now, as the first data is when the stream is set up, so that a
  // voice that starts paused finds it ready.
  if (instance->mStartedOver) requestMoreDataIfNeeded();
  return instance;
}

SoLoud::time PullBufferStream::getLength() const {
  std::lock_guard<std::mutex> lock(mDecodeMutex);
  return getLengthLocked();
}

SoLoud::time PullBufferStream::getLengthLocked() const {
  if (mPCMformat.dataType == BufferType::AUTO) {
    // Use the probed duration once known; otherwise the length is unknown.
    return mProbedDuration;
  }
  if (mPCMformat.sampleRate == 0 || mPCMformat.channels == 0) return 0.0;
  return static_cast<double>(mAudioSizeBytes) /
         (static_cast<double>(mPCMformat.sampleRate) *
          static_cast<double>(mPCMformat.bytesPerSample) *
          static_cast<double>(mPCMformat.channels));
}

SoLoud::time PullBufferStream::getBufferedLength() const {
  std::lock_guard<std::mutex> lock(mDecodeMutex);
  const size_t availableSamples = mCircularBuffer.available();
  if (mBaseSamplerate == 0.0f || mPCMformat.channels == 0) return 0.0;
  return static_cast<double>(availableSamples) /
         (static_cast<double>(mBaseSamplerate) *
          static_cast<double>(mPCMformat.channels));
}

uint64_t PullBufferStream::timeToEncodedByteOffsetLocked(double seconds) {
  if (seconds <= 0.0) return 0;
  if (mPCMformat.dataType == BufferType::AUTO) {
    if (mStreamDecoder) {
      const uint64_t decoderOffset = mStreamDecoder->timeToByteOffset(seconds);
      if (decoderOffset != 0 && mStreamDecoder->canSeekToTime(seconds)) {
        return decoderOffset;
      }
      // A decoder reading the stream from its start that has not seen the
      // header yet, as after a rewind (the voice seeked to the start, or
      // looped) whose data is still on its way: it could not decode data
      // from an estimated offset, without the header, and a WAV's estimate
      // would not even fall on a frame. The seek waits for the header, which
      // the data from offset 0 brings, and resolves then (applyPendingSeek()).
      if (mSequentialReadOffset == 0 &&
          mStreamDecoder->getWrapperType() == DetectedType::BUFFER_UNKNOWN) {
        return 0;
      }
      // The decoder's seek table doesn't cover the target yet. If the total
      // duration is known, estimate the encoded byte offset proportionally.
      // This lets out-of-buffer seeks resolve quickly for formats like Ogg
      // without waiting for the full seek table to be built.
      if (mProbedDuration > 0.0 && mAudioSizeBytes > 0) {
        const double from =
            std::max(0.0, seconds - mStreamDecoder->seekPreRoll());
        const double ratio = from / mProbedDuration;
        // Never 0, which means unknown.
        const uint64_t estimated = std::max<uint64_t>(
            1, static_cast<uint64_t>(ratio *
                                     static_cast<double>(mAudioSizeBytes)));
        return std::min(estimated, mAudioSizeBytes - 1);
      }
    }
    return 0;
  }
  // The offset of the frame that starts at or before [seconds]: raw PCM is
  // framed from the first byte it receives.
  const uint64_t frame = static_cast<uint64_t>(
      std::floor(seconds * static_cast<double>(mPCMformat.sampleRate)));
  return frame * mPCMformat.channels * mPCMformat.bytesPerSample;
}

AudioMetadataFFI
PullBufferStream::convertMetadataToFFI(const AudioMetadata &metadata) const {
  AudioMetadataFFI ffi = {};
  switch (metadata.type) {
  case BUFFER_OGG_OPUS:
    ffi.detectedType = DetectedTypeFFI::OGG_OPUS;
    break;
  case BUFFER_OGG_VORBIS:
    ffi.detectedType = DetectedTypeFFI::OGG_VORBIS;
    break;
  case BUFFER_OGG_FLAC:
  case BUFFER_FLAC:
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

  copyMetadataString(ffi.oggMetadata.vendor, metadata.oggMetadata.vendor);
  ffi.oggMetadata.commentsCount =
      static_cast<int>(std::min(metadata.oggMetadata.comments.size(),
                                static_cast<size_t>(MAX_COMMENTS)));

  int i = 0;
  for (const auto &comment : metadata.oggMetadata.comments) {
    if (i >= MAX_COMMENTS) break;
    copyMetadataString(ffi.oggMetadata.comments[i].key, comment.first);
    copyMetadataString(ffi.oggMetadata.comments[i].value, comment.second);
    ++i;
  }

  ffi.oggMetadata.vorbisInfo = {
      metadata.oggMetadata.vorbisInfo.version,
      metadata.oggMetadata.vorbisInfo.channels,
      metadata.oggMetadata.vorbisInfo.rate,
      metadata.oggMetadata.vorbisInfo.bitrate_upper,
      metadata.oggMetadata.vorbisInfo.bitrate_nominal,
      metadata.oggMetadata.vorbisInfo.bitrate_lower,
      metadata.oggMetadata.vorbisInfo.bitrate_window};
  ffi.oggMetadata.opusInfo = {
      metadata.oggMetadata.opusInfo.version,
      metadata.oggMetadata.opusInfo.channels,
      metadata.oggMetadata.opusInfo.pre_skip,
      metadata.oggMetadata.opusInfo.input_sample_rate,
      metadata.oggMetadata.opusInfo.output_gain,
      metadata.oggMetadata.opusInfo.mapping_family,
      metadata.oggMetadata.opusInfo.stream_count,
      metadata.oggMetadata.opusInfo.coupled_count,
      {0},
      static_cast<int>(metadata.oggMetadata.opusInfo.channel_mapping.size())};
  for (size_t j = 0;
       j < metadata.oggMetadata.opusInfo.channel_mapping.size() &&
       j < MAX_CHANNEL_MAPPING;
       ++j) {
    ffi.oggMetadata.opusInfo.channel_mapping[j] =
        metadata.oggMetadata.opusInfo.channel_mapping[j];
  }
  ffi.oggMetadata.flacInfo = {
      metadata.oggMetadata.flacInfo.min_blocksize,
      metadata.oggMetadata.flacInfo.max_blocksize,
      metadata.oggMetadata.flacInfo.min_framesize,
      metadata.oggMetadata.flacInfo.max_framesize,
      metadata.oggMetadata.flacInfo.sample_rate,
      metadata.oggMetadata.flacInfo.channels,
      metadata.oggMetadata.flacInfo.bits_per_sample,
      metadata.oggMetadata.flacInfo.total_samples};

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
  std::strncpy(ffi.aacMetadata.profile, metadata.aacMetadata.profile.c_str(),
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
  std::strncpy(ffi.m4aMetadata.codec, metadata.m4aMetadata.codec.c_str(),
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

} // namespace SoLoud
