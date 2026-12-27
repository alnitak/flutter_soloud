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

#include "soloud.h"
#include "soloud_timestretch.h"

#ifdef __EMSCRIPTEN__
#include <emscripten/threading.h>
#endif

// Direct voice operations (no mutexes - called from other functions)

namespace SoLoud
{
	result Soloud::setVoiceRelativePlaySpeed_internal(unsigned int aVoice, float aSpeed)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (mVoice[aVoice])
		{
			// ###### flutter_soloud local patch (reverse) ######
			// The sign is the direction, and turns the voice when it is not
			// the one it has. The speed itself stays above 0.
			const result speedCheck = checkSpeed_internal(aVoice, aSpeed, mVoice[aVoice]->mReverse);
			if (speedCheck != SO_NO_ERROR)
				return speedCheck;
			if ((aSpeed < 0) != mVoice[aVoice]->mReverse)
			{
				const result turned = turnVoice_internal(aVoice);
				if (turned != SO_NO_ERROR)
					return turned;
			}
			aSpeed = fabsf(aSpeed);
			// ###### flutter_soloud local patch (time stretch) ######
			// What the time stretch has given and the resampler has not
			// played yet was counted at the old speed: the mixer counts it
			// at the new one (TimeStretch::recountShift()).
			AudioSourceInstance *voice = mVoice[aVoice];
			if (voice->mTimeStretch != NULL && voice->mPreservePitch && voice->mStretches &&
				voice->mDeclickAction != AudioSourceInstance::DECLICK_STARVED)
				voice->mHeardShift += voice->mTimeStretch->recountShift(voice->mSetRelativePlaySpeed,
					aSpeed, unplayedFrames_internal(voice, true));
			voice->mSetRelativePlaySpeed = aSpeed;
			updateVoiceRelativePlaySpeed_internal(aVoice);
		}

