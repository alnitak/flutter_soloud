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

#include "soloud_internal.h"
// ###### flutter_soloud local patch (time stretch) ######
#include "soloud_timestretch.h"
#include <new>
// ###### flutter_soloud local patch (voice limit allocation) ######
#include <memory>
#include <utility>

// Setters - set various bits of SoLoud state

namespace SoLoud
{
	void Soloud::setPostClipScaler(float aScaler)
	{
		mPostClipScaler.store(aScaler, std::memory_order_release);
	}

	void Soloud::setMainResampler(unsigned int aResampler)
	{
		if (aResampler <= RESAMPLER_CATMULLROM)
			mResampler = aResampler;
	}

	void Soloud::setGlobalVolume(float aVolume)
	{
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// The mixer reads both under the audio mutex, and checkpoints restore
		// them.
		lockAudioMutex_internal();
		mGlobalVolumeFader.mActive = 0;
		// ###### flutter_soloud local patch (worklet global volume) ######
		storeGlobalVolume_internal(aVolume);
		engineStateChanged_internal();
		unlockAudioMutex_internal();
	}		

	result Soloud::setRelativePlaySpeed(handle aVoiceHandle, float aSpeed)
	{
		result retVal = 0;
		FOR_ALL_VOICES_PRE
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_SPEED, aSpeed, 0, playheadTimeLocked_internal()))
			{
				mVoice[ch]->mRelativePlaySpeedFader.mActive = 0;
				retVal = setVoiceRelativePlaySpeed_internal(ch, aSpeed);
				if (retVal == SO_NO_ERROR)
					journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_SPEED, aSpeed, mStreamTime, 0);
			}
			FOR_ALL_VOICES_POST
		return retVal;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	// A bus mixes other voices, and a source that writes into the mix
	// directly places its audio from the voice's rate: neither can be
	// stretched.
	static bool canStretch(const AudioSourceInstance *aVoice)
	{
		return !aVoice->mIsBus &&
			!(aVoice->mFlags & AudioSourceInstance::REALTIME_DIRECT);
	}

	// ###### flutter_soloud local patch (time stretch) ######
	result Soloud::setPreservePitch(handle aVoiceHandle, bool aPreserve)
	{
		if (aVoiceHandle == 0)
			return INVALID_PARAMETER;
		// One voice at a time, as a time stretch is allocated with the audio
		// mutex released. Meanwhile the group may change (a voice that has
		// ended leaves it): its members are copied first.
		handle members[VOICE_COUNT];
		unsigned int count = 0;
		lockAudioMutex_internal();
		const handle *group = voiceGroupHandleToArray_internal(aVoiceHandle);
		const bool inGroup = group != NULL;
		while (inGroup && count < VOICE_COUNT && group[count] != 0)
		{
			members[count] = group[count];
			count++;
		}
		unlockAudioMutex_internal();
		if (!inGroup)
			return setVoicePreservePitch_internal(aVoiceHandle, aPreserve);
		result res = SO_NO_ERROR;
		unsigned int i;
		for (i = 0; i < count; i++)
		{
			const result r = setVoicePreservePitch_internal(members[i], aPreserve);
			// A voice of the group that has ended meanwhile is no error.
			if (r != SO_NO_ERROR && r != INVALID_PARAMETER)
				res = r;
		}
		return res;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	result Soloud::enableTimeStretch_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		TimeStretch *stretch = voice->mTimeStretch;
		if (stretch == NULL || !canStretch(voice))
			return NOT_IMPLEMENTED;
		// A stretch still giving what it held since it was turned off goes
		// on from there. An empty one starts again with the voice's format.
		const bool stretches = stretch->isEmpty()
			? stretch->configure(voice->mBaseSamplerate, voice->mChannels)
			: stretch->isConfigured();
		const bool fromData = voice->takesFormatFromData();
		if (!stretches && !fromData)
			return NOT_IMPLEMENTED;
		voice->mPreservePitch = true;
		voice->mStretches = stretches;
		// A source that takes its format from its data may not know it yet:
		// the stretch takes it from the first read.
		voice->mStretchFormatPending = !stretches;
		updateVoiceRelativePlaySpeed_internal(aVoice);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		voiceStateChanged_internal(aVoice);
		return SO_NO_ERROR;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	result Soloud::setVoicePreservePitch_internal(handle aVoiceHandle, bool aPreserve)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch < 0)
		{
			unlockAudioMutex_internal();
			return INVALID_PARAMETER;
		}
		AudioSourceInstance *voice = mVoice[ch];
		if (!aPreserve)
		{
			// The resampler applies the speed again at once. The stretch
			// gives what it holds, as it is, and is kept for the voice.
			if (voice->mPreservePitch)
			{
				voice->mPreservePitch = false;
				voice->mStretches = false;
				voice->mStretchFormatPending = false;
				updateVoiceRelativePlaySpeed_internal(ch);
				// ###### flutter_soloud local patch (retroactive re-mix) ######
				voiceStateChanged_internal(ch);
			}
			unlockAudioMutex_internal();
			return SO_NO_ERROR;
		}
		if (!canStretch(voice))
		{
			unlockAudioMutex_internal();
			return NOT_IMPLEMENTED;
		}
		if (voice->mPreservePitch)
		{
			const bool works = voice->mStretches || voice->mStretchFormatPending;
			unlockAudioMutex_internal();
			return works ? SO_NO_ERROR : NOT_IMPLEMENTED;
		}
		if (voice->mTimeStretch != NULL)
		{
			const result r = enableTimeStretch_internal(ch);
			unlockAudioMutex_internal();
			return r;
		}
		// A source that takes its format from its data can change it while
		// it plays: its stretch fits any supported format.
		const bool fromData = voice->takesFormatFromData();
		const float samplerate = voice->mBaseSamplerate;
		const unsigned int channels = voice->mChannels;
		unlockAudioMutex_internal();

		if (!fromData && !TimeStretch::supports(samplerate, channels))
			return NOT_IMPLEMENTED;
		TimeStretch *stretch = new (std::nothrow) TimeStretch();
		if (stretch == NULL)
			return OUT_OF_MEMORY;
		const result allocated = fromData
			? stretch->init((float)TimeStretch::MAX_SAMPLERATE, MAX_CHANNELS)
			: stretch->init(samplerate, channels);
		if (allocated != SO_NO_ERROR)
		{
			delete stretch;
			return allocated;
		}

		result res = SO_NO_ERROR;
		lockAudioMutex_internal();
		ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch < 0)
		{
			res = INVALID_PARAMETER;
		}
		else
		{
			voice = mVoice[ch];
			// Another call may have given the voice a stretch meanwhile.
			if (voice->mTimeStretch == NULL && canStretch(voice))
			{
				voice->mTimeStretch = stretch;
				stretch = NULL;
			}
			if (voice->mPreservePitch)
				res = voice->mStretches || voice->mStretchFormatPending ? SO_NO_ERROR : NOT_IMPLEMENTED;
			else
				res = enableTimeStretch_internal(ch);
		}
		unlockAudioMutex_internal();
		delete stretch;
		return res;
	}

	void Soloud::setSamplerate(handle aVoiceHandle, float aSamplerate)
	{
		FOR_ALL_VOICES_PRE
			mVoice[ch]->mBaseSamplerate = aSamplerate;
			updateVoiceRelativePlaySpeed_internal(ch);
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setPause(handle aVoiceHandle, bool aPause)
	{
		FOR_ALL_VOICES_PRE
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// Retroactive only for pausing; unpausing keeps legacy placement.
			if (!aPause ||
				!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_PAUSE, 1.0f, 0, playheadTimeLocked_internal()))
			{
				setVoicePause_internal(ch, aPause);
				if (aPause)
					journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_PAUSE, 1.0f, mStreamTime, 0);
			}
		FOR_ALL_VOICES_POST
	}

	result Soloud::setMaxActiveVoiceCount(unsigned int aVoiceCount)
	{
		if (aVoiceCount == 0 || aVoiceCount >= VOICE_COUNT)
			return INVALID_PARAMETER;
		lockAudioMutex_internal();
		if (aVoiceCount == mMaxActiveVoices && mResampleData != NULL && mResampleDataOwner != NULL)
		{
			unlockAudioMutex_internal();
			return SO_NO_ERROR;
		}
		// ###### flutter_soloud local patch (voice limit allocation) ######
		// Prepare the replacement without disturbing live resampler pointers.
		// The buffer can be tens of MB, so allocate it outside the audio lock.
		unlockAudioMutex_internal();
		std::unique_ptr<float *[]> data;
		std::unique_ptr<AudioSourceInstance *[]> owners;
		AlignedFloatBuffer buffer;
		try
		{
			data.reset(new float*[aVoiceCount * 2]);
			owners.reset(new AudioSourceInstance*[aVoiceCount]());
			if (buffer.init(SAMPLE_GRANULARITY * MAX_CHANNELS * aVoiceCount * 2) != SO_NO_ERROR)
				return OUT_OF_MEMORY;
			for (unsigned int i = 0; i < aVoiceCount * 2; i++)
				data[i] = buffer.mData + (SAMPLE_GRANULARITY * MAX_CHANNELS * i);
		}
		catch (const std::bad_alloc &)
		{
			return OUT_OF_MEMORY;
		}

		lockAudioMutex_internal();
		try
		{
			mCheckpointRecycle.reserve(aVoiceCount);
			for (auto &cp : mCheckpointPool)
			{
				cp.mVoices.reserve(aVoiceCount);
				cp.mResampleBlocks.reserve(aVoiceCount * 2);
				while (cp.mResampleBlocks.size() < aVoiceCount * 2)
				{
					// A failed resize must not leave an empty block for a retry.
					CheckpointResampleBlock block{};
					block.mBlock = -1;
					block.mData.resize(SAMPLE_GRANULARITY * MAX_CHANNELS);
					cp.mResampleBlocks.push_back(std::move(block));
				}
			}
		}
		catch (const std::bad_alloc &)
		{
			unlockAudioMutex_internal();
			return OUT_OF_MEMORY;
		}

		// ###### flutter_soloud local patch (voice limit carry) ######
		// A source has already advanced past its two interpolation blocks.
		// Move them in their current order, retaining the fractional offset.
		// When shrinking, give the voices selected for the next mix priority
		// over those paused or virtual. Do not remap the old pool first.
		mMaxActiveVoices = aVoiceCount;
		// ###### flutter_soloud local patch (voice limit reads) ######
		mPublishedMaxActiveVoices.store(aVoiceCount, std::memory_order_release);
		calcActiveVoices_internal(false);
		bool active[VOICE_COUNT] = {};
		unsigned int kept = 0;
		auto carry = [&](AudioSourceInstance *voice)
		{
			if (!voice || !voice->mResampleData[0] || !voice->mResampleData[1])
				return;
			if (kept == aVoiceCount)
			{
				voice->mResampleData[0] = voice->mResampleData[1] = NULL;
				voice->mLeftoverSamples = voice->mSrcOffset = 0;
				return;
			}
			for (unsigned int k = 0; k < 2; ++k)
			{
				float *dest = data[2 * kept + k];
				memcpy(dest, voice->mResampleData[k],
				       sizeof(float) * SAMPLE_GRANULARITY * voice->mChannels);
				voice->mResampleData[k] = dest;
			}
			owners[kept++] = voice;
		};
		unsigned int i;
		for (i = 0; i < mActiveVoiceCount; ++i)
		{
			active[mActiveVoice[i]] = true;
			carry(mVoice[mActiveVoice[i]]);
		}
		for (i = 0; i < mHighestVoice; ++i)
			if (!active[i])
				carry(mVoice[i]);
		// ###### flutter_soloud local patch (voice limit allocation) ######
		std::unique_ptr<float *[]> oldData(mResampleData);
		std::unique_ptr<AudioSourceInstance *[]> oldOwners(mResampleDataOwner);
		mResampleData = data.release();
		mResampleDataOwner = owners.release();
		std::swap(mResampleDataBuffer.mBasePtr, buffer.mBasePtr);
		std::swap(mResampleDataBuffer.mData, buffer.mData);
		std::swap(mResampleDataBuffer.mFloats, buffer.mFloats);
		for (i = 0; i < mCheckpointPool.size(); i++)
		{
			// ###### flutter_soloud local patch (mix checkpoints) ######
			// Every existing checkpoint refers to the old resample pool by
			// block index. Restoring one would index the new, possibly smaller,
			// arrays with stale indices, so none of them may be used again.
			mCheckpointPool[i].mRestorable = false;
		}

		mActiveVoiceDirty = true;
		unlockAudioMutex_internal();
		return SO_NO_ERROR;
	}

	void Soloud::setPauseAll(bool aPause)
	{
		lockAudioMutex_internal();
		int ch;
		for (ch = 0; ch < (signed)mHighestVoice; ch++)
		{
			setVoicePause_internal(ch, aPause);
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// Not journaled: keep rollbacks from undoing it.
			voiceStateChanged_internal(ch);
		}
		unlockAudioMutex_internal();
	}

	void Soloud::setProtectVoice(handle aVoiceHandle, bool aProtect)
	{
		FOR_ALL_VOICES_PRE
			if (aProtect)
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::PROTECTED;
			}
			else
			{
				mVoice[ch]->mFlags &= ~AudioSourceInstance::PROTECTED;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// Protection decides which voice is stolen at the voice limit,
			// not what a voice sounds like.
			voiceFlagsChanged_internal(ch, AudioSourceInstance::PROTECTED);
			// Protection changes which voices are mixed: re-evaluate.
			mActiveVoiceDirty = true;
		FOR_ALL_VOICES_POST
	}

	void Soloud::setPan(handle aVoiceHandle, float aPan)
	{
		FOR_ALL_VOICES_PRE
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_PAN, aPan, 0, playheadTimeLocked_internal()))
			{
				mVoice[ch]->mPanFader.mActive = 0;
				setVoicePan_internal(ch, aPan);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_PAN, aPan, mStreamTime, 0);
			}
		FOR_ALL_VOICES_POST
	}

	void Soloud::setChannelVolume(handle aVoiceHandle, unsigned int aChannel, float aVolume)
	{		
		FOR_ALL_VOICES_PRE
			if (mVoice[ch]->mChannels > aChannel)
			{
				mVoice[ch]->mChannelVolume[aChannel] = aVolume;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setPanAbsolute(handle aVoiceHandle, float aLVolume, float aRVolume)
	{
		FOR_ALL_VOICES_PRE
			mVoice[ch]->mPanFader.mActive = 0;	
			mVoice[ch]->mChannelVolume[0] = aLVolume;			
			mVoice[ch]->mChannelVolume[1] = aRVolume;
			if (mVoice[ch]->mChannels == 4)
			{
				mVoice[ch]->mChannelVolume[2] = aLVolume;
				mVoice[ch]->mChannelVolume[3] = aRVolume;
			}
			if (mVoice[ch]->mChannels == 6)
			{
				mVoice[ch]->mChannelVolume[2] = (aLVolume + aRVolume) * 0.5f;
				mVoice[ch]->mChannelVolume[3] = (aLVolume + aRVolume) * 0.5f;
				mVoice[ch]->mChannelVolume[4] = aLVolume;
				mVoice[ch]->mChannelVolume[5] = aRVolume;
			}
			if (mVoice[ch]->mChannels == 8)
			{
				mVoice[ch]->mChannelVolume[2] = (aLVolume + aRVolume) * 0.5f;
				mVoice[ch]->mChannelVolume[3] = (aLVolume + aRVolume) * 0.5f;
				mVoice[ch]->mChannelVolume[4] = aLVolume;
				mVoice[ch]->mChannelVolume[5] = aRVolume;
				mVoice[ch]->mChannelVolume[6] = aLVolume;
				mVoice[ch]->mChannelVolume[7] = aRVolume;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setInaudibleBehavior(handle aVoiceHandle, bool aMustTick, bool aKill)
	{
		FOR_ALL_VOICES_PRE
			mVoice[ch]->mFlags &= ~(AudioSourceInstance::INAUDIBLE_KILL | AudioSourceInstance::INAUDIBLE_TICK);
			if (aMustTick)
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::INAUDIBLE_TICK;
			}
			if (aKill)
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::INAUDIBLE_KILL;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// What happens to the voice while nothing of it is heard. A
			// rollback applies it from the checkpoint on, so a voice that
			// was inaudible before the playhead may end, or advance, there
			// a little earlier than it did.
			voiceFlagsChanged_internal(ch,
				AudioSourceInstance::INAUDIBLE_KILL | AudioSourceInstance::INAUDIBLE_TICK);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setLoopPoint(handle aVoiceHandle, time aLoopPoint)
	{
		FOR_ALL_VOICES_PRE
			mVoice[ch]->mLoopPoint = aLoopPoint < 0 ? 0 : aLoopPoint;
			if (mVoice[ch]->mLoopEndPoint != 0 &&
				mVoice[ch]->mLoopEndPoint <= mVoice[ch]->mLoopPoint)
			{
				mVoice[ch]->mLoopEndPoint = 0;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setLoopEndPoint(handle aVoiceHandle, time aLoopEndPoint)
	{
		FOR_ALL_VOICES_PRE
			// Keep the decoded block intact: the new boundary is observed by the
			// next source refill without skipping cached audio or rerunning filters.
			if (aLoopEndPoint > mVoice[ch]->mLoopPoint)
			{
				mVoice[ch]->mLoopEndPoint = aLoopEndPoint;
			}
			else
			{
				mVoice[ch]->mLoopEndPoint = 0;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (loop fade) ######
	void Soloud::setLoopFadeTime(handle aVoiceHandle, time aFadeTime)
	{
		FOR_ALL_VOICES_PRE
			mVoice[ch]->mLoopFadeTime = aFadeTime > 0 ? aFadeTime : 0;
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setLooping(handle aVoiceHandle, bool aLooping)
	{
		FOR_ALL_VOICES_PRE
			if (aLooping)
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::LOOPING;
			}
			else
			{
				mVoice[ch]->mFlags &= ~AudioSourceInstance::LOOPING;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setAutoStop(handle aVoiceHandle, bool aAutoStop)
	{
		FOR_ALL_VOICES_PRE
			if (aAutoStop)
			{
				mVoice[ch]->mFlags &= ~AudioSourceInstance::DISABLE_AUTOSTOP;
			}
			else
			{
				mVoice[ch]->mFlags |= AudioSourceInstance::DISABLE_AUTOSTOP;
			}
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setVolume(handle aVoiceHandle, float aVolume)
	{
		FOR_ALL_VOICES_PRE
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_VOLUME, aVolume, 0, playheadTimeLocked_internal()))
			{
				mVoice[ch]->mVolumeFader.mActive = 0;
				setVoiceVolume_internal(ch, aVolume);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aVolume, mStreamTime, 0);
			}
		FOR_ALL_VOICES_POST
	}

	void Soloud::setDelaySamples(handle aVoiceHandle, unsigned int aSamples)
	{
		FOR_ALL_VOICES_PRE
			mVoice[ch]->mDelaySamples = aSamples;
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::setVisualizationEnable(bool aEnable)
	{
		if (aEnable)
		{
			mFlags |= ENABLE_VISUALIZATION;
		}
		else
		{
			mFlags &= ~ENABLE_VISUALIZATION;
		}
	}

	result Soloud::setSpeakerPosition(unsigned int aChannel, float aX, float aY, float aZ)
	{
		if (aChannel >= mChannels)
			return INVALID_PARAMETER;
		m3dSpeakerPosition[3 * aChannel + 0] = aX;
		m3dSpeakerPosition[3 * aChannel + 1] = aY;
		m3dSpeakerPosition[3 * aChannel + 2] = aZ;
		return SO_NO_ERROR;
	}

}
