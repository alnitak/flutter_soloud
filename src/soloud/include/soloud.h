/*
SoLoud audio engine
Copyright (c) 2013-2020 Jari Komppa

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

#ifndef SOLOUD_H
#define SOLOUD_H

#include <atomic>
#include <stdlib.h> // rand
#include <math.h> // sin
#include <atomic> // std::atomic
#include <mutex>

#ifdef SOLOUD_NO_ASSERTS
#define SOLOUD_ASSERT(x)
#else
#ifdef _MSC_VER
#include <stdio.h> // for sprintf in asserts
#ifndef VC_EXTRALEAN
#define VC_EXTRALEAN
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h> // only needed for OutputDebugStringA, should be solved somehow.
#define SOLOUD_ASSERT(x) if (!(x)) { char temp[200]; sprintf(temp, "%s(%d): assert(%s) failed.\n", __FILE__, __LINE__, #x); OutputDebugStringA(temp); __debugbreak(); }
#else
#include <assert.h> // assert
#define SOLOUD_ASSERT(x) assert(x)
#endif
#endif

#ifdef WITH_SDL
#undef WITH_SDL2
#undef WITH_SDL1
#define WITH_SDL1
#define WITH_SDL2
#endif

#ifdef WITH_SDL_STATIC
#undef WITH_SDL1_STATIC
#define WITH_SDL1_STATIC
#endif

#ifndef M_PI
#define M_PI 3.14159265359
#endif

#if defined(_WIN32)||defined(_WIN64)
#define WINDOWS_VERSION
#endif

#if !defined(DISABLE_SIMD)
#if defined(__ARM_NEON) || defined(__ARM_NEON__) || defined(__aarch64__) || defined(_M_ARM64) || defined(_M_ARM64EC)
#define SOLOUD_NEON_INTRINSICS
#elif defined(__x86_64__) || defined( _M_X64 ) || defined( __i386 ) || defined( _M_IX86 )
#define SOLOUD_SSE_INTRINSICS
#elif defined(__wasm_simd128__)
#define SOLOUD_WASM_SIMD_INTRINSICS
#endif
#endif

#define SOLOUD_VERSION 202002

/////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////
// Configuration defines

// Maximum number of filters per stream
#define FILTERS_PER_STREAM 8

// Number of samples to process on one go
#define SAMPLE_GRANULARITY 512

// Maximum number of concurrent voices (hard limit is 4095)
#define VOICE_COUNT 1024

// 1)mono, 2)stereo 4)quad 6)5.1 8)7.1
#define MAX_CHANNELS 8

// Default resampler for both main and bus mixers
#define SOLOUD_DEFAULT_RESAMPLER SoLoud::Soloud::RESAMPLER_LINEAR

//
/////////////////////////////////////////////////////////////////////
/////////////////////////////////////////////////////////////////////

// Typedefs have to be made before the includes, as the
// includes depend on them.
namespace SoLoud
{
	class Soloud;
	typedef void (*mutexCallFunction)(void *aMutexPtr);
	typedef void (*soloudCallFunction)(Soloud *aSoloud);
	typedef unsigned int result;
	typedef result (*soloudResultFunction)(Soloud *aSoloud);
	// ###### flutter_soloud local patch (clocked play at a start) ######
	typedef unsigned int (*soloudFramesFunction)(Soloud *aSoloud);
	typedef unsigned int handle;
	typedef double time;

	// ###### flutter_soloud local patch (birth stretch) ######
	// Asks a play for a voice born with its pitch kept: its time stretch is
	// on from its first sample, as if setPreservePitch(handle, true, mMode)
	// had run before it. The play sets mResult: SO_NO_ERROR, NOT_IMPLEMENTED
	// when the voice cannot keep its pitch (it plays, and its speed changes
	// its pitch), OUT_OF_MEMORY or INVALID_PARAMETER when it makes no voice
	// because of the request. A source that takes its format from its data
	// counts the one its data has; without data yet, it keeps its pitch
	// once its data has a format the stretch supports (SO_NO_ERROR). A play
	// of a bus that is not playing leaves it as it is.
	struct PreservePitchRequest
	{
		// TimeStretch::SPEECH or TimeStretch::MUSIC.
		unsigned int mMode;
		result mResult;
	};
};

namespace SoLoud
{
	// Class that handles aligned allocations to support vectorized operations
	class AlignedFloatBuffer
	{
	public:
		float *mData; // aligned pointer
		unsigned char *mBasePtr; // raw allocated pointer (for delete)
		int mFloats; // size of buffer (w/out padding)

		// ctor
		AlignedFloatBuffer();
		// Allocate and align buffer
		result init(unsigned int aFloats);
		// Clear data to zero.
		void clear();
		// dtor
		~AlignedFloatBuffer();
	};

	// Lightweight class that handles small aligned buffer to support vectorized operations
	class TinyAlignedFloatBuffer
	{
	public:
		float *mData; // aligned pointer
		alignas(64) unsigned char mActualData[sizeof(float) * 16 + 64];

		// ctor
		TinyAlignedFloatBuffer();
	};
};

#include "soloud_filter.h"
#include "soloud_fader.h"
#include "soloud_audiosource.h"
#include "soloud_bus.h"
#include "soloud_queue.h"
#include "soloud_error.h"
#include "soloud_render_ring.h"
#include "soloud_checkpoint.h"

// ###### flutter_soloud local patch (published voice state) ######
// The mixer holds the audio mutex for a whole mix block, and a block runs
// every voice's getAudio(): file reads and decoding for streamed sources.
// getVolume(), getPan(), getPause(), getStreamPosition(),
// isValidVoiceHandle(), getFadeOutTimeLeft(), isVoiceGroup() and
// getEngineTime() took that mutex too, so a read made from the UI thread
// waited for the rest of the block. They read a copy of each voice slot
// instead (PublishedVoiceState), which every release of the audio mutex
// refreshes, and isVoiceGroup() takes a mutex of the voice groups' own. They
// return what the locked read would have returned when the mutex was last
// released:
// - a call that changes a voice publishes the change before it returns, so
//   a read after it is exact;
// - while the mixer mixes a block, a read returns the state from before that
//   block, as a locked read made just before the block would have;
// - with the render-ahead ring, the state is the mixer's, at the write head
//   of the ring, up to the ring's depth ahead of what is heard
//   (getPlayheadTime()), as the locked reads returned it.
// A source that changes its voice inside getAudio() and tells another thread
// about it before the block ends publishes the voice first
// (publishVoiceStateOf_internal()).
//
// Not on the web: there the engine runs on the browser's main thread, or
// mixes on an AudioWorklet with a recursive mutex that code running inside
// the mix re-enters (see soloud_thread.cpp), and a read made there must see
// the state being mixed. The reads keep taking the audio mutex there.
#if defined(__EMSCRIPTEN__)
#define SOLOUD_PUBLISHED_VOICE_STATE 0
#else
#define SOLOUD_PUBLISHED_VOICE_STATE 1
#endif

namespace SoLoud
{
	// ###### flutter_soloud local patch (published voice state) ######
	// One voice slot as it was when the audio mutex was last released.
	// Seqlock: written only with the audio mutex held (mSeq odd while it is
	// written), read without it. Every field is atomic, so a reader never
	// races on plain data, and the handle is read in the same window as the
	// rest: a handle whose voice ended, or whose slot holds another voice
	// now, reads as no voice, never as the other voice.
	struct PublishedVoiceState
	{
		std::atomic<unsigned int> mSeq;
		// Handle of the voice in the slot, 0 when it is empty.
		std::atomic<unsigned int> mHandle;
		// mSetVolume, mPan and mStreamPosition.
		std::atomic<float> mVolume;
		std::atomic<float> mPan;
		std::atomic<double> mPosition;
		// What getPause() answers: paused, or fading to a pause
		// (DECLICK_PAUSE, DECLICK_STARVED).
		std::atomic<unsigned int> mPaused;
		// What getFadeOutTimeLeft() answers for the voice alone, in seconds.
		std::atomic<double> mFadeOutTimeLeft;
	};

	// A consistent read of a PublishedVoiceState.
	struct PublishedVoiceValues
	{
		float mVolume;
		float mPan;
		double mPosition;
		bool mPaused;
		double mFadeOutTimeLeft;
	};

	// ###### flutter_soloud local patch (render-ahead worker) ######
	// Render worker thread state (soloud.cpp).
	struct RenderWorker;

	// ###### flutter_soloud local patch (scratch) ######
	struct DiscSound;

	// Soloud core class.
	class Soloud
	{
	public:
		// Back-end data; content is up to the back-end implementation.
		void * mBackendData;
		// Pointer for the audio thread mutex.
		void * mAudioThreadMutex;
		// Set only when the engine is fully initialized (end of init()) and
		// cleared at the start of deinit(). The audio callback checks it
		// before mixing: on the web, a stale AudioWorklet from a previous
		// engine session can still fire while the global miniaudio device is
		// being re-initialized, and mixing would touch half-initialized or
		// torn-down engine state (see soloud_miniaudio_audiomixer).
		// Atomic: written on the API thread, read by the audio threads.
		std::atomic<unsigned int> mEngineReady{0};
		// ###### flutter_soloud local patch (clocked play after a stop) ######
		// How many times the engine's clock has parted from the time: the
		// output device has stopped, or another one has taken its place, and
		// the clock stood still, while the one that the callers of the clocked
		// plays follow went on. The anchor between the two
		// (mClockedAnchorSample) does not outlive that.
		// Atomic: counted by the backend, on whatever thread sees it.
		std::atomic<unsigned int> mClockJumps{0};
		// Flag for when we're inside the mutex, used for debugging.
		bool mInsideAudioThreadMutex;
		// Called by SoLoud to shut down the back-end. If NULL, not called. Should be set by back-end.
		soloudCallFunction mBackendCleanupFunc;

		// Some backends like CoreAudio on iOS must be paused/resumed in some cases. On incoming call as instance.
		soloudResultFunction mBackendPauseFunc;
		soloudResultFunction mBackendResumeFunc;

		// ###### flutter_soloud local patch (clocked play at a start) ######
		// How many samples the output device is about to take at once, when it
		// starts, ahead of the time that they last. The clocked play that sets
		// the anchor leaves room for them. Called with the audio mutex held:
		// it must not wait. If NULL, none. Should be set by back-end.
		soloudFramesFunction mBackendFillFunc;
		// How many samples further than that the device has got, since the
		// anchor was set: it takes more than it did before. A clocked play
		// that finds its time past moves the anchor by as many, once.
		// Atomic: counted by the backend, while it asks for audio.
		std::atomic<int> mClockGain{0};

		// Set the callback to call when a voice is ended/stopped.
		//
		// stopVoice_internal() runs with the audio mutex held, so it must not
		// call out to the embedder directly. The callback reaches back into the
		// embedder's own bookkeeping (and its locks), which inverts the lock
		// order against callers that hold those locks across a SoLoud call and
		// deadlocks the engine; and a callback that crashes, stalls or blocks
		// (for example a Dart NativeCallable whose isolate has gone away) would
		// strand the audio mutex and wedge every later SoLoud call, including
		// deinit(). Ended voices are queued instead and dispatched by
		// unlockAudioMutex_internal() once the mutex is released.
		//
		// The second argument is the position the voice ended at, in seconds:
		// getStreamPosition() gives 0 for its handle by then.
		std::atomic<void (*)(unsigned int*, double)> _voiceEndedCallback{nullptr};
		void setVoiceEndedCallback(void (*voiceEndedCallback)(unsigned int*, double)) {
			_voiceEndedCallback.store(voiceEndedCallback,
				std::memory_order_release);
		}

		// Called after a mix cycle in which a voice stopped or became paused.
		// The callback runs after the audio mutex has been released.
		// ###### flutter_soloud local patch (non-blocking idle request) ######
		// It runs on the mixing thread, so it must not wait for a lock. It
		// returns false when it could not act without waiting; the mixer then
		// calls it again after its next mix (mVoiceInactiveCallbackRetry),
		// until it returns true or no callback is set.
		std::atomic<bool (*)()> _voiceInactiveCallback{nullptr};
		bool mVoiceInactiveCallbackPending = false;
		std::atomic<bool> mVoiceInactiveCallbackRetry{false};
		void setVoiceInactiveCallback(bool (*voiceInactiveCallback)()) {
			_voiceInactiveCallback.store(voiceInactiveCallback,
				std::memory_order_release);
		}
		// Call the voice-inactive callback if [aDue], or if an earlier call
		// could not act; remember to call it again if this one cannot. Audio
		// mutex not held.
		void reportVoiceInactive_internal(bool aDue);

		// ###### flutter_soloud local patch (position of an ended voice) ######
		// A voice that ended, and where (see endedPosition_internal()).
		struct EndedVoice
		{
			unsigned int mHandle;
			time mPosition;
		};
		// Voices that ended while the audio mutex was held, pending dispatch.
		// All three members are only touched with the audio mutex held.
		EndedVoice mEndedVoiceQueue[VOICE_COUNT];
		unsigned int mEndedVoiceCount = 0;
		// True while a thread is draining mEndedVoiceQueue. A callback that
		// stops another voice re-enters SoLoud and would otherwise start a
		// nested dispatch from inside the current one, delivering the newer
		// handle ahead of the rest of the batch and stacking another
		// VOICE_COUNT-sized snapshot per level. With the guard set, the nested
		// unlock just leaves its handle queued for the running drain loop.
		bool mDispatchingEndedVoices = false;

#ifdef __EMSCRIPTEN__
		// Voice instances whose deletion was deferred because
		// stopVoice_internal() ran on the AudioWorklet rendering thread (of
		// the multi-threaded build). Freeing there would take the heap lock,
		// and a contended lock on that thread lowers to a futex wait, which
		// Emscripten aborts on (futex waits are illegal on AudioWorklet
		// threads). Drained by unlockAudioMutex_internal() on the main
		// browser thread. Only touched with the audio mutex held.
		AudioSourceInstance* mPendingVoiceFree[VOICE_COUNT];
		unsigned int mPendingVoiceFreeCount = 0;
#endif

		// Set the callback to call when the device receive a state changed.
		//
		// Atomic like the other cross-thread callbacks: miniaudio dispatches
		// notifications from backend/platform threads while teardown clears
		// this from the calling thread, and the embedder's device scheduler
		// publishes its own events through it.
		//
		// The callback must not operate the device itself (start, stop,
		// pause, resume, change or deinit it); hand that to another thread.
		// On Android it can run on miniaudio's AAudio job thread, inside a
		// reroute, while a device operation on another thread holds the lock
		// those operations share and waits for that reroute to finish.
		// flutter_soloud's own callback only posts the event to Dart.
		std::atomic<void (*)(unsigned int)> _stateChangedCallback{nullptr};
		void setStateChangedCallback(void (*stateChangedCallback)(unsigned int)) {
			_stateChangedCallback.store(stateChangedCallback,
				std::memory_order_release);
		}

		// Snapshot once and dispatch. Centralized so no call site can
		// reintroduce a check-then-load: with two separate reads, a teardown
		// landing between them turns a non-null check into a null call.
		void notifyStateChanged(unsigned int aState) {
			auto stateChangedCallback =
				_stateChangedCallback.load(std::memory_order_acquire);
			if (stateChangedCallback != nullptr)
				stateChangedCallback(aState);
		}

		// Device-interruption callback used by the embedding lifecycle owner.
		// The context is published before the callback and cleared afterward so
		// notification threads never call through a non-null callback with a
		// partially registered context.
		std::atomic<void (*)(void *, bool)> _audioInterruptionCallback{nullptr};
		std::atomic<void *> _audioInterruptionContext{nullptr};
		void setAudioInterruptionCallback(
			void (*audioInterruptionCallback)(void *, bool), void *context) {
			if (audioInterruptionCallback == nullptr) {
				_audioInterruptionCallback.store(nullptr, std::memory_order_release);
				_audioInterruptionContext.store(nullptr, std::memory_order_release);
				return;
			}
			_audioInterruptionContext.store(context, std::memory_order_release);
			_audioInterruptionCallback.store(
				audioInterruptionCallback, std::memory_order_release);
		}

		// CTor
		Soloud();
		// DTor
		~Soloud();

		enum BACKENDS
		{
			AUTO = 0,
			SDL1,
			SDL2,
			PORTAUDIO,
			WINMM,
			XAUDIO2,
			WASAPI,
			ALSA,
			JACK,
			OSS,
			OPENAL,
			COREAUDIO,
			OPENSLES,
			VITA_HOMEBREW,
			MINIAUDIO,
			NOSOUND,
			NULLDRIVER,
			BACKEND_MAX,
		};

		enum FLAGS
		{
			// Use round-off clipper
			CLIP_ROUNDOFF = 1,
			ENABLE_VISUALIZATION = 2,
			LEFT_HANDED_3D = 4,
			NO_FPU_REGISTER_CHANGE = 8
		};

		enum WAVEFORM
		{
			WAVE_SQUARE = 0,
			WAVE_SAW,
			WAVE_SIN,
			WAVE_TRIANGLE,
			WAVE_BOUNCE,
			WAVE_JAWS,
			WAVE_HUMPS,
			WAVE_FSQUARE,
			WAVE_FSAW
		};

		enum RESAMPLER
		{
			RESAMPLER_POINT,
			RESAMPLER_LINEAR,
			RESAMPLER_CATMULLROM
		};

		// Initialize SoLoud. Must be called before SoLoud can be used.
		result init(unsigned int aFlags = Soloud::CLIP_ROUNDOFF, unsigned int aBackend = Soloud::AUTO, unsigned int aSamplerate = Soloud::AUTO, unsigned int aBufferSize = Soloud::AUTO, unsigned int aChannels = 2, void *pPlaybackInfos_id = nullptr);

		// Change output device.
		// Added by Marco Bavagnoli
		result miniaudio_changeDevice(void *pPlaybackInfos_id);
		result miniaudio_changeLinuxBackend(int aBackend);

		result pause();
		result resume();

		// Deinitialize SoLoud. Must be called before shutting down.
		void deinit();

		// Query SoLoud version number (should equal to SOLOUD_VERSION macro)
		unsigned int getVersion() const;

		// Translate error number to an asciiz string
		const char * getErrorString(result aErrorCode) const;

		// Returns current backend ID (BACKENDS enum)
		unsigned int getBackendId();
		// Returns current backend string. May be NULL.
		const char * getBackendString();
		// Returns current backend channel count (1 mono, 2 stereo, etc)
		unsigned int getBackendChannels();
		// Returns current backend sample rate
		unsigned int getBackendSamplerate();
		// Returns current backend buffer size
		unsigned int getBackendBufferSize();

		// Set speaker position in 3d space
		result setSpeakerPosition(unsigned int aChannel, float aX, float aY, float aZ);
		// Get speaker position in 3d space
		result getSpeakerPosition(unsigned int aChannel, float &aX, float &aY, float &aZ);

		// Start playing a sound. Returns voice handle, which can be ignored or used to alter the playing sound's parameters. Negative volume means to use default.
		// aLoopStartOffset / aLoopEndOffset: optional exact frame offsets (-1 = inactive / use aLoopPoint/aLoopEndPoint).
		// ###### flutter_soloud local patch (birth stretch) ######
		// aPreservePitch (here, in the other plays and in those of Bus): when not NULL, the voice is born with its pitch kept (see PreservePitchRequest).
		handle play(AudioSource &aSound, float aVolume = -1.0f, float aPan = 0.0f, bool aPaused = 0, unsigned int aBus = 0, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a sound delayed in relation to other sounds called via this function. Negative volume means to use default.
		// aRepeatEvery (here, in playScheduled and in their 3d versions): if greater than zero, the voice starts the sound again every that many seconds, without cutting the passes that still sound, until it is stopped, and does not loop. Only a source that holds its decoded data repeats (a Wav, a preserved BufferStream with all its data; see AudioSource::checkRepeat): the call returns 0 for another source, or for a period the sound cannot keep.
		handle playClocked(time aSoundTime, AudioSource &aSound, float aVolume = -1.0f, float aPan = 0.0f, unsigned int aBus = 0, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a 3d audio source
		handle play3d(AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX = 0.0f, float aVelY = 0.0f, float aVelZ = 0.0f, float aVolume = 1.0f, bool aPaused = 0, unsigned int aBus = 0, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a 3d audio source, delayed in relation to other sounds called via this function.
		handle play3dClocked(time aSoundTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX = 0.0f, float aVelY = 0.0f, float aVelZ = 0.0f, float aVolume = 1.0f, unsigned int aBus = 0, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Calculate the delay in samples for a clocked play call. Maps the caller's "physics time" to the output sample timeline using a persistent anchor, so sounds can be scheduled with sample accuracy across output buffers. Used internally by playClocked and play3dClocked.
		unsigned int getClockedDelaySamples(time aSoundTime);
		// Reset the clocked play anchor to the state as if no playClocked/play3dClocked call was ever made. The next clocked play will anchor the caller's clock to the audio clock again.
		void resetClockedAnchor();
		// Get the engine's global stream time, in seconds. This is the clock the mixer advances at the start of every output buffer and the time base used by playScheduled, scheduleStopAt and scheduleFadeAt. It only advances while the audio device is mixing.
		time getEngineTime();
		// ###### flutter_soloud local patch (render-ahead ring) ######
		// Configure the render-ahead ring: an engine-owned buffer interposed
		// between the mixer and the output device. When enabled, the device
		// callback runs with a small period (aDevicePeriodFrames) and consumes
		// from the ring while the engine keeps mixing in aBufferSize quanta
		// aRenderAheadFrames ahead of the device. This is the prerequisite for
		// retroactive re-mixing; on its own it decouples the device period from
		// the engine mix quantum. Must be called before init().
		// aRenderAheadFrames == 0 (the default) disables the feature and keeps
		// the historical direct-to-device mixing path. aDevicePeriodFrames == 0
		// selects the default small period (512 frames). Ignored on the web
		// backend. Init-time only; cannot be changed while running.
		void setRenderAheadConfig(unsigned int aDevicePeriodFrames, unsigned int aRenderAheadFrames);
		// Whether the render-ahead ring is active.
		bool isRenderAheadEnabled() const;
		// Engine time of the sample currently reaching the device: the mix
		// clock (getEngineTime) minus the ring depth. Equals getEngineTime()
		// when the ring is disabled.
		time getPlayheadTime();
		// Estimated output latency in seconds: frames buffered ahead of the
		// device plus one device period. 0 when the ring is disabled.
		time getOutputLatency();
		// Estimated hardware presentation latency in seconds (DAC, OS buffers,
		// and route delay).
		time getHardwareOutputLatency();
		// Start playing a sound at an absolute engine time (see getEngineTime), with sample accuracy. Unlike playClocked there is no anchor and no re-anchor guard, so sounds can be scheduled arbitrarily far in the future. A time in the past plays as soon as possible. Negative volume means to use default.
		// aLoopStartOffset / aLoopEndOffset: optional exact frame offsets (-1 = inactive / use aLoopPoint/aLoopEndPoint).
		// ###### flutter_soloud local patch (fade in) ######
		// aFadeIn (here and in play3dScheduled): if greater than zero, the voice starts from silence and reaches its gain over that many seconds, counted from its first sample. The ramp is the declick gain of the voice, not its volume.
		handle playScheduled(time aEngineTime, AudioSource &aSound, float aVolume = -1.0f, float aPan = 0.0f, unsigned int aBus = 0, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, time aFadeIn = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a 3d audio source at an absolute engine time (see getEngineTime), with sample accuracy.
		handle play3dScheduled(time aEngineTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX = 0.0f, float aVelY = 0.0f, float aVelZ = 0.0f, float aVolume = 1.0f, unsigned int aBus = 0, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, time aFadeIn = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Calculate the delay in samples for a scheduled play call. Maps an absolute engine time to the output sample timeline. Used internally by playScheduled and play3dScheduled.
		unsigned int getScheduledDelaySamples(time aEngineTime);
		// Start playing a sound without any panning. It will be played at full volume.
		handle playBackground(AudioSource &aSound, float aVolume = -1.0f, bool aPaused = 0, unsigned int aBus = 0);

		// Seek the audio stream to certain point in time. Some streams can't seek backwards. Relative play speed affects time.
		result seek(handle aVoiceHandle, time aSeconds);
		// Stop the sound.
		void stop(handle aVoiceHandle);
		// ###### flutter_soloud local patch (repeating voice) ######
		// Make a repeating voice (see aRepeatEvery in playClocked) start no further pass: the passes that sound play to their end and the voice ends with the last of them, where stop() cuts them. A pass already mixed still plays. Does nothing to a voice that does not repeat.
		void stopRepeating(handle aVoiceHandle);
		// Stop all voices.
		void stopAll();
		// Stop all voices that play this sound source
		void stopAudioSource(AudioSource &aSound);
		// Count voices that play this audio source
		int countAudioSource(AudioSource &aSound);

		// Set a live filter parameter. Use 0 for the global filters.
		void setFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId, float aValue);
		// Get a live filter parameter. Use 0 for the global filters.
		float getFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId);
		// Fade a live filter parameter. Use 0 for the global filters.
		void fadeFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId, float aTo, time aTime);
		// ###### flutter_soloud local patch (filter fade) ######
		// Fade the live filter in slot aFilterId in (aOn) or out, over aTime
		// seconds for the whole way: the mixer crossfades what goes into the
		// filter with what comes out of it, sample by sample (see
		// FilterInstance::mFadeGain). Use 0 for the global filters. A filter
		// that has faded out is no longer run, and is left in its slot. The
		// fade of a voice's filter starts with the audio mixed next, and
		// advances only while the voice is mixed.
		void fadeFilter(handle aVoiceHandle, unsigned int aFilterId, bool aOn, time aTime);
		// Whether no fade of the filter in slot aFilterId is still to be
		// heard: every instance is where its fade ends, or belongs to a voice
		// that is not being mixed (paused, inaudible, waiting to start). Use
		// 0 for the global filters.
		bool isFilterFadeDone(handle aVoiceHandle, unsigned int aFilterId);
		// Oscillate a live filter parameter. Use 0 for the global filters.
		void oscillateFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId, float aFrom, float aTo, time aTime);
		// Delete the live filter instance at aFilterId from a voice and shift the
		// remaining instances down by one slot, keeping the voice filter slots in
		// sync with the sound source filter list. Must be called for every active
		// voice of a sound before deleting a Filter object, since voice filter
		// instances keep a reference to their parent filter.
		void removeVoiceFilter(handle aVoiceHandle, unsigned int aFilterId);
		// Create a live instance of aFilter at aFilterId for a voice. Voices
		// snapshot the source filters only at play time, so this is needed to
		// make a filter added to a sound affect its already playing voices.
		// ###### flutter_soloud local patch (filter fade) ######
		// With aFadeTime greater than 0 the instance fades in from the
		// unfiltered sound over that time (see fadeFilter); the same in
		// insertVoiceFilter, setGlobalFilter and insertGlobalFilter.
		void addVoiceFilter(handle aVoiceHandle, unsigned int aFilterId, Filter *aFilter, time aFadeTime = 0);
		// ###### flutter_soloud local patch (filter order) ######
		// Create a live instance of aFilter at aSlot for a voice and move the
		// instances from aSlot up by one slot, in one hold of the audio mutex.
		// Does nothing when the last slot of the voice is taken.
		void insertVoiceFilter(handle aVoiceHandle, unsigned int aSlot, Filter *aFilter, time aFadeTime = 0);
		// Move the live filter instance of a voice at aFromSlot to aToSlot, and
		// the ones between by one slot toward aFromSlot, in one hold of the
		// audio mutex. The instances keep their parameters and fades.
		void reorderVoiceFilter(handle aVoiceHandle, unsigned int aFromSlot, unsigned int aToSlot);
		// ###### flutter_soloud local patch (source filters) ######
		// Change the filter pointers of aSound and, the same way, the live
		// instances of every voice playing it, in one hold of the audio
		// mutex: addVoiceFilter, insertVoiceFilter, removeVoiceFilter and
		// reorderVoiceFilter for each of those voices. A play reads the
		// source's filters under that mutex when it starts a voice, and the
		// caller may not know that voice's handle yet. After
		// removeSourceFilter, no voice holds an instance of the filter that
		// was in aFilterId: it can be deleted.
		void addSourceFilter(AudioSource &aSound, unsigned int aFilterId, Filter *aFilter, time aFadeTime = 0);
		void insertSourceFilter(AudioSource &aSound, unsigned int aSlot, Filter *aFilter, time aFadeTime = 0);
		void removeSourceFilter(AudioSource &aSound, unsigned int aFilterId);
		void reorderSourceFilter(AudioSource &aSound, unsigned int aFromSlot, unsigned int aToSlot);

		// Get current play time, in seconds.
		time getStreamTime(handle aVoiceHandle);
		// ###### flutter_soloud local patch (published voice state) ######
		// getStreamPosition, getPause, getVolume, getPan and
		// isValidVoiceHandle do not take the audio mutex: they return the
		// state published when it was last released (see
		// PublishedVoiceState).
		// Get current sample position, in seconds.
		time getStreamPosition(handle aVoiceHandle);
		// ###### flutter_soloud local patch (exact position read) ######
		// getStreamPosition() under the audio mutex, as it was before the
		// published voice state: it waits for the mix block under way, and
		// reads where that block leaves the voice. For the buffering check
		// of buffer streams, which reads the pause the same way
		// (getPauseLocked()). Never from the audio thread.
		time getStreamPositionLocked(handle aVoiceHandle);
		// Get current pause state.
		bool getPause(handle aVoiceHandle);
		// ###### flutter_soloud local patch (exact pause read) ######
		// getPause() under the audio mutex, as it was before the published
		// voice state: it waits for the mix block under way, and sees what
		// that block changed, such as a voice that paused itself to wait for
		// data. For the buffering checks of the streams. Never from the audio
		// thread.
		bool getPauseLocked(handle aVoiceHandle);
		// Get current volume.
		float getVolume(handle aVoiceHandle);
		// Get current overall volume (set volume * 3d volume)
		float getOverallVolume(handle aVoiceHandle);
		// Get current pan.
		float getPan(handle aVoiceHandle);
		// Get current sample rate.
		float getSamplerate(handle aVoiceHandle);
		// Get current voice protection state.
		bool getProtectVoice(handle aVoiceHandle);
		// Get the current number of busy voices.
		unsigned int getActiveVoiceCount();
		// Get the current number of voices in SoLoud
		unsigned int getVoiceCount();
		// Check if the handle is still valid, or if the sound has stopped.
		bool isValidVoiceHandle(handle aVoiceHandle);
		// Get current relative play speed.
		// ###### flutter_soloud local patch (reverse) ######
		// Negative for a voice that plays backwards.
		float getRelativePlaySpeed(handle aVoiceHandle);
		// Whether a voice plays backwards.
		bool getReverse(handle aVoiceHandle);
		// ###### flutter_soloud local patch (time stretch) ######
		// Whether the relative play speed of the voice keeps its pitch: see
		// setPreservePitch(). False for a voice it has no effect on.
		bool getPreservePitch(handle aVoiceHandle);
		// Get current post-clip scaler value.
		float getPostClipScaler() const;
		// Get the current main resampler
		unsigned int getMainResampler() const;
		// Get current global volume
		float getGlobalVolume() const;
		// Get current maximum active voice setting
		unsigned int getMaxActiveVoiceCount() const;
		// Query whether a voice is set to loop.
		bool getLooping(handle aVoiceHandle);
		// Query whether a voice is set to auto-stop when it ends.
		bool getAutoStop(handle aVoiceHandle);
		// Get voice loop point value
		time getLoopPoint(handle aVoiceHandle);
		// Get voice loop end point value. Zero uses the natural source end.
		time getLoopEndPoint(handle aVoiceHandle);

		// Set voice loop point value. Live playback applies the change at the
		// next source refill; the getter reflects it immediately.
		void setLoopPoint(handle aVoiceHandle, time aLoopPoint);
		// Set voice loop end point value. Zero uses the natural source end.
		// Live playback applies the change at the next source refill; the getter
		// reflects it immediately.
		void setLoopEndPoint(handle aVoiceHandle, time aLoopEndPoint);
		// ###### flutter_soloud local patch (loop fade) ######
		// Fade the voice out for aFadeTime before the end of its loop region
		// and in for as long after it wraps to the loop point, so that a
		// region cut at any point does not click. Applies only with a loop
		// end point; zero keeps the wrap sample-exact, as sample instruments
		// with prepared loop points need.
		void setLoopFadeTime(handle aVoiceHandle, time aFadeTime);
		// ###### flutter_soloud local patch (loop fade) ######
		time getLoopFadeTime(handle aVoiceHandle);
		// Set voice's loop state
		void setLooping(handle aVoiceHandle, bool aLooping);
		// Set whether sound should auto-stop when it ends
		void setAutoStop(handle aVoiceHandle, bool aAutoStop);
		// Set current maximum active voice setting
		result setMaxActiveVoiceCount(unsigned int aVoiceCount);
		// Set behavior for inaudible sounds
		void setInaudibleBehavior(handle aVoiceHandle, bool aMustTick, bool aKill);
		// Set the global volume
		void setGlobalVolume(float aVolume);
		// Set the post clip scaler value
		void setPostClipScaler(float aScaler);
		// Set the main resampler
		void setMainResampler(unsigned int aResampler);
		// Set the pause state
		void setPause(handle aVoiceHandle, bool aPause);
		// Pause all voices
		void setPauseAll(bool aPause);
		// Set the relative play speed
		// ###### flutter_soloud local patch (reverse) ######
		// A negative speed plays the voice backwards from where it is, at
		// that speed, and 0 stands for the slowest speed in the direction the
		// voice has. NOT_IMPLEMENTED, with the voice left as it is, for a
		// negative speed on a voice that cannot play backwards: its source
		// does not hold all its frames (AudioSourceInstance::canReverse()),
		// it repeats, or it keeps its pitch. The same in
		// fadeRelativePlaySpeed and oscillateRelativePlaySpeed.
		result setRelativePlaySpeed(handle aVoiceHandle, float aSpeed);
		// Play a voice backwards, or forwards again, from where it is, at the
		// speed it has: setRelativePlaySpeed() with the sign of the
		// direction. As that, it ends a fade of the speed.
		result setReverse(handle aVoiceHandle, bool aReverse);
		// Make a voice that has just been created, is still paused and has
		// its loop set start backwards from its end, or from the end of its
		// loop region. NOT_IMPLEMENTED for a voice that cannot.
		result startReversed(handle aVoiceHandle);
		// ###### flutter_soloud local patch (scratch) ######
		// Puts a finger on the voice, as on a record that plays: the voice
		// stops, in silence, and from then on goes where scratchTo() says,
		// forwards and backwards, until scratchEnd(). See Disc. aPosition
		// gets where the finger stops it, in seconds: scratchTo() counts from
		// there. Of a voice group it is the place of the first voice, and the
		// others go as far as that one, each from where it is.
		// NOT_IMPLEMENTED for a voice that cannot play backwards (see
		// setRelativePlaySpeed()), INVALID_PARAMETER for one that is over.
		result scratchBegin(handle aVoiceHandle, time *aPosition = 0);
		// The finger is at aPosition since aWhen, in seconds of any clock:
		// the same one for all the calls, or NaN. The position of a voice that
		// loops goes on past the end of its loop region, and below its start.
		// Nothing for a voice that has no finger on it.
		result scratchTo(handle aVoiceHandle, time aPosition, time aWhen);
		// Takes the finger off: the voice goes from the speed the finger had
		// back to its own, by 1 every aInertia seconds, or at once with 0.
		result scratchEnd(handle aVoiceHandle, time aInertia);
		// Whether something else than its own speed moves the voice: from
		// scratchBegin() until it has its speed again.
		bool isScratched(handle aVoiceHandle);
		// ###### flutter_soloud local patch (time stretch) ######
		// Makes the relative play speed of the voice change its duration
		// only, and keep its pitch, or, with false, change both again. aMode
		// is the algorithm (TimeStretch::Mode): 0, a time stretch made for
		// speech; 1, one made for music (MusicStretch), for the format the
		// voice has when it is set; another format the source takes later
		// keeps the speech algorithm. A new mode on a voice that keeps its
		// pitch takes over without a gap from speech to music, and from
		// music to speech after 5 ms faded out and 5 ms faded in. The
		// Doppler effect still changes the pitch. Not retroactive. Allocates
		// outside the audio mutex, so never from the audio thread: with the
		// render-ahead ring, also the snapshots the checkpoints take of a
		// MusicStretch. Returns NOT_IMPLEMENTED, and leaves the voice as it
		// is, for a voice it has no effect on: a bus, a source that writes
		// into the mix directly (REALTIME_DIRECT), or a format under 8 kHz or
		// over 192 kHz; INVALID_PARAMETER for an invalid handle or an aMode
		// that is neither; OUT_OF_MEMORY. For a source that takes its format
		// from its data the format is the one its data has, which the voice
		// takes with its next read. Without data yet, as after a reset of a
		// stream, the call returns SO_NO_ERROR: while its data has a format
		// under 8 kHz or over 192 kHz, the switch has no effect, and
		// getPreservePitch() returns false. setSamplerate() on a voice whose
		// stretch is in use drops what the stretch holds, about 30 ms of the
		// source (125 ms with music).
		result setPreservePitch(handle aVoiceHandle, bool aPreserve, unsigned int aMode = 0);
		// Set the voice protection state
		void setProtectVoice(handle aVoiceHandle, bool aProtect);
		// Set the sample rate
		void setSamplerate(handle aVoiceHandle, float aSamplerate);
		// Set panning value; -1 is left, 0 is center, 1 is right
		void setPan(handle aVoiceHandle, float aPan);
		// Set absolute left/right volumes
		void setPanAbsolute(handle aVoiceHandle, float aLVolume, float aRVolume);
		// Set channel volume (volume for a specific speaker)
		void setChannelVolume(handle aVoiceHandle, unsigned int aChannel, float aVolume);
		// Set overall volume
		void setVolume(handle aVoiceHandle, float aVolume);
		// Set delay, in samples, before starting to play samples. Calling this on a live sound will cause glitches.
		void setDelaySamples(handle aVoiceHandle, unsigned int aSamples);

		// Set up volume fader
		void fadeVolume(handle aVoiceHandle, float aTo, time aTime);
		// Set up panning fader
		void fadePan(handle aVoiceHandle, float aTo, time aTime);
		// Set up relative play speed fader
		// ###### flutter_soloud local patch (reverse) ######
		// Between speeds of opposite signs the voice slows down to
		// AudioSourceInstance::MIN_PLAY_SPEED, turns and speeds up again.
		result fadeRelativePlaySpeed(handle aVoiceHandle, float aTo, time aTime);
		// Set up global volume fader
		void fadeGlobalVolume(float aTo, time aTime);
		// Schedule a stream to pause
		void schedulePause(handle aVoiceHandle, time aTime);
		// Schedule a stream to stop
		// ###### flutter_soloud local patch (stop fade) ######
		// With aFadeTime the voice fades to silence over that time before
		// the stop, and is stopped on the sample the fade ends at (without
		// it, at the end of the mix buffer the time falls in).
		void scheduleStop(handle aVoiceHandle, time aTime, time aFadeTime = 0);
		// Schedule a stream to stop at an absolute engine time (see getEngineTime). A time in the past stops immediately.
		// ###### flutter_soloud local patch (stop fade) ######
		// With aFadeTime the voice fades to silence over that time before
		// the stop: the fade ends at aEngineTime. It takes the time there is
		// when the stop is nearer than aFadeTime.
		void scheduleStopAt(handle aVoiceHandle, time aEngineTime, time aFadeTime = 0);
		// Schedule a volume fade to start at an absolute engine time (see getEngineTime), fading from the current volume to aTo over aFadeTime seconds. If aThenStop is true, the voice is stopped when the fade ends.
		void scheduleFadeAt(handle aVoiceHandle, time aEngineTime, float aTo, time aFadeTime, bool aThenStop);
		// ###### flutter_soloud local patch (stop with fade out) ######
		// Stop a voice at the end of a volume fade to 0 of aFadeTime seconds. A voice that is not being heard (paused, held by a paused bus, not started yet, inaudible or silent) and any voice when aFadeTime is 0 or less are stopped at once, as stop() does.
		void stopWithFade(handle aVoiceHandle, time aFadeTime);
		// ###### flutter_soloud local patch (declick) ######
		// stopWithFade() for every voice, as stopAll(), and for every voice
		// of a sound, as stopAudioSource(). With aFadeTime <= 0 they are
		// stopAll() and stopAudioSource().
		void stopAllWithFade(time aFadeTime);
		void stopAudioSourceWithFade(AudioSource &aSound, time aFadeTime);
		// ###### flutter_soloud local patch (declick) ######
		// Pause at the end of a fade to silence, or resume with a fade in
		// from silence. With aFadeTime <= 0 this is setPause().
		void setPauseWithFade(handle aVoiceHandle, bool aPause, time aFadeTime);
		// Fade the voices that are being heard to silence and keep them
		// there, playing on, for a seek and a fadeIn() to follow.
		void fadeOutAndHold(handle aVoiceHandle, time aFadeTime);
		// Seconds until the voices fading to a hold or to a pause are
		// silent. 0 when none is.
		time getFadeOutTimeLeft(handle aVoiceHandle);
		// Bring the voices fadeOutAndHold() silenced back to full gain. A
		// paused voice starts from silence when it resumes.
		void fadeIn(handle aVoiceHandle, time aFadeTime);

		// Set up volume oscillator
		void oscillateVolume(handle aVoiceHandle, float aFrom, float aTo, time aTime);
		// Set up panning oscillator
		void oscillatePan(handle aVoiceHandle, float aFrom, float aTo, time aTime);
		// Set up relative play speed oscillator
		result oscillateRelativePlaySpeed(handle aVoiceHandle, float aFrom, float aTo, time aTime);
		// Set up global volume oscillator
		void oscillateGlobalVolume(float aFrom, float aTo, time aTime);

		// Set global filters. Set to NULL to clear the filter.
		void setGlobalFilter(unsigned int aFilterId, Filter *aFilter, time aFadeTime = 0);
		// Move the global filter and its live instance from aFromSlot to aToSlot,
		// leaving aFromSlot empty. Unlike setGlobalFilter, the live instance is
		// moved as-is, preserving its current parameter values.
		void moveGlobalFilter(unsigned int aFromSlot, unsigned int aToSlot);
		// ###### flutter_soloud local patch (filter order) ######
		// Set aFilter at aSlot and move the global filters from aSlot up by one
		// slot, live instances included, in one hold of the audio mutex. Does
		// nothing when the last slot is taken.
		void insertGlobalFilter(unsigned int aSlot, Filter *aFilter, time aFadeTime = 0);
		// Move the global filter at aFromSlot to aToSlot, and the ones between
		// by one slot toward aFromSlot, live instances included, in one hold of
		// the audio mutex. The instances keep their parameters and fades.
		void reorderGlobalFilter(unsigned int aFromSlot, unsigned int aToSlot);

		// Enable or disable visualization data gathering
		void setVisualizationEnable(bool aEnable);

		// Calculate and get 256 floats of FFT data for visualization. Visualization has to be enabled before use.
		float *calcFFT();

		// Get 256 floats of wave data for visualization. Visualization has to be enabled before use.
		float *getWave();

		// Get approximate output volume for a channel for visualization. Visualization has to be enabled before use.
		float getApproximateVolume(unsigned int aChannel);

		// Get current loop count. Returns 0 if handle is not valid. (All audio sources may not update loop count)
		unsigned int getLoopCount(handle aVoiceHandle);

		// Get audiosource-specific information from a voice.
		float getInfo(handle aVoiceHandle, unsigned int aInfoKey);

		// Create a voice group. Returns 0 if unable (out of voice groups / out of memory)
		handle createVoiceGroup();
		// Destroy a voice group.
		result destroyVoiceGroup(handle aVoiceGroupHandle);
		// Add a voice handle to a voice group
		result addVoiceToGroup(handle aVoiceGroupHandle, handle aVoiceHandle);
		// Is this handle a valid voice group?
		bool isVoiceGroup(handle aVoiceGroupHandle);
		// Is this voice group empty?
		bool isVoiceGroupEmpty(handle aVoiceGroupHandle);

		// Perform 3d audio parameter update
		void update3dAudio();

		// Set the speed of sound constant for doppler
		result set3dSoundSpeed(float aSpeed);
		// Get the current speed of sound constant for doppler
		float get3dSoundSpeed();
		// Set 3d listener parameters
		void set3dListenerParameters(float aPosX, float aPosY, float aPosZ, float aAtX, float aAtY, float aAtZ, float aUpX, float aUpY, float aUpZ, float aVelocityX = 0.0f, float aVelocityY = 0.0f, float aVelocityZ = 0.0f);
		// Set 3d listener position
		void set3dListenerPosition(float aPosX, float aPosY, float aPosZ);
		// Set 3d listener "at" vector
		void set3dListenerAt(float aAtX, float aAtY, float aAtZ);
		// set 3d listener "up" vector
		void set3dListenerUp(float aUpX, float aUpY, float aUpZ);
		// Set 3d listener velocity
		void set3dListenerVelocity(float aVelocityX, float aVelocityY, float aVelocityZ);

		// Set 3d audio source parameters
		void set3dSourceParameters(handle aVoiceHandle, float aPosX, float aPosY, float aPosZ, float aVelocityX = 0.0f, float aVelocityY = 0.0f, float aVelocityZ = 0.0f);
		// Set 3d audio source position
		void set3dSourcePosition(handle aVoiceHandle, float aPosX, float aPosY, float aPosZ);
		// Set 3d audio source velocity
		void set3dSourceVelocity(handle aVoiceHandle, float aVelocityX, float aVelocityY, float aVelocityZ);
		// Set 3d audio source min/max distance (distance < min means max volume)
		void set3dSourceMinMaxDistance(handle aVoiceHandle, float aMinDistance, float aMaxDistance);
		// Set 3d audio source attenuation parameters
		void set3dSourceAttenuation(handle aVoiceHandle, unsigned int aAttenuationModel, float aAttenuationRolloffFactor);
		// Set 3d audio source doppler factor to reduce or enhance doppler effect. Default = 1.0
		void set3dSourceDopplerFactor(handle aVoiceHandle, float aDopplerFactor);

		// Rest of the stuff is used internally.

		// Returns mixed float samples in buffer. Called by the back-end, or user with null driver.
		void mix(float *aBuffer, unsigned int aSamples);
		// Returns mixed 16-bit signed integer samples in buffer. Called by the back-end, or user with null driver.
		void mixSigned16(short *aBuffer, unsigned int aSamples);
	public:
		// Mix N samples * M channels. Called by other mix_ functions.
		void mix_internal(unsigned int aSamples, unsigned int aStride);

		// Handle rest of initialization (called from backend)
		void postinit_internal(unsigned int aSamplerate, unsigned int aBufferSize, unsigned int aFlags, unsigned int aChannels);

		// ###### flutter_soloud local patch (render-ahead ring) ######
		// Mix engine quanta into the render-ahead ring until the configured
		// render-ahead depth is reached (or the ring is full). Runs on the
		// render worker; without one (tests on the null backend), the backend
		// device callback calls it.
		void renderRingTopUp_internal();
		// Mix into the ring until it holds aFrames, but only while the audio
		// mutex is free: the device callback's fallback when the render
		// worker fell behind. Never waits for another thread.
		void renderRingTopUpNoWait_internal(unsigned int aFrames);
		// Mix one engine quantum and append it to the ring. Audio mutex
		// held; returns whether the voice-inactive callback is due. Mixes
		// nothing when the ring has no room for a whole quantum.
		bool renderRingMixQuantumLocked_internal();
		// ###### flutter_soloud local patch (device-thread callbacks) ######
		// Set by renderRingTopUpNoWait_internal() when a quantum it mixed on
		// the device callback ended voices or made the voice-inactive
		// callback due, or while one that could not act waits to be made
		// again (mVoiceInactiveCallbackRetry): it leaves them to the render
		// worker, which delivers them in renderRingDeliverDeferred_internal().
		std::atomic<bool> mRenderRingCallbacksDeferred{false};
		// Render worker: dispatch the ended voices and call the
		// voice-inactive callback the device callback left behind, if any,
		// and make again one that could not act.
		void renderRingDeliverDeferred_internal();
		// The render worker: a thread that keeps the ring topped up so the
		// device callback only copies frames out. A device backend sets
		// mRenderWorkerWanted before init() returns; init() then starts the
		// worker and deinit() stops it before anything is torn down.
		bool mRenderWorkerWanted;
		void startRenderWorker_internal();
		void stopRenderWorker_internal();
		bool isRenderWorkerRunning_internal() const;
		// Device callback: frames were consumed, top the ring up. Does not
		// block.
		void wakeRenderWorker_internal();
		// True when the audio mutex was acquired (same bookkeeping as
		// lockAudioMutex_internal()).
		bool tryLockAudioMutex_internal();
		// The global filters run in the device callback, after the ring
		// (postProcessRenderRing_internal), under this lock rather than the
		// audio mutex, which the render worker holds while it mixes. Code
		// that changes mFilterInstance[] or a global filter's parameters
		// holds both, audio mutex first.
		void lockGlobalFilters_internal();
		void unlockGlobalFilters_internal();
		// Returns once nothing that may use a filter or plugin pointer read
		// before the call is still running on an audio thread (mixing,
		// post-ring global filters). Takes both locks in turn.
		void audioThreadBarrier_internal();
		// Final output stage for interleaved frames freshly read from
		// mRenderRing at the device playhead: apply the global filters
		// (mFilterInstance), so stateful global filters (PitchShift, Freeverb,
		// Echo, VST3, etc.) see a strictly continuous stream unaffected by
		// retroactive re-mix rollbacks, then clip. The ring holds the mix with
		// global volume applied but *unclipped*, so the chain matches the
		// direct path (mix -> global filters -> clip) except that global
		// volume is applied before the global filters instead of after them.
		void postProcessRenderRing_internal(float *aBuffer, unsigned int aSamples);
		// Device side of the render-ahead ring, for the backend's device
		// callback: fills aBuffer with aFrames interleaved frames from the
		// ring (silence for any underrun) and applies the post-ring stage.
		// While the render worker runs it only copies, and mixes only if the
		// worker fell behind and the audio mutex is free; it never waits for
		// the audio mutex. Returns the frames that came from the ring.
		unsigned int readRenderRingForDevice_internal(float *aBuffer, unsigned int aFrames);

		// ###### flutter_soloud local patch (mix checkpoints) ######
		// Snapshot all mix-relevant state at the current quantum boundary
		// into the next circular pool slot. Called at the end of
		// mix_internal, under the audio mutex, when the ring is enabled.
		void captureMixCheckpoint_internal();
		// Pool index of the newest checkpoint at or before aTime, or -1 when
		// no checkpoint covers it (pool empty, disabled, or aTime older than
		// the oldest retained checkpoint).
		int findCheckpointAtOrBefore_internal(time aTime);
		// Restore engine, voice, resampler and filter state from a pool slot.
		// Returns false when the slot is out of range, never written, or
		// stale (already overwritten by newer captures). Voices present now
		// but absent in the checkpoint are left running (Phase 3 reconciles
		// them via event replay); checkpoint voices whose slot now holds a
		// different object (play index mismatch) are skipped.
		bool restoreMixCheckpoint_internal(int aPoolIndex);
		// Release all heap snapshots held by the checkpoint pool and empty
		// it. Idempotent; called from deinit and when the ring is disabled.
		void releaseCheckpoints_internal();
		// Allocate the circular checkpoint pool with all storage pre-sized
		// (aPoolSize == 0 just releases). Called from postinit_internal when
		// the ring is enabled.
		void allocateCheckpoints_internal(unsigned int aPoolSize);

		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// Insert a pre-created voice instance into a free voice slot,
		// performing the usual initialization (this is the under-mutex body
		// of play()). Caller must hold the audio mutex; the caller deletes
		// the instance when this returns -1 (no free voice).
		int insertVoice_internal(AudioSource &aSound, AudioSourceInstance *aInstance, float aVolume, float aPan, bool aPaused, unsigned int aBus);
		// Engine time of the sample currently reaching the device. Caller
		// must hold the audio mutex.
		time playheadTimeLocked_internal();
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// The engine frame, on the mix clock, at the end of what the device
		// has read from the render-ahead ring, or -1 without the ring. Takes
		// no lock, for the device callback: the frames of BusAudioTap blocks
		// count on the same clock.
		long long ringPlayheadFrame_internal() const;
		// The engine frame the block being mixed starts at, for the bus
		// taps: the quantum's first frame, moved by the output offset of
		// each bus voice block read while a bus mixes its voices. Audio
		// mutex held.
		long long mMixBlockFrame;
#if defined(SOLOUD_RETRO_TEST_HOOKS)
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// Test builds only: called by playheadTimeLocked_internal() before
		// it reads the ring, so a test can read the ring there as the
		// device may, which takes no lock.
		void (*mPlayheadTestHook)(Soloud *aSoloud) = nullptr;
		// Test builds only: called by retroactiveEnd_internal() after it
		// re-mixed a quantum and before it copies it into the ring, so a
		// test can read the ring there as the device may.
		void (*mRemixTestHook)(Soloud *aSoloud) = nullptr;
#endif
		// Bodies of getScheduledDelaySamples/getClockedDelaySamples with the
		// audio mutex already held by the caller.
		unsigned int getScheduledDelaySamplesLocked_internal(time aEngineTime);
		unsigned int getClockedDelaySamplesLocked_internal(time aSoundTime);
		// ###### flutter_soloud local patch (clocked play at a start) ######
		// Anchors the caller's clock, now at aSoundTime, to the audio clock,
		// now at the sample aNow. Returns the delay of the sound that is
		// played, in samples.
		long long setClockedAnchor_internal(time aSoundTime, long long aNow);
		// ###### flutter_soloud local patch (repeating voice) ######
		// Checks a play call that asks for a repetition (aRepeatEvery > 0): false when aSound cannot repeat at that period, so nothing must be played. Clears aLooping, as a repeating voice does not loop.
		bool checkRepeat_internal(AudioSource &aSound, time aRepeatEvery, float aScale, bool &aLooping);
		// Makes a voice that has just been created, and is still paused, repeat every aRepeatEvery seconds (0 leaves it alone). Returns false, with the voice stopped, if its source refuses.
		bool setVoiceRepeat_internal(unsigned int aVoice, time aRepeatEvery);
		// ###### flutter_soloud local patch (reverse) ######
		// Checks a play call that asks for a voice born backwards (aScale < 0): false when aSound cannot, or when the call also asks for a repetition or for the pitch to be kept, so nothing must be played.
		bool checkReverse_internal(AudioSource &aSound, float aScale, time aRepeatEvery, const PreservePitchRequest *aPreservePitch);
		// startReversed() for a voice of such a call (aScale < 0; nothing otherwise), with its loop set and before its birth is recorded. Returns false, with the voice stopped, if its source refuses.
		bool setVoiceBackwards_internal(unsigned int aVoice, float aScale);
		// Try to move the already-inserted voice at aSlot into the
		// rendered-but-unplayed window: roll back to the checkpoint at or
		// before aEventTime, replay the in-window journal, retarget the
		// voice's start and re-mix forward, overwriting the ring. Returns
		// false when the gate declines (event outside the window, no covering
		// checkpoint, unrestorable state) and the caller keeps the legacy
		// placement. Caller must hold the audio mutex.
		bool retroactiveVoiceStart_internal(unsigned int aSlot, time aEventTime, AudioSource &aSound);
		// Try to stop the voice at aSlot retroactively at the given engine
		// time (retroactive stop: the voice goes silent from that time on,
		// sample-accurate within the window; aEngineTime behind the playhead
		// clamps to the playhead). Returns false when the gate declines and
		// the caller must fall back to the legacy path. Caller must hold the
		// audio mutex.
		// ###### flutter_soloud local patch (stop fade) ######
		// With aFadeTime the voice fades out before the stop, from where the
		// fade starts or from the playhead when that is later: the re-mix
		// starts there.
		bool retroactiveStopVoiceAt_internal(unsigned int aSlot, time aEngineTime, time aFadeTime = 0);
		// ###### flutter_soloud local patch (stop fade) ######
		// Set the countdown of a scheduled stop of the voice, aSamples
		// output samples from the next one mixed, with a fade of aFadeSamples
		// before it (at most aSamples). Caller must hold the audio mutex.
		void setStopCountdown_internal(unsigned int aVoice, long long aSamples, time aEngineTime, long long aFadeSamples);
		// Try to apply a parameter change (RetroJournalEntry::PARAM_*) to the
		// voice at aSlot retroactively at aEventTime, as a scheduled fader of
		// aDuration seconds (0 = step change) taking effect at that time
		// (quantum accuracy inside the window). Returns false when the gate
		// declines and the caller must fall back to the legacy immediate
		// setter. For PARAM_PAUSE only pausing (aValue 1) is supported;
		// unpausing always takes the legacy path. Caller must hold the audio
		// mutex.
		bool retroactiveParam_internal(unsigned int aSlot, int aParam, float aValue, time aDuration, time aEventTime);
		// Rollback primitive shared by all retroactive events: gate-checks
		// aEventTime, drops queued ended-events the restore would resurrect,
		// restores the checkpoint at or before aEventTime and replays the
		// journal. Returns the checkpoint pool index, or -1 when the event
		// must take the legacy path. On success the engine state sits at the
		// checkpoint time and mRemixing is true; the caller applies its event
		// and then calls retroactiveEnd_internal exactly once.
		int retroactiveBegin_internal(time aEventTime);
		// Re-mix from the restored checkpoint to the saved write head,
		// overwriting the ring, and clear mRemixing.
		void retroactiveEnd_internal(int aPoolIndex);
		// ###### flutter_soloud local patch (retired voices) ######
		// Keeps the instance of a voice that was just taken out of slot
		// aSlot, which ended at aEndTime, for a rollback. Returns false when
		// it is not kept (no ring, a source that cannot be retired unless
		// aHeld, no room): the caller deletes it.
		bool retireVoice_internal(AudioSourceInstance *aVoice, unsigned int aSlot, time aEndTime, bool aExactEnd, bool aHeld);
		// The index in mRetiredVoice of the voice that had this slot and
		// play index, or -1.
		int findRetiredVoice_internal(unsigned int aSlot, unsigned int aPlayIndex) const;
		// The voice with this slot and play index as a rollback finds it:
		// the live one, or the retired one when its slot is free. NULL when
		// the voice is gone for good.
		AudioSourceInstance *rollbackVoice_internal(unsigned int aSlot, unsigned int aPlayIndex) const;
		// Whether aSlot is empty and kept for a retired voice.
		bool isVoiceSlotReserved_internal(unsigned int aSlot) const;
		// Puts a retired instance back into its slot for a re-mix, and takes
		// it out again.
		void resurrectRetiredVoice_internal(unsigned int aIndex);
		void unresurrectRetiredVoice_internal(unsigned int aIndex);
		// Deletes a retired instance (never one that is in the table).
		void releaseRetiredVoice_internal(unsigned int aIndex);
		// Deletes the retired voices no rollback can reach any more, those
		// of a source that is being stopped, or all of them.
		void purgeRetiredVoices_internal();
		void releaseRetiredVoicesOfSource_internal(unsigned int aAudioSourceID);
		void releaseRetiredVoices_internal();
		// Journal a voice birth (upserted by slot+play index; aBirthTime is
		// the engine time of the first sounding sample), a voice death, and a
		// retroactive parameter change.
		void journalBirth_internal(unsigned int aSlot, time aBirthTime);
		void journalDeath_internal(unsigned int aSlot, unsigned int aPlayIndex);
		void journalParam_internal(unsigned int aSlot, unsigned int aPlayIndex, int aParam, float aValue, time aTime, time aDuration, int aDeclickAction = 0);
		// A voice's state changed outside the event journal (loop region,
		// flags, channel volumes, sample rate, delay, seek, unpause, its
		// filters or their parameters). A rollback restores checkpointed
		// state and replays only the journal, so without this it would
		// silently undo the change for good. A journaled birth that no
		// quantum has mixed yet takes the voice's current state; every other
		// checkpoint and birth record covering the voice stops being a
		// rollback target. Caller must hold the audio mutex.
		void voiceStateChanged_internal(unsigned int aVoice);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// The flags in aMask of a voice changed, and none of them changes the
		// samples the voice produces while it is heard (PROTECTED,
		// INAUDIBLE_KILL, INAUDIBLE_TICK). Unlike voiceStateChanged_internal(),
		// the checkpoints and the journaled birth of the voice stay rollback
		// targets: they take the new flags, so a rollback keeps the change.
		// Caller must hold the audio mutex.
		void voiceFlagsChanged_internal(unsigned int aVoice, unsigned int aMask);
		// Same for engine-wide state a checkpoint restores (global volume):
		// no retained checkpoint may be rolled back to.
		void engineStateChanged_internal();
		// ###### flutter_soloud local patch (global volume rollback) ######
		// The global volume has just been set, or starts to fade at the write
		// head. The retained checkpoints take the change, so that a rollback
		// keeps it; those that cannot hold it stop being rollback targets.
		// Caller must hold the audio mutex.
		void globalVolumeChanged_internal();
		// 3d processing state is owned by the API, not the mix, so rollbacks
		// keep the live values: re-applies what update3dAudio() derived for
		// each 3d voice after a restore put older values back.
		void reapply3dVoices_internal();
		// Re-apply journal entries with time >= that of aCheckpoint onto its
		// freshly restored state.
		// ###### flutter_soloud local patch (held voice replay) ######
		// A voice the checkpoint holds as a birth made it is not born again.
		void replayJournal_internal(const MixCheckpoint &aCheckpoint);
		// One full mix quantum for the re-mix loop: like mix(), but the
		// caller holds the audio mutex for the whole re-mix (the native audio
		// mutex is not recursive, so mix()/mix_internal() cannot be called
		// here), and visualization and death journaling are suppressed via
		// mRemixing. Checkpoints ARE re-captured, with the ring position
		// derived from the mix clock.
		void remixQuantum_internal(float *aBuffer, unsigned int aSamples);
		// The locked section of mix_internal: voice faders, active voice
		// recalculation, bus mixing, global filters, checkpoint capture.
		// Caller must hold the audio mutex.
		void mixVoicesLocked_internal(unsigned int aSamples, unsigned int aStride);

		// Update list of active voices
		// ###### flutter_soloud local patch (voice limit carry) ######
		void calcActiveVoices_internal(bool aMapBuffers = true);
		// ###### flutter_soloud local patch (paused bus position) ######
		// Whether a bus aVoice plays through, at any depth, is paused or gone: nothing mixes the voice then, although the voice itself is not paused.
		bool isHeldByBus_internal(unsigned int aVoice);
		// ###### flutter_soloud local patch (declick) ######
		// True if the voice is being mixed at an audible level: a fade
		// would be heard, and would advance.
		bool isVoiceHeard_internal(unsigned int aVoice);
		// Output samples of a ramp of the declick gain of the voice to
		// aTarget, at the slope of a full ramp of aFadeTime.
		time declickSamples_internal(unsigned int aVoice, float aTarget, time aFadeTime);
		// Start a ramp of the declick gain of the voice, followed by
		// aAction (AudioSourceInstance::DECLICK_ACTION).
		void declickRamp_internal(unsigned int aVoice, float aTarget, time aSamples, int aAction);
		// stopWithFade() for one voice. aFadeTime is greater than 0.
		void stopVoiceWithFade_internal(unsigned int aVoice, time aFadeTime);
		// The voice is silent and waits there: arm its way back.
		void declickHold_internal(unsigned int aVoice);
		// ###### flutter_soloud local patch (starved voice) ######
		// For a source that waits for its data, from its getAudio() in the
		// mixer, when it has none left: pause its voice, once it has played
		// what its filters still hold. The source is not read meanwhile.
		// False when there is nothing to do: the voice is paused, or ending.
		bool pauseStarvedVoice_internal(AudioSourceInstance *aVoice);
		// ###### flutter_soloud local patch (filter tail) ######
		// For the mixer, after each pass of a voice whose source has ended:
		// stop it, once the last block of the source has been output
		// (aPlayed) and its filters have given what they hold.
		void endVoice_internal(unsigned int aVoice, bool aPlayed);
		// ###### flutter_soloud local patch (fade in) ######
		// Make a voice that has just been created, is still paused and whose
		// birth is not journaled yet start from silence and reach its gain
		// in aFadeTime seconds, counted from its first sample. Nothing with
		// a time that is not greater than 0.
		void armFadeIn_internal(unsigned int aVoice, time aFadeTime);
		// Map resample buffers to active voices
		void mapResampleBuffers_internal();
		// ###### flutter_soloud local patch (seek drops the block) ######
		// Makes the voice read a new block with the next sample mixed,
		// leaving what it has not played of the block it is in.
		void dropResampleBlock_internal(AudioSourceInstance *aVoice);
		// ###### flutter_soloud local patch (reverse) ######
		// Makes the resampler of a voice without filters go on from the point
		// of the sound it is at in the next block read, which holds the
		// frames in the other order. That point is aRest frames (less than 1)
		// before the end of the aCount frames that follow the frame aFrom of
		// the source, in the direction the voice has had: the next block has
		// to start with the last of them.
		void turnResampleBlock_internal(AudioSourceInstance *aVoice, uint64_t &aFrom, unsigned int &aCount, double &aRest);
		// ###### flutter_soloud local patch (scratch) ######
		// The next sample of the voice is aAhead frames (a few at most) into
		// the next block its resampler reads.
		void startResampleBlock_internal(AudioSourceInstance *aVoice, double aAhead);
		// ###### flutter_soloud local patch (reverse) ######
		// The frames before the point it is at that the resampler of the
		// voice, the one of the bus it plays through, reads.
		unsigned int resamplerLookBack_internal(const AudioSourceInstance *aVoice) const;
		// Perform mixing for a specific bus
		void mixBus_internal(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize, float *aScratch, unsigned int aBus, float aSamplerate, unsigned int aChannels, unsigned int aResampler);
		// Fill a source block while enforcing its optional loop end point.
		unsigned int readSourceSamples_internal(AudioSourceInstance *aVoice, float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
		// ###### flutter_soloud local patch (reverse) ######
		// The same for a voice that plays backwards.
		unsigned int readReversedSamples_internal(AudioSourceInstance *aVoice, float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
		// The voice reads the next block of its resampler: remembers where in
		// the source it starts, for a turn (AudioSourceInstance::mBlockFrame).
		void markBlock_internal(AudioSourceInstance *aVoice);
		// ###### flutter_soloud local patch (position in a loop) ######
		// The mixer has read the source to the end of its loop region: moves
		// it to the other end, aTo in seconds and aToFrame in frames. What is
		// heard has not got there yet, and nor has the position, which this
		// leaves as it is (see AudioSourceInstance::mWraps).
		result wrapSource_internal(AudioSourceInstance *aVoice, time aTo, uint64_t aToFrame);
		// After a pass of the mixer, for a voice with mWraps: puts its
		// position where it is heard, past the wraps that are heard by now.
		void wrapPosition_internal(AudioSourceInstance *aVoice);
		// Turns the voice in slot aVoice to the other direction, from what is
		// heard. NOT_IMPLEMENTED for a voice that cannot play backwards.
		result turnVoice_internal(unsigned int aVoice);
		// Whether the voice in slot aVoice can play backwards.
		bool canReverse_internal(unsigned int aVoice) const;
		// startReversed() for a voice (not a handle).
		result startReversed_internal(unsigned int aVoice);
		// Takes the voice out of the block in its resampler, whose frames are
		// not given to filters. Returns the place in the source that comes
		// next in the output, in frames as the position counts them. aPlace
		// gets the one the source goes on from after a turn (see
		// turnResampleBlock_internal()).
		double leaveBlock_internal(AudioSourceInstance *aVoice, uint64_t &aPlace);
		// ###### flutter_soloud local patch (scratch) ######
		// What the disc of the voice plays: the frames of its source, and its
		// loop.
		void discSound_internal(AudioSourceInstance *aVoice, DiscSound &aSound) const;
		// The loop fade of a voice that its disc lets go somewhere in aSound,
		// as one that fades in after a wrap, or not.
		void joinLoopFade_internal(AudioSourceInstance *aVoice, const DiscSound &aSound, bool aFadesIn);
		// scratchBegin() for one voice, with a disc for it if it has none.
		// aStop gets where it stops. The finger counts from there, or from
		// *aFrom.
		result scratchVoice_internal(handle aVoiceHandle, const time *aFrom, time &aStop);
		// seek() for the voice in slot aVoice, moved by its disc: the sound
		// moves under the finger.
		result seekDisc_internal(unsigned int aVoice, time aSeconds);
		// Mixes a voice moved by its disc.
		void mixDisc_internal(AudioSourceInstance *aVoice, float *aOutput, unsigned int aSamples, unsigned int aStride, float aSamplerate);
		// The disc of the voice lets it go: the voice plays on from there.
		// aOutput holds the last aSamples samples of each of its channels, or
		// is NULL.
		void leaveDisc_internal(AudioSourceInstance *aVoice, const float *aOutput, unsigned int aSamples, unsigned int aStride, float aSamplerate);
		// aTime seconds have passed without the voice in the mix: its disc is
		// where the finger is.
		void skipDisc_internal(AudioSourceInstance *aVoice, double aTime);
		// The disc of the voice in slot aVoice goes where the finger is at
		// once, if nothing of it can be heard: a voice is paused, and the
		// audio device may have stopped, with nothing else to play.
		void moveUnheardDisc_internal(unsigned int aVoice);
		// aSamples samples are mixed: the discs of the voices that are not in
		// the mix go on.
		void waitDiscs_internal(unsigned int aSamples);
		// setRelativePlaySpeed() for a voice (not a handle).
		result setPlaySpeed_internal(unsigned int aVoice, float aSpeed);
		// The speed, with its direction, that the voice in slot aVoice was
		// last set to: also one that waits for the next mix quantum.
		float lastSetSpeed_internal(unsigned int aVoice) const;
		// Replaces an aSpeed of 0 with the slowest speed, backwards when
		// aBackwards. Returns why the voice in slot aVoice cannot take the
		// speed, or SO_NO_ERROR.
		result checkSpeed_internal(unsigned int aVoice, float &aSpeed, bool aBackwards) const;
		// ###### flutter_soloud local patch (time stretch) ######
		// The block the mixer resamples for the voice in slot aVoice: its
		// source, through its time stretch when it has one in use. Reads
		// nothing from a source that has ended (and does not loop), but
		// still gives what the time stretch holds.
		unsigned int readVoiceSamples_internal(unsigned int aVoice, float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
		// Whether the voice in slot aVoice has to be read: its source has not
		// ended, it loops, or its time stretch still holds audio.
		bool voiceHasSamples_internal(unsigned int aVoice) const;
		// The frames of the last block read for the voice that the
		// resampler has not played yet. With aInBuses, for a voice played
		// through a bus, also those of its output that the bus that mixed
		// it has not played yet, or has played into a bus that has not
		// (each bus up to the main mix): they play as they were mixed,
		// whatever the voice does now, so a change of speed (which changes
		// how far the mixer moves the position for each) concerns them, and
		// a turn of the switch (which changes how the voice is read from
		// now on) does not.
		double unplayedFrames_internal(const AudioSourceInstance *aVoice, bool aInBuses);
		// setPreservePitch() for one voice (not a group).
		result setVoicePreservePitch_internal(handle aVoiceHandle, bool aPreserve, unsigned int aMode);
		// Turns on the time stretch the voice in slot aVoice already has.
		// Does not allocate.
		result enableTimeStretch_internal(unsigned int aVoice);
		// Sets the algorithm of the time stretch the voice in slot aVoice
		// already has, and turns it on. Does not allocate. aMusicChanged:
		// the stretch has just taken another MusicStretch, which changes
		// what the voice plays as another mode does.
		result setTimeStretchMode_internal(unsigned int aVoice, unsigned int aMode, bool aMusicChanged);
		// Whether the voice in slot aVoice keeps its pitch, as
		// getPreservePitch() reads it: the switch is on, and the stretch
		// gives the speed. For a source that takes its format from its
		// data: the stretch supports the format its data has, which the
		// voice takes with its next read, or the source has no data yet.
		bool keepsPitch_internal(unsigned int aVoice);
		// ###### flutter_soloud local patch (birth stretch) ######
		// The time stretch of a voice born with its pitch kept, made with the
		// audio mutex released for the instance a play has made and not
		// inserted yet, as setPreservePitch() would make it. Sets the result
		// of the request to NOT_IMPLEMENTED, with nothing made, when the
		// voice cannot keep its pitch, and to OUT_OF_MEMORY when an
		// allocation fails.
		void prepareBirthStretch_internal(BirthStretch &aBirth, AudioSource &aSound, AudioSourceInstance *aInstance);
		// Takes the audio mutex for a play, which inserts its voice next.
		// With a request, first prepares its stretch, and with the
		// render-ahead ring the snapshots of its MusicStretch the spares lack.
		// Returns with the mutex held; false when the play must make no voice
		// (the result of the request says why).
		bool lockAudioMutexForBirth_internal(BirthStretch &aBirth, AudioSource &aSound, AudioSourceInstance *aInstance);
		// Gives the voice in slot aVoice, just inserted, the stretch
		// prepared, and turns it on: before the play places it or records
		// its birth. Does not allocate.
		void installBirthStretch_internal(BirthStretch &aBirth, unsigned int aVoice);
		// With the render-ahead ring each checkpoint keeps a snapshot of a
		// MusicStretch in use, which the audio thread takes from the spares
		// (mFilterSnapshotSpares) and refills in place: the snapshots of
		// aMusic's format (aSamplerate, aChannels) the spares lack for
		// every voice whose stretch has a MusicStretch of that format, and
		// aMore voices more. Each needs one for each checkpoint, and two
		// more for the times one changes hands. Those that voices which have
		// ended still hold are not counted: they come back to the spares too
		// late for the first captures of a new voice. 0 without the ring.
		unsigned int missingMusicSnapshots_internal(const MusicStretch &aMusic, float aSamplerate,
			unsigned int aChannels, unsigned int aMore) const;
		// How many more snapshots of MusicStretches, of any format, the
		// spares can keep once every one there is has come back to them
		// (MUSIC_SNAPSHOT_ROOM in all).
		unsigned int musicSnapshotRoom_internal() const;
		// Takes out of the spares, into aOut, up to aMax snapshots of
		// MusicStretches no voice needs, all of one format: the first of the
		// spares that has more than one for each checkpoint and two more for
		// each voice whose stretch has a MusicStretch of it (aMore voices
		// more for aSamplerate, aChannels), counted as
		// missingMusicSnapshots_internal() does. Returns how many: 0 when no
		// format has more.
		unsigned int takeUnneededMusicSnapshots_internal(float aSamplerate, unsigned int aChannels,
			unsigned int aMore, FilterStateSnapshot **aOut, unsigned int aMax);
		// The same, until none is left, and deletes them with the audio mutex
		// released. Takes the mutex itself.
		void freeUnneededMusicSnapshots_internal(float aSamplerate, unsigned int aChannels, unsigned int aMore);
		// Find a free voice, stopping the oldest if no free voice is found.
		int findFreeVoice_internal();
		// Converts handle to voice, if the handle is valid. Returns -1 if not.
		int getVoiceFromHandle_internal(handle aVoiceHandle) const;
		// Converts voice + playindex into handle
		handle getHandleFromVoice_internal(unsigned int aVoice) const;
		// Stop voice (not handle).
		void stopVoice_internal(unsigned int aVoice);
		// ###### flutter_soloud local patch (position of an ended voice) ######
		// The position [aVoice] ended at, in seconds. Its stream position
		// advances by whole blocks, so at the end of the source it is past it.
		time endedPosition_internal(const AudioSourceInstance *aVoice) const;
		// Set voice (not handle) pan.
		void setVoicePan_internal(unsigned int aVoice, float aPan);
		// Set voice (not handle) relative play speed.
		result setVoiceRelativePlaySpeed_internal(unsigned int aVoice, float aSpeed);
		// Set voice (not handle) volume.
		void setVoiceVolume_internal(unsigned int aVoice, float aVolume);
		// Set voice (not handle) pause state.
		void setVoicePause_internal(unsigned int aVoice, int aPause);
		// Update overall volume from set and 3d volumes
		void updateVoiceVolume_internal(unsigned int aVoice);
		// Update overall relative play speed from set and 3d speeds
		void updateVoiceRelativePlaySpeed_internal(unsigned int aVoice);
		// Perform 3d audio calculation for array of voices
		void update3dVoices_internal(unsigned int *aVoiceList, unsigned int aVoiceCount);
		// Clip the samples in the buffer
		void clip_internal(AlignedFloatBuffer &aBuffer, AlignedFloatBuffer &aDestBuffer, unsigned int aSamples, float aVolume0, float aVolume1);
		// ###### flutter_soloud local patch (render-ahead ring) ######
		// The volume ramp of clip_internal() without the clipping, for the
		// render-ahead ring path, which clips after the global filters in
		// postProcessRenderRing_internal().
		void applyGlobalVolume_internal(AlignedFloatBuffer &aBuffer, AlignedFloatBuffer &aDestBuffer, unsigned int aSamples, float aVolume0, float aVolume1);
		// Remove all non-active voices from group
		void trimVoiceGroup_internal(handle aVoiceGroupHandle);
		// Get pointer to the zero-terminated array of voice handles in a voice group
		handle * voiceGroupHandleToArray_internal(handle aVoiceGroupHandle) const;

		// Lock audio thread mutex.
		void lockAudioMutex_internal();
		// Unlock audio thread mutex. Publishes the voice states first (see
		// PublishedVoiceState).
		void unlockAudioMutex_internal();
		// ###### flutter_soloud local patch (published voice state) ######
		// Refresh mPublishedVoice and mPublishedEngineTime. Caller holds the
		// audio mutex and is about to release it.
		void publishVoiceStates_internal();
		// Refresh the published state of the slot holding aVoice, if any:
		// for a source that changes its own voice inside getAudio() and tells
		// another thread before the mix block ends. Caller holds the audio
		// mutex.
		void publishVoiceStateOf_internal(const AudioSourceInstance *aVoice);
		void publishVoiceSlot_internal(unsigned int aSlot);
		// Lock-free reads for the getters. readPublishedVoice_internal()
		// resolves a voice group handle to its first voice, as
		// getVoiceFromHandle_internal() does; readPublishedSlot_internal()
		// takes a voice handle only. Both return false when the handle names
		// no voice. A thread that holds the audio mutex reads the state from
		// before its hold, not its own changes: it reads mVoice instead.
		bool readPublishedVoice_internal(handle aVoiceHandle, PublishedVoiceValues &aValues);
		bool readPublishedSlot_internal(handle aVoiceHandle, PublishedVoiceValues &aValues) const;
		// mVoiceGroupMutex, a no-op where the reads take the audio mutex.
		void lockVoiceGroups_internal();
		void unlockVoiceGroups_internal();
		// Slow path of unlockAudioMutex_internal(): drains mEndedVoiceQueue.
		// Kept out of line so the common (empty queue) path does not carry the
		// snapshot buffer in its stack frame.
		void unlockAudioMutexAndDispatchEndedVoices_internal();

		// Max. number of active voices. Busses and tickable inaudibles also count against this.
		unsigned int mMaxActiveVoices;
		// ###### flutter_soloud local patch (voice limit reads) ######
		// mMaxActiveVoices, stored with it under the audio mutex:
		// getMaxActiveVoiceCount() reads it without waiting for a mix block.
		std::atomic<unsigned int> mPublishedMaxActiveVoices;
		// Highest voice in use so far
		unsigned int mHighestVoice;
		// Scratch buffer, used for resampling.
		AlignedFloatBuffer mScratch;
		// Current size of the scratch, in samples.
		unsigned int mScratchSize;
		// Output scratch buffer, used in mix_().
		AlignedFloatBuffer mOutputScratch;
		// ###### flutter_soloud local patch (filter fade) ######
		// Where the input of a filter that is fading is kept while the filter
		// runs (FilterInstance::filterFaded): for the filters the mixer runs
		// under the audio mutex.
		AlignedFloatBuffer mFilterFadeScratch;
		// Pointers to resampler buffers, two per active voice.
		float **mResampleData;
		// Actual allocated memory for resampler buffers
		AlignedFloatBuffer mResampleDataBuffer;
		// Owners of the resample data
		AudioSourceInstance **mResampleDataOwner;
		// Audio voices.
		AudioSourceInstance *mVoice[VOICE_COUNT];
		// Resampler for the main bus
		unsigned int mResampler;
		// Output sample rate (not float)
		unsigned int mSamplerate;
		// Output channel count
		unsigned int mChannels;
		// Current backend ID
		unsigned int mBackendID;
		// Current backend string
		const char * mBackendString;
		// Maximum size of output buffer; used to calculate needed scratch.
		unsigned int mBufferSize;
		// ###### flutter_soloud local patch (render-ahead ring) ######
		// Requested device callback period in frames when the render-ahead
		// ring is enabled (0 = default small period). Set before init() via
		// setRenderAheadConfig().
		unsigned int mDevicePeriodFrames;
		// Render-ahead depth in frames; 0 disables the ring (default).
		unsigned int mRenderAheadFrames;
		// Engine-owned ring between the mixer and the output device. Only
		// allocated when mRenderAheadFrames > 0 (never on the web backend).
		RenderRing mRenderRing;
		// Staging buffer for one engine quantum of interleaved float samples,
		// mixed into and then appended to mRenderRing by
		// renderRingTopUp_internal(). Allocated in postinit_internal when the
		// ring is enabled.
		AlignedFloatBuffer mRenderRingStaging;
		// Scratch buffer for de-interleaving frames read from mRenderRing
		// when applying global filters and clipping post-ring at the playhead.
		AlignedFloatBuffer mPostRingScratch;
		// ###### flutter_soloud local patch (filter fade) ######
		// As mFilterFadeScratch, for the global filters the device callback
		// runs after the ring, without the audio mutex.
		AlignedFloatBuffer mPostRingFilterFadeScratch;
		// True while renderRingTopUp_internal() is mixing into mRenderRing so
		// mixVoicesLocked_internal() defers global filters to
		// postProcessRenderRing_internal().
		bool mMixingToRenderRing;
		// Engine time of ring frame 0, so the device callback can time ring
		// frames without the audio mutex (the mix clock mStreamTime is
		// guarded by it). Published after every ring append.
		std::atomic<double> mRenderRingTimeOrigin;
		// Bit i set while mFilterInstance[i] is non-null; lets the device
		// callback skip the global filter lock when there are none.
		std::atomic<unsigned int> mGlobalFilterMask;
		// See lockGlobalFilters_internal().
		std::mutex mGlobalFilterMutex;
		// Created by the first startRenderWorker_internal() and kept until
		// the engine object is destroyed, so a device callback still running
		// after stopRenderWorker_internal() never wakes a freed worker.
		std::atomic<RenderWorker *> mRenderWorker;
		// ###### flutter_soloud local patch (mix checkpoints) ######
		// Circular pool of mix-quantum-boundary snapshots for retroactive
		// re-mixing. Allocated in postinit_internal when the render-ahead
		// ring is enabled, empty otherwise. All storage is pre-sized at
		// allocation time and reused in place by capture, so the audio path
		// performs no allocation (filter/source heap snapshots are recycled,
		// see mCheckpointRecycle and the spare pools below).
		std::vector<MixCheckpoint> mCheckpointPool;
		// Scratch for captureMixCheckpoint_internal(): the previous voices of
		// the pool slot being overwritten, whose source and filter snapshots
		// are offered back to the same voice (captureSourceStateInto,
		// captureStateInto) instead of being freed and reallocated every
		// quantum. Reserved like each slot's mVoices, which it is swapped
		// with.
		std::vector<CheckpointVoice> mCheckpointRecycle;
		// Snapshots no checkpoint or journal entry owns any more, kept for
		// in-place reuse (see SnapshotFreeList).
		SnapshotFreeList<SourceStateSnapshot> mSourceSnapshotSpares;
		SnapshotFreeList<FilterStateSnapshot> mFilterSnapshotSpares;
		// Next pool slot to write (circular).
		unsigned int mCheckpointWriteIndex;
		// Monotonic capture counter; together with MixCheckpoint::mSerial it
		// decides which pool slots still hold valid data.
		unsigned long long mCheckpointCounter;
		// ###### flutter_soloud local patch (held voice replay) ######
		// Every capture, re-captures in a re-mix included (see
		// MixCheckpoint::mCaptureStamp). Never reset.
		unsigned long long mCheckpointCaptures;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// In-window event journal (see soloud_checkpoint.h): births and deaths
		// that landed after the oldest retained checkpoint, kept sorted by
		// event time. Preallocated with the checkpoint pool; written on
		// API-call threads under the audio mutex, replayed during rollback.
		std::vector<RetroJournalEntry> mRetroJournal;
		// True while a retroactive re-mix is running: visualization updates and
		// death journaling are suppressed (the re-mix reproduces history, it
		// does not create new events). Checkpoint capture still runs, with the
		// ring position derived from the mix clock, so the checkpoint chain
		// incorporates the rewritten timeline.
		bool mRemixing;
		// Handles whose ended-event must not be re-queued when the re-mix
		// reproduces a journaled death (the original dispatch already
		// happened or is in flight and cannot be un-sent).
		handle mRemixSuppressEnded[RETRO_JOURNAL_CAPACITY];
		unsigned int mRemixSuppressEndedCount;
		// Re-mix context saved by retroactiveBegin_internal for
		// retroactiveEnd_internal: ring write head and mix clock before the
		// rollback, the frame the rewrite starts at, and the restored
		// checkpoint's time.
		unsigned long long mRemixWritePos;
		unsigned long long mRemixStartPos;
		time mRemixOldStreamTime;
		time mRemixCheckpointTime;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// The event time the rollback is placed at: the caller's, moved up to
		// the playhead retroactiveBegin_internal read. Never before
		// mRemixCheckpointTime.
		time mRemixEventTime;
		// ###### flutter_soloud local patch (retroactive start) ######
		// The ring frame of that event, and how many frames from there are
		// not heard as the re-mix made them (set by retroactiveEnd_internal;
		// 0 when the event landed where it was placed): the frames the
		// device had already taken when the re-mix was copied into the ring,
		// and the frames of the rewrite's crossfade after them. The device
		// reads the ring without the audio mutex, so it can take the event's
		// frames while the re-mix is being computed.
		unsigned long long mRemixEventPos;
		unsigned int mRemixMissedFrames;
		// The first ring frame the rewrite is expected to write as the re-mix
		// made it. The rewrite starts at the playhead; when that is inside a
		// quantum, its first RETRO_REWRITE_CROSSFADE_FRAMES frames fade in
		// from the old content. A new voice starts here, after the fade, so
		// the fade does not attenuate its attack (set by
		// retroactiveBegin_internal).
		unsigned long long mRemixFirstCleanPos;
		// The voice retroactiveVoiceStart_internal is placing: its slot
		// (VOICE_COUNT when none) and play index. When the device took the
		// frames where the voice starts, the start is rolled back and placed
		// again, which needs the instance. So while this is set, a re-mix in
		// which the voice ends retires it whatever its source (see
		// RetiredVoice::mHeld) without reporting its end; the start reports
		// it once the placement is final.
		unsigned int mRemixHeldSlot;
		unsigned int mRemixHeldPlayIndex;
		// ###### flutter_soloud local patch (retired voices) ######
		// The voices that ended and are kept for a rollback (see
		// RetiredVoice), in no particular order. Only used under the audio
		// mutex.
		RetiredVoice mRetiredVoice[RETRO_RETIRED_CAPACITY];
		unsigned int mRetiredVoiceCount;
		// Flags; see Soloud::FLAGS
		unsigned int mFlags;
		// Global volume. Applied before clipping.
		float mGlobalVolume;
		// ###### flutter_soloud local patch (worklet global volume) ######
		// mGlobalVolume as last written: every write goes through
		// storeGlobalVolume_internal(). The web's getGlobalVolume() reads it
		// without the audio mutex, which an AudioWorklet callback that finds
		// it held outputs a block of silence for.
		std::atomic<float> mGlobalVolumeNow;
		void storeGlobalVolume_internal(float aVolume)
		{
			mGlobalVolume = aVolume;
			mGlobalVolumeNow.store(aVolume, std::memory_order_relaxed);
		}
		// Post-clip scaler. Applied after clipping.
		// ###### flutter_soloud local patch ######
		// Atomic: clip_internal() runs on the audio thread *after*
		// unlockAudioMutex_internal(), so the audio mutex does not order it
		// against setPostClipScaler() -- which flutter_soloud calls from
		// init(), by which point the device is already mixing.
		// ThreadSanitizer reports the bare float as a data race in
		// clip_internal(). Every reader snapshots it once into a local, which
		// is also what the SSE paths need since they take its address.
		std::atomic<float> mPostClipScaler;
		// Current play index. Used to create audio handles.
		unsigned int mPlayIndex;
		// Current sound source index. Used to create sound source IDs.
		unsigned int mAudioSourceID;
		// Fader for the global volume.
		Fader mGlobalVolumeFader;
		// Global stream time, for the global volume fader.
		time mStreamTime;
		// Anchor for the playClocked calls: maps the "physics time" given by
		// the caller to the output sample timeline. A negative
		// mClockedAnchorSample means the anchor has not been set yet.
		time mClockedAnchorTime;
		long long mClockedAnchorSample;
		// Last "physics time" seen by a clocked play call. Used to detect
		// when the caller's clock is restarted (time going backwards).
		time mClockedLastTime;
		// ###### flutter_soloud local patch (clocked play after a stop) ######
		// mClockJumps at the last clocked play call.
		unsigned int mClockedJumps;
		// Global filter
		Filter *mFilter[FILTERS_PER_STREAM];
		// Global filter instance
		FilterInstance *mFilterInstance[FILTERS_PER_STREAM];

		// Approximate volume for channels.
		float mVisualizationChannelVolume[MAX_CHANNELS];
		// Mono-mixed wave data for visualization and for visualization FFT input
		float mVisualizationWaveData[256];
		// FFT output data
		float mFFTData[256];
		// Snapshot of wave data for visualization
		float mWaveData[256];

		// 3d listener position
		float m3dPosition[3];
		// 3d listener look-at
		float m3dAt[3];
		// 3d listener up
		float m3dUp[3];
		// 3d listener velocity
		float m3dVelocity[3];
		// 3d speed of sound (for doppler)
		float m3dSoundSpeed;

		// 3d position of speakers
		float m3dSpeakerPosition[3 * MAX_CHANNELS];

		// Data related to 3d processing, separate from AudioSource so we can do 3d calculations without audio mutex.
		AudioSourceInstance3dData m3dData[VOICE_COUNT];

		// For each voice group, first int is number of ints alocated.
		// ###### flutter_soloud local patch (published voice state) ######
		// Changed with both the audio mutex and mVoiceGroupMutex held (in
		// that order), so code holding either one may read them: the mixer
		// and the locking calls under the audio mutex, the reads that do not
		// take it (isVoiceGroup() and the getters given a group) under
		// mVoiceGroupMutex alone. The audio thread never takes it.
		unsigned int **mVoiceGroup;
		unsigned int mVoiceGroupCount;
		std::mutex mVoiceGroupMutex;

		// ###### flutter_soloud local patch (published voice state) ######
		// See PublishedVoiceState. Slots at or past mPublishedVoiceCount are
		// published empty; it is only touched with the audio mutex held.
		PublishedVoiceState mPublishedVoice[VOICE_COUNT];
		unsigned int mPublishedVoiceCount;
		// mStreamTime when the audio mutex was last released: getEngineTime().
		std::atomic<double> mPublishedEngineTime;
		// mGlobalVolume when the audio mutex was last released:
		// getGlobalVolume(). The mixer writes mGlobalVolume during a fade.
		std::atomic<float> mPublishedGlobalVolume;

		// List of currently active voices
		unsigned int mActiveVoice[VOICE_COUNT];
		// Number of currently active voices
		unsigned int mActiveVoiceCount;
		// Active voices list needs to be recalculated
		bool mActiveVoiceDirty;
	};
};

#endif