		return 0;
	}

	// ###### flutter_soloud local patch (reverse) ######
	result Soloud::checkSpeed_internal(unsigned int aVoice, float &aSpeed, bool aBackwards) const
	{
		if (aSpeed == 0)
			aSpeed = aBackwards ? -AudioSourceInstance::MIN_PLAY_SPEED : AudioSourceInstance::MIN_PLAY_SPEED;
		if (aSpeed > 0)
			return SO_NO_ERROR;
		if (!(aSpeed < 0)) // NaN
			return INVALID_PARAMETER;
		return canReverse_internal(aVoice) ? SO_NO_ERROR : NOT_IMPLEMENTED;
	}

	void Soloud::setVoicePause_internal(unsigned int aVoice, int aPause)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		mActiveVoiceDirty = true;
		if (mVoice[aVoice])
		{
			mVoice[aVoice]->mPauseScheduler.mActive = 0;
			const bool wasPaused =
				(mVoice[aVoice]->mFlags & AudioSourceInstance::PAUSED) != 0;

			if (aPause)
			{
				mVoice[aVoice]->mFlags |= AudioSourceInstance::PAUSED;
				// ###### flutter_soloud local patch (virtual voice fade in) ######
				// What comes next is a resume, with the fade its caller
				// asks for or none.
				mVoice[aVoice]->mLeftMix = false;
				if (!wasPaused)
					mVoiceInactiveCallbackPending = true;
			}
			else
			{
				mVoice[aVoice]->mFlags &= ~AudioSourceInstance::PAUSED;
				// ###### flutter_soloud local patch (declick) ######
				// A pause with a fade left the declick gain at silence, or
				// is still fading to it: this resume has no fade, so the
				// voice is back at full gain at once. A fade in that waits
				// for the resume (set after a seek, by setPauseWithFade(),
				// or when the voice ran out of data) is kept, and so is the
				// fade of a voice that is being stopped.
				AudioSourceInstance *v = mVoice[aVoice];
				const bool fadeInWaits = v->mDeclickSamplesLeft > 0 && v->mDeclickTarget == 1.0f;
				if (v->goesToPause() ||
					(wasPaused && v->mDeclickAction != AudioSourceInstance::DECLICK_STOP && !fadeInWaits))
				{
					v->mDeclickGain = 1.0f;
					v->mDeclickTarget = 1.0f;
					v->mDeclickSamplesLeft = 0;
					v->mDeclickDelaySamples = 0;
					v->mDeclickAction = AudioSourceInstance::DECLICK_NONE;
				}
				// ###### flutter_soloud local patch (retroactive re-mix) ######
				// Unpausing is not journaled, so a rollback to state recorded
				// while the voice was paused would pause it again for good.
				// A voice born paused and unpaused before anything was mixed
				// (Player::play() does exactly that) just has its birth record
				// updated; any other record of the voice is retired.
				voiceStateChanged_internal(aVoice);
			}
		}
	}

	void Soloud::setVoicePan_internal(unsigned int aVoice, float aPan)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (mVoice[aVoice])
		{
			mVoice[aVoice]->mPan = aPan;
			const float angle = (aPan + 1.0f) * 0.7853981633974483f; // M_PI / 4
			const float l = cosf(angle);
			const float r = sinf(angle);
			mVoice[aVoice]->mChannelVolume[0] = l;
			mVoice[aVoice]->mChannelVolume[1] = r;
			if (mVoice[aVoice]->mChannels == 4)
			{
				mVoice[aVoice]->mChannelVolume[2] = l;
				mVoice[aVoice]->mChannelVolume[3] = r;
			}
			if (mVoice[aVoice]->mChannels == 6)
			{
				mVoice[aVoice]->mChannelVolume[2] = 0.7071067811865475f; // 1 / sqrt(2)
				mVoice[aVoice]->mChannelVolume[3] = 1;
				mVoice[aVoice]->mChannelVolume[4] = l;
				mVoice[aVoice]->mChannelVolume[5] = r;
			}
			if (mVoice[aVoice]->mChannels == 8)
			{
				mVoice[aVoice]->mChannelVolume[2] = 0.7071067811865475f; // 1 / sqrt(2)
				mVoice[aVoice]->mChannelVolume[3] = 1;
				mVoice[aVoice]->mChannelVolume[4] = l;
				mVoice[aVoice]->mChannelVolume[5] = r;
				mVoice[aVoice]->mChannelVolume[6] = l;
				mVoice[aVoice]->mChannelVolume[7] = r;
			}
		}
	}

	void Soloud::setVoiceVolume_internal(unsigned int aVoice, float aVolume)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		mActiveVoiceDirty = true;
		if (mVoice[aVoice])
		{
			mVoice[aVoice]->mSetVolume = aVolume;
			updateVoiceVolume_internal(aVoice);
		}
	}

	// ###### flutter_soloud local patch (position of an ended voice) ######
	time Soloud::endedPosition_internal(const AudioSourceInstance *aVoice) const
	{
		time position = aVoice->mStreamPosition;
		// Nothing left to read: the end of the source is where the last read
		// ended. Not hasEnded(), which may look at a source being destroyed.
		if (aVoice->mSourceDrained && aVoice->mBaseSamplerate > 0)
		{
			const time end = (time)aVoice->mSourceSamplePosition / (time)aVoice->mBaseSamplerate;
			if (position > end)
				position = end;
		}
		return position > 0 ? position : 0;
	}

	void Soloud::stopVoice_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		mActiveVoiceDirty = true;
		if (mRemixing && mVoice[aVoice])
		{
			// ###### flutter_soloud local patch (retired voices) ######
			// A voice that had ended and that the rollback put back into
			// the table ends again: its end was reported when it happened,
			// so take it out and nothing else. The voice a retroactive start
			// is placing ends where its new start takes it.
			const int retired = findRetiredVoice_internal(aVoice, mVoice[aVoice]->mPlayIndex);
			if (retired >= 0)
			{
				if (mRetiredVoice[retired].mHeld)
					mRetiredVoice[retired].mEndTime = mStreamTime;
				unresurrectRetiredVoice_internal((unsigned int)retired);
				return;
			}
			// ###### flutter_soloud local patch (retroactive start) ######
			// The voice a retroactive start is placing ended inside the
			// re-mixed window (a sound shorter than the window). Keep the
			// instance, out of the table so that the checkpoints the re-mix
			// captures after its end do not hold it: if the device took the
			// frames where it starts, the start rolls back and places it
			// again. Its end is not reported yet; see
			// retroactiveVoiceStart_internal(), which does that.
			if (aVoice == mRemixHeldSlot &&
				mVoice[aVoice]->mPlayIndex == mRemixHeldPlayIndex)
			{
				AudioSourceInstance *held = mVoice[aVoice];
				if (retireVoice_internal(held, aVoice, mStreamTime, false, true))
				{
					mVoice[aVoice] = 0;
					unsigned int k;
					for (k = 0; k < mMaxActiveVoices; k++)
					{
						if (mResampleDataOwner[k] == held)
							mResampleDataOwner[k] = NULL;
					}
					return;
				}
				// Not expected, as a place is kept for it: it ends like any
				// voice, and the start is not placed again.
				mRemixHeldSlot = VOICE_COUNT;
			}
		}
		if (mVoice[aVoice])
		{
			mVoiceInactiveCallbackPending = true;
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// Journal the death so a later rollback does not resurrect this
			// voice in the rewritten window (no-op when the ring is disabled
			// or a re-mix is in progress -- the re-mix reproduces journaled
			// deaths, it does not create new ones).
			journalDeath_internal(aVoice, mVoice[aVoice]->mPlayIndex);
			// Delete via temporary variable to avoid recursion
			AudioSourceInstance * v = mVoice[aVoice];
			const unsigned int playIndex = v->mPlayIndex;
			mVoice[aVoice] = 0;

			// Clear any resample data channel assigned to this voice
			unsigned int i;
			for (i = 0; i < mMaxActiveVoices; i++)
			{
				if (mResampleDataOwner[i] == v)
				{
					mResampleDataOwner[i] = NULL;
				}
			}

			// Queue rather than call: the audio mutex is held here (see
			// the assert above) and the embedder callback must not run
			// under it. unlockAudioMutex_internal() dispatches these.
			// mEndedVoiceQueue holds VOICE_COUNT entries and a voice can
			// only be queued once per stop, so it cannot overflow.
			if (mEndedVoiceCount < VOICE_COUNT)
			{
				handle endedHandle = (aVoice + 1) | (playIndex << 12);
				mEndedVoiceQueue[mEndedVoiceCount++] = {endedHandle, endedPosition_internal(v)};
			}

			// ###### flutter_soloud local patch (retired voices) ######
			// With the render-ahead ring, keep the instance for a while when
			// its source allows it: an event placed at the playhead mixes
			// again the frames the device has not played yet, and this voice
			// may have to play its end again there. Where it ended: at the
			// mix clock, which is the end of the quantum when the mixer
			// stopped it, or at the stop that cut it inside that quantum.
			time endTime = mStreamTime;
			bool exactEnd = false;
			if (mSamplerate > 0 && v->mStopEngineTime >= 0 &&
				v->mStopEngineTime < endTime &&
				v->mStopEngineTime > endTime - ((time)mBufferSize + 0.5) / (time)mSamplerate)
			{
				endTime = v->mStopEngineTime;
				exactEnd = true;
			}
			if (retireVoice_internal(v, aVoice, endTime, exactEnd, false))
				return;

#ifdef __EMSCRIPTEN__
			// Freeing the instance takes the heap lock, and a contended lock
			// on the AudioWorklet rendering thread lowers to a futex wait,
			// which Emscripten aborts on (futex waits are illegal there).
			// Defer the deletion to the main browser thread; it is drained by
			// unlockAudioMutex_internal() (see mPendingVoiceFree).
			if (!emscripten_is_main_browser_thread() &&
				mPendingVoiceFreeCount < VOICE_COUNT)
			{
				mPendingVoiceFree[mPendingVoiceFreeCount++] = v;
			}
			else
#endif
			delete v;
		}
	}

	void Soloud::updateVoiceRelativePlaySpeed_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		voice->mOverallRelativePlaySpeed = m3dData[aVoice].mDopplerValue * voice->mSetRelativePlaySpeed;
		// ###### flutter_soloud local patch (time stretch) ######
		// While the time stretch gives the speed, the mixer resamples for the
		// Doppler effect only.
		voice->mResampleSpeed = voice->mStretches ? m3dData[aVoice].mDopplerValue
			: voice->mOverallRelativePlaySpeed;
		voice->updateSamplerate_internal();
	}

	void Soloud::updateVoiceVolume_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		mVoice[aVoice]->mOverallVolume = mVoice[aVoice]->mSetVolume * m3dData[aVoice].m3dVolume;
		if (mVoice[aVoice]->mFlags & AudioSourceInstance::PAUSED)
		{
			int i;
			for (i = 0; i < MAX_CHANNELS; i++)
			{
				mVoice[aVoice]->mCurrentChannelVolume[i] = mVoice[aVoice]->mChannelVolume[i] * mVoice[aVoice]->mOverallVolume;
			}
		}
	}
}
