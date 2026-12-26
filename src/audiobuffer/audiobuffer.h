#pragma once

#ifndef _AUDIOBUFFER_H
#define _AUDIOBUFFER_H

#include "../active_sound.h"
#include "../enums.h"
#include "../player.h"
#include "../soloud/include/soloud.h"
#include "../soloud/include/soloud_repeat.h"
#include "../dart_callback_gate.h"
#include "buffer.h"
#include <atomic>
#include <chrono>
#include <functional>
#include <thread>
#include <stdio.h>
#if !defined(NO_XIPH_LIBS)
#include "opus_stream_decoder.h"
#endif
#include "metadata_ffi.h"
#include "mp3_stream_decoder.h"
#include "stream_decoder.h"
#include "wav_stream_decoder.h"

class Player;

namespace SoLoud {
class BufferStream;

class BufferStreamInstance : public AudioSourceInstance {
  BufferStream *mParent;
  unsigned int mOffset;

public:
  BufferStreamInstance(BufferStream *aParent);
  virtual unsigned int getAudio(float *aBuffer, unsigned int aSamplesToRead,
                                unsigned int aBufferSize);
  virtual result seek(double aSeconds, float *mScratch,
                      unsigned int mScratchSize);
  virtual result rewind();
  virtual bool hasEnded();
  virtual ~BufferStreamInstance();
  // A stream of BufferType::AUTO takes its format from the decoded data,
  // again after every reset.
  virtual bool takesFormatFromData();
  // The format the first decode found, which getAudio() takes.
  virtual bool dataFormat(float &aSamplerate, unsigned int &aChannels);
  // ###### flutter_soloud local patch (retroactive re-mix) ######
  // PRESERVED streams keep the whole decoded buffer, so the consumption state
  // is exactly mOffset and the voice can be re-mixed. RELEASED streams discard
  // consumed data and return nullptr (going-forward only, plan §7).
  virtual SoLoud::SourceStateSnapshot *captureSourceState();
  virtual void restoreSourceState(SoLoud::SourceStateSnapshot *aState);
  virtual bool captureSourceStateInto(SoLoud::SourceStateSnapshot *aState);
  // ###### flutter_soloud local patch (repeating voice) ######
  // A PRESERVED stream that has all its data keeps the whole decoded sound,
  // which can be read from several places at once: one voice plays every
  // pass of a repetition (see AudioSourceInstance::setRepeat).
  virtual result setRepeat(SoLoud::time aEvery);
  virtual result stopRepeat();
  // ###### flutter_soloud local patch (reverse) ######
  // A PRESERVED stream keeps the whole decoded sound, which can be read
  // backwards too.
  virtual bool canReverse();
  virtual uint64_t sourceFrames();
  // ###### flutter_soloud local patch (scratch) ######
  virtual unsigned int readFrames(uint64_t aFirst, float *aBuffer,
                                  unsigned int aCount, unsigned int aStride);
  bool samplerateAlreadySet;
  /// Set by the mixer when it pauses this voice for running out of data, and
  /// taken by the next buffering check (BufferStream::takeBufferingPause()).
  std::atomic<bool> mPausedForBuffering{false};
  /// The parent's mFormatGeneration when this voice adopted its format.
  uint64_t mFormatGeneration{0};

private:
  void adoptFormat();
  // ###### flutter_soloud local patch (reverse) ######
  unsigned int getReversedAudio(float *aBuffer, unsigned int aSamplesToRead,
                                unsigned int aBufferSize);
  // ###### flutter_soloud local patch (repeating voice) ######
  SoLoud::RepeatTimeline mRepeat;
  /// The frames of the sound, which every pass lasts: those there when the
  /// repetition started, and those decoded since while mRepeatDecoding.
  unsigned long long mRepeatLength{0};
  /// The repetition started before the last data was all decoded
  /// (BufferStream::mDecodePending), and it was not yet when the mixer last
  /// read the sound.
  bool mRepeatDecoding{false};
  unsigned int getRepeatedAudio(float *aBuffer, unsigned int aSamplesToRead,
                                unsigned int aBufferSize);

