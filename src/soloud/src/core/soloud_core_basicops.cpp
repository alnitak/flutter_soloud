/*
SoLoud audio engine
Copyright (c) 2013-2015 Jari Komppa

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

#include <algorithm>
#include <string.h>
#include "soloud_internal.h"
// ###### flutter_soloud local patch (time stretch) ######
#include "soloud_timestretch.h"
// ###### flutter_soloud local patch (source filters) ######
#include "../../../device_lifecycle_test_hooks.h"

// Core "basic" operations - play, stop, etc

namespace SoLoud
{
	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// The under-mutex body of play(): insert a pre-created instance into a
	// free voice slot and apply the usual initialization. Returns the voice
	// slot, or -1 when no voice is free or aBus is no longer playing (the
	// caller deletes the instance).
	int Soloud::insertVoice_internal(AudioSource &aSound, AudioSourceInstance *aInstance, float aVolume, float aPan, bool aPaused, unsigned int aBus)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// The bus handle was read before the mutex was taken here, and the
		// audio thread may have deleted the bus voice since (a scheduled
		// stop, kill-when-inaudible). Nothing would ever mix a voice routed
		// to it, so it would never end. Checked before finding a free voice,
		// which can stop the oldest one to make room.
		if (aBus != 0 && getVoiceFromHandle_internal(aBus) < 0)
		{
			return -1;
		}
		// ###### flutter_soloud local patch (filter instance allocation) ######
		// Create the filter instances before anything is changed: this runs
		// with the audio mutex held, and a createInstance() that throws
		// (std::bad_alloc) must neither leave the mutex locked in the caller
		// nor a half-initialized voice behind. The failure is reported like
		// "no free voice" (the caller deletes aInstance).
		FilterInstance *filters[FILTERS_PER_STREAM] = {};
		try
		{
			for (int i = 0; i < FILTERS_PER_STREAM; i++)
			{
				// ###### flutter_soloud local patch (source filters) ######
				// The source's filters change under this mutex too, with
				// the voices that play it (addSourceFilter() and the
				// others).
				Filter *filter = aSound.mFilter[i];
				if (filter)
				{
					SOLOUD_TEST_BARRIER(voiceFilterInstancing);
					filters[i] = filter->createInstance();
					// ###### flutter_soloud local patch (filter fade) ######
					// The filter is fading out to be removed: this voice
					// starts without it.
					if (filters[i] && filter->mFadedOut)
					{
						filters[i]->mFadeGain = 0.0f;
						filters[i]->mFadeTarget = 0.0f;
					}
				}
			}
		}
		catch (...)
		{
			for (int i = 0; i < FILTERS_PER_STREAM; i++)
			{
				delete filters[i];
			}
			return -1;
		}
		int ch = findFreeVoice_internal();
		if (ch < 0)
		{
			for (int i = 0; i < FILTERS_PER_STREAM; i++)
			{
				delete filters[i];
			}
			return -1;
		}
		if (!aSound.mAudioSourceID)
		{
			aSound.mAudioSourceID = mAudioSourceID;
			mAudioSourceID++;
		}
		mVoice[ch] = aInstance;
		mVoice[ch]->mAudioSourceID = aSound.mAudioSourceID;
		mVoice[ch]->mBusHandle = aBus;
		mVoice[ch]->init(aSound, mPlayIndex);
		m3dData[ch].init(aSound);

		mPlayIndex++;

		// 20 bits, skip the last one (top bits full = voice group)
		if (mPlayIndex == 0xfffff)
		{
			mPlayIndex = 0;
		}

		if (aPaused)
		{
			mVoice[ch]->mFlags |= AudioSourceInstance::PAUSED;
		}

		setVoicePan_internal(ch, aPan);
		if (aVolume < 0)
		{
			setVoiceVolume_internal(ch, aSound.mVolume);
		}
		else
		{
			setVoiceVolume_internal(ch, aVolume);
		}

		// Fix initial voice volume ramp up
		int i;
		for (i = 0; i < MAX_CHANNELS; i++)
		{
			mVoice[ch]->mCurrentChannelVolume[i] = mVoice[ch]->mChannelVolume[i] * mVoice[ch]->mOverallVolume;
		}

		setVoiceRelativePlaySpeed_internal(ch, 1);

		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			if (filters[i])
			{
				mVoice[ch]->mFilter[i] = filters[i];
			}
		}

		mActiveVoiceDirty = true;
		return ch;
	}

	handle Soloud::play(AudioSource &aSound, float aVolume, float aPan, bool aPaused, unsigned int aBus, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (birth stretch) ######
		if (!BirthStretch::accepts(aPreservePitch))
			return 0;

		if (aSound.mFlags & AudioSource::SINGLE_INSTANCE)
		{
			// Only one instance allowed, stop others
			aSound.stop();
		}

		// Creation of an audio instance may take significant amount of time,
		// so let's not do it inside the audio thread mutex.
		// ###### flutter_soloud local patch (source engine pointer) ######
		bindSourceEngine_internal(*this, aSound);
		SoLoud::AudioSourceInstance *instance = aSound.createInstance();

		// ###### flutter_soloud local patch (birth stretch) ######
		// The stretch of a voice born with its pitch kept is made first,
		// with the mutex released (BirthStretch). What the voice does not
		// take goes once the mutex is released again.
		BirthStretch birth(aPreservePitch);
		if (!lockAudioMutexForBirth_internal(birth, aSound, instance))
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		int ch = insertVoice_internal(aSound, instance, aVolume, aPan, aPaused, aBus);
		if (ch < 0)
		{
			// ###### flutter_soloud local patch (per-bus visualization) ######
			// Delete under the mutex like every other voice deletion: a
			// BusInstance clears Bus::mInstance in its destructor.
			delete instance;
			unlockAudioMutex_internal();
			// Return the invalid-handle sentinel, not an error enum. Handles
			// are encoded as (voice + 1) | (playIndex << 12), so the old
			// UNKNOWN_ERROR (7) is a legal encoding: voice slot 6 with play
			// index 0. mPlayIndex wraps at 0xfffff, so once it comes back
			// around while slots 0..5 are busy, a live voice really does own
			// handle 7 and a failure became indistinguishable from it --
			// isValidVoiceHandle() included. Callers then operated on an
			// unrelated voice. 0 can never encode a voice and is already what
			// getHandleFromVoice_internal() and Bus::play() return on failure.
			return 0;
		}
		handle h = getHandleFromVoice_internal(ch);
		// ###### flutter_soloud local patch (birth stretch) ######
		// Before the voice is placed and its birth recorded: a rollback of
		// the ring plays it with its stretch from its first sample.
		installBirthStretch_internal(birth, ch);

		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// With the render-ahead ring enabled, try to move the voice's start
		// into the rendered-but-unplayed window (roll back, replay the
		// journal, re-mix) so it becomes audible from the playhead on instead
		// of from the next quantum. Paused voices make no sound and keep the
		// legacy placement. Either way the birth is journaled so later
		// rollbacks can replay it.
		if (mRenderRing.isInited())
		{
			if (aPaused ||
				!retroactiveVoiceStart_internal(ch, playheadTimeLocked_internal(), aSound))
			{
				journalBirth_internal(ch,
					mStreamTime + (time)mVoice[ch]->mDelaySamples / (time)mSamplerate);
			}
		}

		unlockAudioMutex_internal();
		return h;
	}

	unsigned int Soloud::getClockedDelaySamples(time aSoundTime)
	{
		lockAudioMutex_internal();
		unsigned int r = getClockedDelaySamplesLocked_internal(aSoundTime);
		unlockAudioMutex_internal();
		return r;
	}

	// ###### flutter_soloud local patch (clocked play at a start) ######
	long long Soloud::setClockedAnchor_internal(time aSoundTime, long long aNow)
	{
		// The anchor leads by two output buffers: a voice can only be delayed,
		// never advanced, so the effective scheduling slack of a clocked call
		// is (lead - (elapsed % bufferSize)) which, with a lead of one buffer,
		// would shrink to ~0 at unlucky phases of the schedule. A lead of two
		// buffers guarantees at least one full buffer of slack at any phase,
		// absorbing the jitter of the caller's clock, so that subsequent
		// clocked plays can land exactly on their scheduled time.
		long long lead = 2 * (long long)mBufferSize;
		// A device that starts takes what fills its own buffers at once, and
		// the audio clock gets ahead of the caller's by as much: that comes out
		// of the slack.
		if (mBackendFillFunc != NULL)
			lead = std::max(lead, (long long)mBufferSize + (long long)mBackendFillFunc(this));
		mClockGain.store(0, std::memory_order_release);
		mClockedAnchorTime = aSoundTime;
		mClockedAnchorSample = aNow + lead;
		return lead;
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// Body of getClockedDelaySamples with the audio mutex already held by the
	// caller (the ring-aware playClocked path does the whole operation in one
	// hold, and the native mutex is not recursive).
	unsigned int Soloud::getClockedDelaySamplesLocked_internal(time aSoundTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// A voice's delay starts counting down from the first sample of the
		// next output buffer. Since the audio mutex is held by the audio
		// thread while a buffer is being mixed, that position is exactly
		// mStreamTime (advanced at the start of every mix).
		long long now = (long long)floor(mStreamTime * mSamplerate + 0.5);
		long long delay = 0;
		// Detect the caller's clock being restarted (time going backwards).
		bool restarted = aSoundTime < mClockedLastTime - 0.001;
		mClockedLastTime = aSoundTime;
		// ###### flutter_soloud local patch (clocked play after a stop) ######
		// The device has stopped since the last call, when idle, by the app or
		// by the system: the audio clock stood still meanwhile. From the old
		// anchor this sound, and every one after it, would come late by as
		// long as the device was stopped.
		const unsigned int jumps = mClockJumps.load(std::memory_order_acquire);
		const bool jumped = jumps != mClockedJumps;
		mClockedJumps = jumps;
		if (mClockedAnchorSample < 0 || restarted || jumped)
		{
			// First clocked play (or one of the clocks was restarted):
			// anchor the caller's clock to the audio clock.
			delay = setClockedAnchor_internal(aSoundTime, now);
		}
		else
		{
			// flutter_soloud: an offset out of the range of long long (or a
			// NaN) is a jump like any other; converting it is undefined.
			const double offset =
				floor((aSoundTime - mClockedAnchorTime) * mSamplerate + 0.5);
			const bool offsetInRange = offset > -1e15 && offset < 1e15;
			if (offsetInRange)
				delay = mClockedAnchorSample + (long long)offset - now;
			if (!offsetInRange ||
				delay < -2 * (long long)mSamplerate ||
				delay > 2 * (long long)mSamplerate)
			{
				// The caller's clock jumped (eg the app was paused):
				// re-anchor instead of delaying by an absurd amount.
				delay = setClockedAnchor_internal(aSoundTime, now);
			}
			// ###### flutter_soloud local patch (clocked play at a start) ######
			// The device took more than expected when it started: the anchor
			// leaves less slack than it should, for this sound and for the
			// ones to come.
			if (delay < 0)
			{
				const int gain = mClockGain.exchange(0, std::memory_order_acq_rel);
				mClockedAnchorSample += gain;
				delay += gain;
			}
			if (delay < 0)
			{
				// The scheduled time is already in the past: play as soon
				// as possible.
				delay = 0;
			}
		}
		return (unsigned int)delay;
	}

	void Soloud::resetClockedAnchor()
	{
		lockAudioMutex_internal();
		mClockedAnchorTime = 0;
		mClockedAnchorSample = -1;
		mClockedLastTime = 0;
		unlockAudioMutex_internal();
	}

	// ###### flutter_soloud local patch (repeating voice) ######
	// Checks a play call that asks for a repetition (aRepeatEvery > 0).
	// Returns false when aSound cannot repeat at that period, in which case
	// the call plays nothing. A repeating voice plays until it is stopped, so
	// it does not loop.
	bool Soloud::checkRepeat_internal(AudioSource &aSound, time aRepeatEvery, float aScale, bool &aLooping)
	{
		if (!(aRepeatEvery > 0))
			return true;
		aLooping = false;
		return aSound.checkRepeat(aRepeatEvery, aScale > 0.0f ? aScale : 1.0f) == SO_NO_ERROR;
	}

	// Makes a voice that has just been created, and is still paused, repeat
	// every aRepeatEvery seconds (0 leaves it alone). The voice has its play
	// speed by now, which the period is measured at. Returns false, with the
	// voice stopped, if its source refuses.
	bool Soloud::setVoiceRepeat_internal(unsigned int aVoice, time aRepeatEvery)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!(aRepeatEvery > 0))
			return true;
		if (mVoice[aVoice] && mVoice[aVoice]->setRepeat(aRepeatEvery) == SO_NO_ERROR)
			return true;
		stopVoice_internal(aVoice);
		return false;
	}

	// ###### flutter_soloud local patch (reverse) ######
	bool Soloud::checkReverse_internal(AudioSource &aSound, float aScale, time aRepeatEvery, const PreservePitchRequest *aPreservePitch)
	{
		return !(aScale < 0) || (!(aRepeatEvery > 0) && aPreservePitch == NULL &&
			aSound.checkReverse() == SO_NO_ERROR);
	}

	// ###### flutter_soloud local patch (reverse) ######
	bool Soloud::setVoiceBackwards_internal(unsigned int aVoice, float aScale)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!(aScale < 0) || startReversed_internal(aVoice) == SO_NO_ERROR)
			return true;
		stopVoice_internal(aVoice);
		return false;
	}

	handle Soloud::playClocked(time aSoundTime, AudioSource &aSound, float aVolume, float aPan, unsigned int aBus, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (birth stretch) ######
		if (!BirthStretch::accepts(aPreservePitch))
			return 0;
		// ###### flutter_soloud local patch (repeating voice) ######
		if (!checkRepeat_internal(aSound, aRepeatEvery, aScale, aLooping))
			return 0;
		// ###### flutter_soloud local patch (reverse) ######
		if (!checkReverse_internal(aSound, aScale, aRepeatEvery, aPreservePitch))
			return 0;

		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// With the render-ahead ring enabled, do the whole operation in one
		// audio-mutex hold (the native mutex is not recursive) so the journaled
		// birth captures the final configuration. The clocked anchor's lead
		// keeps clocked starts at or beyond the write head, so there is no
		// retroactive attempt here.
		if (isRenderAheadEnabled() && mRenderRing.isInited())
		{
			if (aSound.mFlags & AudioSource::SINGLE_INSTANCE)
			{
				aSound.stop();
			}
			// ###### flutter_soloud local patch (source engine pointer) ######
			bindSourceEngine_internal(*this, aSound);
			SoLoud::AudioSourceInstance *instance = aSound.createInstance();
			// ###### flutter_soloud local patch (birth stretch) ######
			// The stretch of a voice born with its pitch kept is made first,
			// with the mutex released (BirthStretch). What the voice does not
			// take goes once the mutex is released again.
			BirthStretch birth(aPreservePitch);
			if (!lockAudioMutexForBirth_internal(birth, aSound, instance))
			{
				delete instance;
				unlockAudioMutex_internal();
				return 0;
			}
			int ch = insertVoice_internal(aSound, instance, aVolume, aPan, 1, aBus);
			if (ch < 0)
			{
				// Under the mutex, as in play().
				delete instance;
				unlockAudioMutex_internal();
				return 0;
			}
			handle h = getHandleFromVoice_internal(ch);
			if (aScale != 1.0f && aScale != 0.0f)
			{
				setVoiceRelativePlaySpeed_internal(ch, fabsf(aScale));
			}
			if (!setVoiceRepeat_internal(ch, aRepeatEvery))
			{
				unlockAudioMutex_internal();
				return 0;
			}
			if (aLooping)
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::LOOPING;
				if (aLoopPoint > 0.0)
				{
					mVoice[ch]->mLoopPoint = aLoopPoint;
				}
				if (aLoopEndPoint > aLoopPoint)
				{
					mVoice[ch]->mLoopEndPoint = aLoopEndPoint;
				}
				if (aLoopStartOffset >= 0)
				{
					mVoice[ch]->mLoopStartFrame = aLoopStartOffset;
				}
				if (aLoopEndOffset >= 0)
				{
					mVoice[ch]->mLoopEndFrame = aLoopEndOffset;
				}
			}
			// ###### flutter_soloud local patch (reverse) ######
			if (!setVoiceBackwards_internal(ch, aScale))
			{
				unlockAudioMutex_internal();
				return 0;
			}
			// ###### flutter_soloud local patch (birth stretch) ######
			// Once it has its speed and its repetition (a voice that may not
			// repeat is not made), before its birth is recorded.
			installBirthStretch_internal(birth, ch);
			unsigned int delay = getClockedDelaySamplesLocked_internal(aSoundTime);
			mVoice[ch]->mDelaySamples = delay;
			setVoicePause_internal(ch, 0);
			journalBirth_internal(ch, mStreamTime + (time)delay / (time)mSamplerate);
			unlockAudioMutex_internal();
			return h;
		}

		handle h = play(aSound, aVolume, aPan, 1, aBus, aPreservePitch);
		// No voice was allocated: don't delay/unpause anything.
		if (h == 0)
			return 0;
		if (aScale != 1.0f && aScale != 0.0f)
		{
			setRelativePlaySpeed(h, fabsf(aScale));
		}
		if (aRepeatEvery > 0)
		{
			// The voice is still paused, so it has not been mixed yet.
			lockAudioMutex_internal();
			int ch = getVoiceFromHandle_internal(h);
			const bool repeats = ch >= 0 && setVoiceRepeat_internal(ch, aRepeatEvery);
			unlockAudioMutex_internal();
			if (!repeats)
				return 0;
		}
		if (aLooping)
		{
			if (aLoopStartOffset >= 0 || aLoopEndOffset >= 0)
			{
				lockAudioMutex_internal();
				int ch = getVoiceFromHandle_internal(h);
				if (ch >= 0)
				{
					if (aLoopStartOffset >= 0) mVoice[ch]->mLoopStartFrame = aLoopStartOffset;
					if (aLoopEndOffset >= 0) mVoice[ch]->mLoopEndFrame = aLoopEndOffset;
				}
				unlockAudioMutex_internal();
			}
			else
			{
				setLoopPoint(h, aLoopPoint);
				setLoopEndPoint(h, aLoopEndPoint);
			}
			setLooping(h, 1);
		}
		// ###### flutter_soloud local patch (reverse) ######
		if (aScale < 0 && startReversed(h) != SO_NO_ERROR)
		{
			stop(h);
			return 0;
		}
		setDelaySamples(h, getClockedDelaySamples(aSoundTime));
		setPause(h, 0);
		return h;
	}

	time Soloud::getEngineTime()
	{
		// ###### flutter_soloud local patch (published voice state) ######
		// mStreamTime as it was when the audio mutex was last released (see
		// PublishedVoiceState).
#if SOLOUD_PUBLISHED_VOICE_STATE
		return mPublishedEngineTime.load(std::memory_order_acquire);
#else
		lockAudioMutex_internal();
		time t = mStreamTime;
		unlockAudioMutex_internal();
		return t;
#endif
	}

	unsigned int Soloud::getScheduledDelaySamples(time aEngineTime)
	{
		lockAudioMutex_internal();
		unsigned int r = getScheduledDelaySamplesLocked_internal(aEngineTime);
		unlockAudioMutex_internal();
		return r;
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// Body of getScheduledDelaySamples with the audio mutex already held by
	// the caller (the ring-aware playScheduled path does the whole operation
	// in one hold, and the native mutex is not recursive).
	unsigned int Soloud::getScheduledDelaySamplesLocked_internal(time aEngineTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// A voice's delay starts counting down from the first sample of the
		// next output buffer, whose position is exactly mStreamTime (see
		// getClockedDelaySamples). Unlike the clocked variant there is no
		// anchor and no re-anchor guard: the given time is already on the
		// engine's own clock, so sounds can be scheduled arbitrarily far
		// in the future.
		// flutter_soloud: clamped in floating point, because converting a
		// NaN or out-of-range value to an integer is undefined.
		const double delay = floor((aEngineTime - mStreamTime) * mSamplerate + 0.5);
		if (!(delay > 0))
		{
			// The scheduled time is already in the past (or NaN): play as
			// soon as possible.
			return 0;
		}
		if (delay >= 4294967295.0)
			return 0xFFFFFFFFu;
		return (unsigned int)delay;
	}

	handle Soloud::playScheduled(time aEngineTime, AudioSource &aSound, float aVolume, float aPan, unsigned int aBus, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, time aFadeIn, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (birth stretch) ######
		if (!BirthStretch::accepts(aPreservePitch))
			return 0;
		// ###### flutter_soloud local patch (repeating voice) ######
		if (!checkRepeat_internal(aSound, aRepeatEvery, aScale, aLooping))
			return 0;
		// ###### flutter_soloud local patch (reverse) ######
		if (!checkReverse_internal(aSound, aScale, aRepeatEvery, aPreservePitch))
			return 0;

		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// With the render-ahead ring enabled, do the whole operation in one
		// audio-mutex hold: insert paused, then either roll back and re-mix
		// (aEngineTime inside the rendered-but-unplayed window) or apply the
		// legacy delay placement.
		if (isRenderAheadEnabled() && mRenderRing.isInited())
		{
			if (aSound.mFlags & AudioSource::SINGLE_INSTANCE)
			{
				aSound.stop();
			}
			// ###### flutter_soloud local patch (source engine pointer) ######
			bindSourceEngine_internal(*this, aSound);
			SoLoud::AudioSourceInstance *instance = aSound.createInstance();
			// ###### flutter_soloud local patch (birth stretch) ######
			// The stretch of a voice born with its pitch kept is made first,
			// with the mutex released (BirthStretch). What the voice does not
			// take goes once the mutex is released again.
			BirthStretch birth(aPreservePitch);
			if (!lockAudioMutexForBirth_internal(birth, aSound, instance))
			{
				delete instance;
				unlockAudioMutex_internal();
				return 0;
			}
			int ch = insertVoice_internal(aSound, instance, aVolume, aPan, 1, aBus);
			if (ch < 0)
			{
				// Under the mutex, as in play().
				delete instance;
				unlockAudioMutex_internal();
				return 0;
			}
			handle h = getHandleFromVoice_internal(ch);
			if (aScale != 1.0f && aScale != 0.0f)
			{
				setVoiceRelativePlaySpeed_internal(ch, fabsf(aScale));
			}
			if (!setVoiceRepeat_internal(ch, aRepeatEvery))
			{
				unlockAudioMutex_internal();
				return 0;
			}
			if (aLooping)
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::LOOPING;
				if (aLoopPoint > 0.0)
				{
					mVoice[ch]->mLoopPoint = aLoopPoint;
				}
				if (aLoopEndPoint > aLoopPoint)
				{
					mVoice[ch]->mLoopEndPoint = aLoopEndPoint;
				}
				if (aLoopStartOffset >= 0)
				{
					mVoice[ch]->mLoopStartFrame = aLoopStartOffset;
				}
				if (aLoopEndOffset >= 0)
				{
					mVoice[ch]->mLoopEndFrame = aLoopEndOffset;
				}
			}
			// ###### flutter_soloud local patch (reverse) ######
			if (!setVoiceBackwards_internal(ch, aScale))
			{
				unlockAudioMutex_internal();
				return 0;
			}
			// ###### flutter_soloud local patch (birth stretch) ######
			// As in playClocked(): before the start is placed.
			installBirthStretch_internal(birth, ch);
			// ###### flutter_soloud local patch (fade in) ######
			armFadeIn_internal(ch, aFadeIn);
			if (!retroactiveVoiceStart_internal(ch, aEngineTime, aSound))
			{
				unsigned int delay = getScheduledDelaySamplesLocked_internal(aEngineTime);
				mVoice[ch]->mDelaySamples = delay;
				setVoicePause_internal(ch, 0);
				journalBirth_internal(ch, mStreamTime + (time)delay / (time)mSamplerate);
			}
			unlockAudioMutex_internal();
			return h;
		}

		handle h = play(aSound, aVolume, aPan, 1, aBus, aPreservePitch);
		// No voice was allocated: don't delay/unpause anything.
		if (h == 0)
			return 0;
		if (aScale != 1.0f && aScale != 0.0f)
		{
			setRelativePlaySpeed(h, fabsf(aScale));
		}
		if (aRepeatEvery > 0)
		{
			// The voice is still paused, so it has not been mixed yet.
			lockAudioMutex_internal();
			int ch = getVoiceFromHandle_internal(h);
			const bool repeats = ch >= 0 && setVoiceRepeat_internal(ch, aRepeatEvery);
			unlockAudioMutex_internal();
			if (!repeats)
				return 0;
		}
		if (aLooping)
		{
			if (aLoopStartOffset >= 0 || aLoopEndOffset >= 0)
			{
				lockAudioMutex_internal();
				int ch = getVoiceFromHandle_internal(h);
				if (ch >= 0)
				{
					if (aLoopStartOffset >= 0) mVoice[ch]->mLoopStartFrame = aLoopStartOffset;
					if (aLoopEndOffset >= 0) mVoice[ch]->mLoopEndFrame = aLoopEndOffset;
				}
				unlockAudioMutex_internal();
			}
			else
			{
				setLoopPoint(h, aLoopPoint);
				setLoopEndPoint(h, aLoopEndPoint);
			}
			setLooping(h, 1);
		}
		// ###### flutter_soloud local patch (reverse) ######
		if (aScale < 0 && startReversed(h) != SO_NO_ERROR)
		{
			stop(h);
			return 0;
		}
		setDelaySamples(h, getScheduledDelaySamples(aEngineTime));
		// ###### flutter_soloud local patch (fade in) ######
		// The voice is paused: its fade in waits for its first sample.
		if (aFadeIn > 0)
			fadeIn(h, aFadeIn);
		setPause(h, 0);
		return h;
	}

	handle Soloud::playBackground(AudioSource &aSound, float aVolume, bool aPaused, unsigned int aBus)
	{
		handle h = play(aSound, aVolume, 0.0f, aPaused, aBus);
		setPanAbsolute(h, 1.0f, 1.0f);
		return h;
	}

	result Soloud::seek(handle aVoiceHandle, time aSeconds)
	{
		result res = SO_NO_ERROR;
		result singleres = SO_NO_ERROR;
		const bool group = (aVoiceHandle & 0xfffff000) == 0xfffff000;
		bool found = false;
		FOR_ALL_VOICES_PRE
			found = true;
			// ###### flutter_soloud local patch (filter tail) ######
			// In the fade that ends it once its source has (see
			// endVoice_internal()), a voice has ended: moved, it would play
			// the new position for the rest of that fade and stop there. One
			// that a caller is stopping with more than that left is moved. In
			// a group it is one voice less to move, as once it is gone.
			const bool ended = mVoice[ch]->mDeclickAction == AudioSourceInstance::DECLICK_STOP &&
				(time)mVoice[ch]->mDeclickSamplesLeft <= floor(AudioSourceInstance::GAP_FADE_TIME * (time)mSamplerate + 0.5) &&
				mVoice[ch]->hasEnded();
			// ###### flutter_soloud local patch (scratch) ######
			const bool scratched = mVoice[ch]->isScratched();
			singleres = scratched ? seekDisc_internal(ch, aSeconds) :
				ended ? (result)INVALID_PARAMETER :
				mVoice[ch]->seek(aSeconds, mScratch.mData, mScratchSize);
		if (singleres == SO_NO_ERROR && !scratched)
		{
			// flutter_soloud: clamped before the conversion, which is
			// undefined for a negative, huge or NaN value.
			const double samplePosition =
				floor(aSeconds * mVoice[ch]->mBaseSamplerate);
			mVoice[ch]->mSourceSamplePosition =
				!(samplePosition > 0) ? 0
				: samplePosition >= 18446744073709549568.0 ? UINT64_MAX
				: (uint64_t)samplePosition;
			// ###### flutter_soloud local patch (reverse) ######
			// Backwards, this is how many frames are left: the same as the
			// source has, which takes the nearest one.
			if (mVoice[ch]->mReverse)
			{
				const uint64_t frames = mVoice[ch]->sourceFrames();
				const double nearest = floor(aSeconds * mVoice[ch]->mBaseSamplerate + 0.5);
				mVoice[ch]->mSourceSamplePosition =
					!(nearest > 0) ? 0
					: nearest >= (double)frames ? frames
					: (uint64_t)nearest;
			}
			// ###### flutter_soloud local patch (seek drops the block) ######
			// The rest of the block the mixer has read is audio from
			// before the seek.
			dropResampleBlock_internal(mVoice[ch]);
			// ###### flutter_soloud local patch (seek drops the delay) ######
			// So is what the voice's filters hold.
			for (unsigned int slot = 0; slot < FILTERS_PER_STREAM; slot++)
				if (mVoice[ch]->mFilter[slot])
					mVoice[ch]->mFilter[slot]->dropDelayedAudio();
			// ###### flutter_soloud local patch (time stretch) ######
			// And what the time stretch holds, and what it was to move
			// the position by.
			if (mVoice[ch]->mTimeStretch)
				mVoice[ch]->mTimeStretch->reset();
			mVoice[ch]->mHeardShift = 0;
			mVoice[ch]->mHeardCarry = 0;
			mVoice[ch]->mWraps = 0;
		}
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// A rollback restores the source position from before the seek.
		if (!ended || scratched)
			voiceStateChanged_internal(ch);
		if (singleres != SO_NO_ERROR && !(ended && group))
			res = singleres;
		FOR_ALL_VOICES_POST
		// ###### flutter_soloud local patch (seek of an ended voice) ######
		// A voice can end in the very block this has waited for, after its
		// caller found it alive. The voices of a group may all have ended.
		if (!found && !group)
			res = INVALID_PARAMETER;
		return res;
	}


	void Soloud::stop(handle aVoiceHandle)
	{
		FOR_ALL_VOICES_PRE
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// With the render-ahead ring, try to stop the voice at the
			// playhead (silencing the not-yet-played tail) before falling
			// back to an immediate stop at the next quantum.
			if (!retroactiveStopVoiceAt_internal(ch, playheadTimeLocked_internal()))
				stopVoice_internal(ch);
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (repeating voice) ######
	void Soloud::stopRepeating(handle aVoiceHandle)
	{
		// The stop is a position on the timeline of the voice, kept outside
		// the source snapshot, so a rollback of the render-ahead ring mixes
		// the same passes again: nothing to journal.
		FOR_ALL_VOICES_PRE
			mVoice[ch]->stopRepeat();
		FOR_ALL_VOICES_POST
	}

	void Soloud::stopAudioSource(AudioSource &aSound)
	{
		// ###### flutter_soloud local patch (source id under the mutex) ######
		// The first play of the source sets its id, with the audio mutex
		// held, and may be running on another thread: read it under the
		// mutex too.
		lockAudioMutex_internal();
		if (aSound.mAudioSourceID)
		{
			int i;
			for (i = 0; i < (signed)mHighestVoice; i++)
			{
				if (mVoice[i] && mVoice[i]->mAudioSourceID == aSound.mAudioSourceID)
				{
					stopVoice_internal(i);
				}
				else if (mVoice[i])
				{
					// ###### flutter_soloud local patch (queued source lifetime) ######
					// Instances waiting in a Queue read their source too.
					mVoice[i]->stopChildAudioSource_internal(aSound.mAudioSourceID);
				}
			}
			// ###### flutter_soloud local patch (retired voices) ######
			// The instances kept after their voice ended read the source
			// too, and the source may be destroyed next.
			releaseRetiredVoicesOfSource_internal(aSound.mAudioSourceID);
		}
		unlockAudioMutex_internal();
	}

	void Soloud::stopAll()
	{
		int i;
		lockAudioMutex_internal();
		for (i = 0; i < (signed)mHighestVoice; i++)
		{
			stopVoice_internal(i);
		}
		unlockAudioMutex_internal();
	}

	int Soloud::countAudioSource(AudioSource &aSound)
	{
		int count = 0;
		if (aSound.mAudioSourceID)
		{
			lockAudioMutex_internal();

			int i;
			for (i = 0; i < (signed)mHighestVoice; i++)
			{
				if (mVoice[i] && mVoice[i]->mAudioSourceID == aSound.mAudioSourceID)
				{
					count++;
				}
			}
			unlockAudioMutex_internal();
		}
		return count;
	}

}