  /// This voice's handle, from SoLoud's voice table: 0 if it is not there.
  /// SoLoud's audio mutex is held (the mixer's, in getAudio()).
  SoLoud::handle findOwnHandleLocked() const;
};

class BufferStream : public AudioSource {
public:
  // The flutter_soloud main [player] instance
  Player *mThePlayer;
  // Used to access the AudioSource this stream belongs to
  ActiveSound *mParent;
  std::atomic<dartOnBufferingCallback_t> mOnBufferingCallback{nullptr};
  std::atomic<dartOnMetadataCallback_t> mOnMetadataCallback{nullptr};
  /// The Dart callback generation the two callables above were registered at.
  /// Checked on every invocation so a retirement makes them inert without
  /// having to reach into this object. See `src/dart_callback_gate.h`.
  std::atomic<uint64_t> mDartCallbackGeneration{dart_callbacks::kNoGeneration};
  unsigned int autoTypeChannels;
  float autoTypeSamplerate;
  /// Advanced by a reset, under the audio mutex and the buffer mutex. A voice
  /// compares the generation it adopted its format at under the buffer mutex
  /// before it relies on that format.
  uint64_t mFormatGeneration{0};
  unsigned int mMaxBufferSize;
  // Serialize access to the incoming bytes and decoder independently of
  // the sound list. Only producers take this lock, before sounds_mutex.
  std::recursive_mutex mDeliveryMutex;
  // The counters and the end flag are updated by a delivery,
  // by the background decode thread and, for a RELEASED
  // stream, by the mixer, and read by all of them: atomic.
  std::atomic<int64_t> mSampleCount{0};
  std::atomic<uint64_t> mBytesConsumed{0};
  SoLoud::time mBufferingTimeNeeds;
  PCMformat mPCMformat;
  Buffer mBuffer;
  uint64_t mBytesReceived;
  std::atomic<uint64_t> mUncompressedBytesReceived{0};
  std::atomic<bool> dataIsEnded{false};
  // End of input can precede the decoder's last block of output.
  std::atomic<bool> mDecodePending{false};
  std::atomic<bool> mIsBuffering{true};
  int mIcyMetaInt;
  
  // Flag to indicate the BufferStream is being destroyed
  std::atomic<bool> mIsDestroyed{false};

#ifndef __EMSCRIPTEN__
  std::thread mBackgroundDecodeThread;
  std::atomic<bool> mStopBackgroundDecode{false};
#endif
  void stopBackgroundDecode();

  std::unique_ptr<StreamDecoder> streamDecoder;

  BufferStream();
  virtual ~BufferStream();
  PlayerErrors
  setBufferStream(Player *aPlayer, ActiveSound *aParent,
                  unsigned int maxBufferSize = 1024 * 1024 * 100, // 100 Mbytes
                  BufferingType bufferingType = BufferingType::PRESERVED,
                  time bufferingTimeNeeds = 2.0f, // 2 seconds of data to wait
                  PCMformat pcmFormat = {44100, 2, 2, PCM_S16LE},
                  dartOnBufferingCallback_t onBufferingCallback = nullptr,
                  dartOnMetadataCallback_t onMetadataCallback = nullptr);
  void resetBuffer();
  void setDataIsEnded();
#ifdef __EMSCRIPTEN__
  /// Takes the audio of a decoder that gives it later
  /// (IDecoderWrapper::decodesLater()), when it says there is some, or that
  /// all of it has come. Main thread.
  void takeDecoderOutput();
#endif
  void setBufferIcyMetaInt(int icyMetaInt);
  PlayerErrors addData(const void *aData, unsigned int numSamples,
                       bool forceAdd = false);
  /// Pause the voices that ran out of data and unpause the ones that have
  /// enough again. It reads and updates the sound's handle list, which a
  /// play() appends to and a voice's end removes from under
  /// Player::sounds_mutex, so it takes that mutex (before
  /// check_buffer_mutex, as a delivery holds them).
  void checkBuffering(unsigned int afterAddingBytesCount);
  /// checkBufferingAndCount() for the background decode thread (see
  /// withSoundsLockFromDecodeThread()). Returns false, having checked and
  /// counted nothing, when the thread is being stopped.
  bool checkBufferingAndCountFromDecodeThread(size_t bytesWritten);
  /// Whether the mixer paused voice [aHandle] for running out of data since
  /// this was last asked, clearing the mark. Each buffering check asks: the
  /// voice waits for data, but the mixer leaves the sound's handle list, and
  /// its ActiveHandle::isBufferingPaused, alone.
  /// A pause or an unpause by the user asks too, and discards the mark, since
  /// it decides over a buffering pause made before it. Takes SoLoud's audio
  /// mutex.
  bool takeBufferingPause(SoLoud::handle aHandle);
  void callOnMetadataCallback(AudioMetadata &metadata);
  void callOnBufferingCallback(bool isBuffering, unsigned int handle,
                               double time);
  void clearDartCallbacks();
  BufferingType getBufferingType();
  virtual AudioSourceInstance *createInstance();
  // ###### flutter_soloud local patch (repeating voice) ######
  virtual result checkRepeat(SoLoud::time aEvery, float aSpeed);
  // ###### flutter_soloud local patch (reverse) ######
  virtual result checkReverse();
  /// The sample rate, the channels and the frames a repetition reads this
  /// stream with. Returns false when the stream cannot repeat: only a
  /// PRESERVED stream that was given all its data holds a whole sound.
  bool repeatFormat(float &aSamplerate, unsigned int &aChannels,
                    unsigned long long &aFrames);
  
  // Check if the BufferStream is still valid (not being destroyed)
  bool isValid() const { return !mIsDestroyed.load(); }
  
  // Mark the stream as being destroyed - call before destruction
  void markForDestruction() { mIsDestroyed.store(true); }
  SoLoud::time getLength();
  SoLoud::time getStreamTimeConsumed();
  AudioMetadataFFI convertMetadataToFFI(const AudioMetadata &metadata);

  std::vector<unsigned char> buffer;

private:
  /// The body of checkBuffering(), run with sounds_mutex held.
  void checkBufferingHoldingSoundsLock(unsigned int afterAddingBytesCount);
  /// Checks the buffering with [bytesWritten] added to the buffer, then
  /// counts them in the stream's length (getLength()), in one hold of
  /// sounds_mutex: a play() checks its new voice under that mutex, and
  /// between the two would read the length without them, pause the voice
  /// to buffer, and leave it to a later delivery to wake.
  void checkBufferingAndCount(size_t bytesWritten);
  /// Counts [bytesWritten] in the stream's length.
  void countAdded(size_t bytesWritten);
  /// Runs [work] with sounds_mutex held, or as it is with no Player.
  void withSoundsLock(const std::function<void()> &work);
  /// withSoundsLock() for the background decode thread, which a reset or a
  /// disposal stops and joins while holding sounds_mutex: it only tries the
  /// mutex, and gives up once the thread is being stopped. Returns false,
  /// having run nothing, when it is.
  bool withSoundsLockFromDecodeThread(const std::function<void()> &work);
  /// Takes the format of the first audio decoded, before it is added, with
  /// sounds_mutex held.
  void takeFormatHoldingSoundsLock(int aSamplerate, int aChannels);
#ifdef __EMSCRIPTEN__
  /// Takes what the decoder has left after the end of the data, and clears
  /// mDecodePending once that is all.
  void drainDecoder();
  /// What drainDecoder() has taken and a full released buffer has no room
  /// for yet.
  std::vector<float> mNotAdded;
  /// Set when takeDecoderOutput() finds the buffer full, with no caller to
  /// tell: the next addData() returns pcmBufferFull, once.
  bool mFullUnreported = false;
#endif
};
}; // namespace SoLoud

#endif // _AUDIOBUFFER_H
