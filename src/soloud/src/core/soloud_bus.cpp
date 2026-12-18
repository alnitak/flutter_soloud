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

#include "soloud.h"
#include "soloud_fft.h"
#include "soloud_internal.h"
#include "../../../simd/simd_pcm.h"

namespace SoLoud
{
	BusInstance::BusInstance(Bus *aParent)
	{
		mParent = aParent;
		mFlags |= PROTECTED | INAUDIBLE_TICK;		
		// ###### flutter_soloud local patch (per-bus visualization) ######
		mIsBus = true;
		for (int i = 0; i < MAX_CHANNELS; i++)
			mVisualizationChannelVolume[i] = 0;
		for (int i = 0; i < 256; i++)
			mVisualizationWaveData[i] = 0;
		mScratchSize = SAMPLE_GRANULARITY;
		mScratch.init(mScratchSize * MAX_CHANNELS);
	}
	
	unsigned int BusInstance::getAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize)
	{
		int handle = mParent->mChannelHandle;
		if (handle == 0) 
		{
			// Avoid reuse of scratch data if this bus hasn't played anything yet
			memset(aBuffer, 0, sizeof(float) * (size_t)aBufferSize * mChannels);
			return aSamplesToRead;
		}
		
		Soloud *s = mParent->mSoloud;
		
		s->mixBus_internal(aBuffer, aSamplesToRead, aBufferSize, mScratch.mData, handle, mSamplerate, mChannels, mParent->mResampler);

		int i;
		if (mParent->mFlags & AudioSource::VISUALIZATION_DATA)
		{
			memset(mVisualizationChannelVolume, 0, sizeof(mVisualizationChannelVolume));

			if (aSamplesToRead > 255)
			{
				memset(mVisualizationWaveData, 0, sizeof(mVisualizationWaveData));
				for (int j = 0; j < (signed)mChannels; j++)
				{
					const float *chBuf = aBuffer + (size_t)aBufferSize * (size_t)j;
					mVisualizationChannelVolume[j] = peakAbsF32(chBuf, 256);
					for (i = 0; i < 256; i += 4)
					{
						auto w = soloud_simd::f32x4::loadu(mVisualizationWaveData + i);
						auto s = soloud_simd::f32x4::loadu(chBuf + i);
						soloud_simd::add(w, s).storeu(mVisualizationWaveData + i);
					}
				}
			}
			else if (aSamplesToRead > 0)
			{
				// Very unlikely failsafe branch
				for (i = 0; i < 256; i++)
				{
					int j;
					mVisualizationWaveData[i] = 0;
					for (j = 0; j < (signed)mChannels; j++)
					{
						float sample = aBuffer[(i % aSamplesToRead) + aBufferSize * j];
						float absvol = (float)fabs(sample);
						if (absvol > mVisualizationChannelVolume[j])
							mVisualizationChannelVolume[j] = absvol;
						mVisualizationWaveData[i] += sample;
					}
				}
			}
		}
		return aSamplesToRead;
	}

	// ###### flutter_soloud local patch (per-bus visualization) ######
	void BusInstance::tapAudio_internal(const float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, long long aFrame, float aGain)
	{
		// The bus voice is being mixed, so this is what leaves the bus,
		// silence included. A re-mix hands its frames again, as they now
		// sound.
		if (mParent->mAudioTap)
			mParent->mAudioTap->onBusAudio(aBuffer, aSamples, aBufferSize, mChannels, aFrame, aGain);
	}

	bool BusInstance::hasEnded()
	{
		// Busses never stop for fear of going under 50mph.
		return 0;
	}

	BusInstance::~BusInstance()
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// The engine deletes the bus voice without going through Bus (stopAll,
		// stop() on the bus handle, an outer bus stopping), so drop the
		// parent's pointer to this instance here. The audio mutex is held.
		// Bus::createInstance() stops the previous voice before it publishes
		// a new instance, so the bus's voices belong to this instance only if
		// it is still the published one.
		if (mParent->mInstance != this)
			return;
		mParent->mInstance = 0;
		// mChannelHandle is only found lazily (findBusHandle), so it is still 0
		// if nothing was played through the bus. 0 is the main bus's handle:
		// stopping its voices here would stop everything playing on the engine.
		if (mParent->mChannelHandle == 0)
			return;
		Soloud *s = mParent->mSoloud;
		int i;
		for (i = 0; i < (signed)s->mHighestVoice; i++)
		{
			if (s->mVoice[i] && s->mVoice[i]->mBusHandle == mParent->mChannelHandle)
			{
				s->stopVoice_internal(i);
			}
		}
	}

	// ###### flutter_soloud local patch (mix checkpoints) ######
	static const char kBusSnapshotKind = 0;

	SourceStateSnapshot *BusInstance::captureSourceState()
	{
		BusSnapshot *s = new BusSnapshot();
		s->mKind = &kBusSnapshotKind;
		captureSourceStateInto(s);
		return s;
	}

	bool BusInstance::captureSourceStateInto(SourceStateSnapshot *aSnapshot)
	{
		if (aSnapshot == NULL || aSnapshot->mKind != &kBusSnapshotKind)
			return false;
		BusSnapshot *s = static_cast<BusSnapshot *>(aSnapshot);
		int i;
		for (i = 0; i < MAX_CHANNELS; i++)
			s->mVisualizationChannelVolume[i] = mVisualizationChannelVolume[i];
		for (i = 0; i < 256; i++)
			s->mVisualizationWaveData[i] = mVisualizationWaveData[i];
		return true;
	}

	void BusInstance::restoreSourceState(SourceStateSnapshot *aSnapshot)
	{
		const BusSnapshot *s = static_cast<const BusSnapshot *>(aSnapshot);
		if (!s) return;
		int i;
		for (i = 0; i < MAX_CHANNELS; i++)
			mVisualizationChannelVolume[i] = s->mVisualizationChannelVolume[i];
		for (i = 0; i < 256; i++)
			mVisualizationWaveData[i] = s->mVisualizationWaveData[i];
	}

	Bus::Bus()
	{
		mChannelHandle = 0;
		mInstance = 0;
		mChannels = 2;
		mResampler = SOLOUD_DEFAULT_RESAMPLER;
		for (int i = 0; i < 256; i++)
		{
			mFFTData[i] = 0;
			mWaveData[i] = 0;
		}
		mAudioTap = 0;
	}

	Bus::~Bus()
	{
		stop();
	}

	BusInstance * Bus::createInstance()
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Stop the previous voice even if nothing was played through it yet
		// (mChannelHandle still 0): stop() finds it by audio source id, while
		// an orphaned instance would keep mixing the new instance's voices.
		stop();
		BusInstance *instance = new BusInstance(this);
		// mInstance is read under the audio mutex (and cleared there by
		// ~BusInstance), so publish it there. play() sets mSoloud first.
		if (mSoloud)
			mSoloud->lockAudioMutex_internal();
		mChannelHandle = 0;
		mInstance = instance;
		if (mSoloud)
			mSoloud->unlockAudioMutex_internal();
		return instance;
	}

	void Bus::findBusHandle()
	{
		if (mChannelHandle == 0)
		{
			// ###### flutter_soloud local patch (per-bus visualization) ######
			// Search under the audio mutex: the audio thread deletes voices,
			// and clears mInstance when it deletes this bus's voice. Once it
			// is cleared there is nothing to find.
			mSoloud->lockAudioMutex_internal();
			findBusHandle_internal();
			mSoloud->unlockAudioMutex_internal();
		}
	}

	// ###### flutter_soloud local patch (per-bus visualization) ######
	// The search itself, with the audio mutex held.
	void Bus::findBusHandle_internal()
	{
		// Find the channel the bus is playing on to calculate handle..
		int i;
		for (i = 0; mInstance && mChannelHandle == 0 && i < (signed)mSoloud->mHighestVoice; i++)
		{
			if (mSoloud->mVoice[i] == mInstance)
			{
				mChannelHandle = mSoloud->getHandleFromVoice_internal(i);
			}
		}
	}

	// ###### flutter_soloud local patch (per-bus visualization) ######
	// The handle to play a sound through, or 0 while the bus is not playing.
	// The audio thread can delete the bus voice at any time (a scheduled stop,
	// a fade ending in one, kill-when-inaudible), clearing mInstance, so read
	// it under the audio mutex. The handle can still die before the sound is
	// inserted, which insertVoice_internal checks for.
	handle Bus::getPlayHandle_internal()
	{
		if (!mSoloud)
			return 0;
		mSoloud->lockAudioMutex_internal();
		findBusHandle_internal();
		handle h = mInstance ? mChannelHandle : 0;
		mSoloud->unlockAudioMutex_internal();
		return h;
	}

	handle Bus::play(AudioSource &aSound, float aVolume, float aPan, bool aPaused, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		handle bus = getPlayHandle_internal();
		if (bus == 0)
		{
			return 0;
		}
		return mSoloud->play(aSound, aVolume, aPan, aPaused, bus, aPreservePitch);
	}	


	handle Bus::playClocked(time aSoundTime, AudioSource &aSound, float aVolume, float aPan, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		handle bus = getPlayHandle_internal();
		if (bus == 0)
		{
			return 0;
		}
		return mSoloud->playClocked(aSoundTime, aSound, aVolume, aPan, bus, aScale, aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset, aRepeatEvery, aPreservePitch);
	}	

	handle Bus::playScheduled(time aEngineTime, AudioSource &aSound, float aVolume, float aPan, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, time aFadeIn, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		handle bus = getPlayHandle_internal();
		if (bus == 0)
		{
			return 0;
		}
		return mSoloud->playScheduled(aEngineTime, aSound, aVolume, aPan, bus, aScale, aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset, aRepeatEvery, aFadeIn, aPreservePitch);
	}	

	handle Bus::play3d(AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX, float aVelY, float aVelZ, float aVolume, bool aPaused, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		handle bus = getPlayHandle_internal();
		if (bus == 0)
		{
			return 0;
		}
		return mSoloud->play3d(aSound, aPosX, aPosY, aPosZ, aVelX, aVelY, aVelZ, aVolume, aPaused, bus, aScale, aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset, aPreservePitch);
	}

	handle Bus::play3dClocked(time aSoundTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX, float aVelY, float aVelZ, float aVolume, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		handle bus = getPlayHandle_internal();
		if (bus == 0)
		{
			return 0;
		}
		return mSoloud->play3dClocked(aSoundTime, aSound, aPosX, aPosY, aPosZ, aVelX, aVelY, aVelZ, aVolume, bus, aScale, aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset, aRepeatEvery, aPreservePitch);
	}

	handle Bus::play3dScheduled(time aEngineTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX, float aVelY, float aVelZ, float aVolume, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, time aFadeIn, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		handle bus = getPlayHandle_internal();
		if (bus == 0)
		{
			return 0;
		}
		return mSoloud->play3dScheduled(aEngineTime, aSound, aPosX, aPosY, aPosZ, aVelX, aVelY, aVelZ, aVolume, bus, aScale, aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset, aRepeatEvery, aFadeIn, aPreservePitch);
	}

	void Bus::annexSound(handle aVoiceHandle)
	{
		// ###### flutter_soloud local patch ######
		// A bus that is not playing has no voice to route through, so leave
		// the voice where it is, as play() starts nothing then. mSoloud is
		// only set once the bus has been played.
		if (!mSoloud)
			return;
		findBusHandle();
		FOR_ALL_VOICES_PRE_EXT
			// mInstance is cleared under the audio mutex when the engine
			// deletes the bus voice, and a handle of 0 is the main bus.
			if (mInstance && mChannelHandle != 0 && mSoloud->mVoice[ch]->mBusHandle != mChannelHandle)
			{
				mSoloud->mVoice[ch]->mBusHandle = mChannelHandle;
				// ###### flutter_soloud local patch (retroactive re-mix) ######
				// A change no rollback can replay: the checkpoints from before
				// it would put the voice back in the bus it left.
				mSoloud->voiceStateChanged_internal(ch);
			}
		FOR_ALL_VOICES_POST_EXT
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// The bus voice's filter graph changed: earlier checkpoints of it must not
	// be rolled back to. Audio mutex held.
	static void retireBusVoiceCheckpoints(Soloud *aSoloud, BusInstance *aInstance)
	{
		unsigned int i;
		for (i = 0; i < aSoloud->mHighestVoice; i++)
		{
			if (aSoloud->mVoice[i] == aInstance)
			{
				aSoloud->voiceStateChanged_internal(i);
				return;
			}
		}
	}

	// ###### flutter_soloud local patch (live filter allocation) ######
	// Called with the audio mutex held, before changing either chain.
	static FilterInstance *prepareBusFilter(Soloud *aSoloud, BusInstance *aBus, Filter *aFilter)
	{
		try
		{
			return aBus && aFilter ? aFilter->createInstance() : NULL;
		}
		catch (...)
		{
			aSoloud->unlockAudioMutex_internal();
			throw;
		}
	}

	void Bus::setFilter(unsigned int aFilterId, Filter *aFilter)
	{
		setFilter(aFilterId, aFilter, 0);
	}

	// ###### flutter_soloud local patch (filter fade) ######
	void Bus::setFilter(unsigned int aFilterId, Filter *aFilter, time aFadeTime)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		// ###### flutter_soloud local patch (live filter allocation) ######
		if (!mSoloud)
		{
			mFilter[aFilterId] = aFilter;
			return;
		}
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// mInstance is cleared under the audio mutex when the engine deletes
		// the bus voice, so only check it while holding the lock.
		{
			mSoloud->lockAudioMutex_internal();
			// ###### flutter_soloud local patch (live filter allocation) ######
			FilterInstance *instance = prepareBusFilter(mSoloud, mInstance, aFilter);
			mFilter[aFilterId] = aFilter;
			if (mInstance)
			{
				delete mInstance->mFilter[aFilterId];
				mInstance->mFilter[aFilterId] = instance;

				if (aFilter)
				{
					// ###### flutter_soloud local patch (filter fade) ######
					if (aFadeTime > 0 && mInstance->mFilter[aFilterId])
					{
						mInstance->mFilter[aFilterId]->mFadeGain = 0.0f;
						mInstance->mFilter[aFilterId]->fade(true, aFadeTime);
					}
				}
				retireBusVoiceCheckpoints(mSoloud, mInstance);
			}
			mSoloud->unlockAudioMutex_internal();
		}
	}

	void Bus::moveFilter(unsigned int aFromSlot, unsigned int aToSlot)
	{
		if (aFromSlot >= FILTERS_PER_STREAM || aToSlot >= FILTERS_PER_STREAM)
			return;

		mFilter[aToSlot] = mFilter[aFromSlot];
		mFilter[aFromSlot] = 0;

		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Checked under the audio mutex, as in setFilter.
		if (mSoloud)
		{
			mSoloud->lockAudioMutex_internal();
			if (mInstance)
			{
				delete mInstance->mFilter[aToSlot];
				mInstance->mFilter[aToSlot] = mInstance->mFilter[aFromSlot];
				mInstance->mFilter[aFromSlot] = 0;
				retireBusVoiceCheckpoints(mSoloud, mInstance);
			}
			mSoloud->unlockAudioMutex_internal();
		}
	}

	// ###### flutter_soloud local patch (filter order) ######
	void Bus::insertFilter(unsigned int aSlot, Filter *aFilter, time aFadeTime)
	{
		const unsigned int last = FILTERS_PER_STREAM - 1;
		if (aSlot > last || aFilter == NULL || mFilter[last] != NULL)
			return;

		if (!mSoloud)
		{
			mFilter[last] = aFilter;
			rotateSlots_internal(mFilter, last, aSlot);
			return;
		}

		// The filter pointers change under the lock too, so a bus voice
		// created meanwhile takes them all in the new order.
		mSoloud->lockAudioMutex_internal();
		// ###### flutter_soloud local patch (live filter allocation) ######
		FilterInstance *instance = prepareBusFilter(mSoloud, mInstance, aFilter);
		mFilter[last] = aFilter;
		rotateSlots_internal(mFilter, last, aSlot);
		if (mInstance)
		{
			delete mInstance->mFilter[last];
			// ###### flutter_soloud local patch (live filter allocation) ######
			mInstance->mFilter[last] = instance;
			// ###### flutter_soloud local patch (filter fade) ######
			if (aFadeTime > 0 && mInstance->mFilter[last])
			{
				mInstance->mFilter[last]->mFadeGain = 0.0f;
				mInstance->mFilter[last]->fade(true, aFadeTime);
			}
			rotateSlots_internal(mInstance->mFilter, last, aSlot);
			retireBusVoiceCheckpoints(mSoloud, mInstance);
		}
		mSoloud->unlockAudioMutex_internal();
	}

	void Bus::reorderFilter(unsigned int aFromSlot, unsigned int aToSlot)
	{
		if (aFromSlot >= FILTERS_PER_STREAM || aToSlot >= FILTERS_PER_STREAM || aFromSlot == aToSlot)
			return;

		if (!mSoloud)
		{
			rotateSlots_internal(mFilter, aFromSlot, aToSlot);
			return;
		}

		mSoloud->lockAudioMutex_internal();
		rotateSlots_internal(mFilter, aFromSlot, aToSlot);
		if (mInstance)
		{
			rotateSlots_internal(mInstance->mFilter, aFromSlot, aToSlot);
			retireBusVoiceCheckpoints(mSoloud, mInstance);
		}
		mSoloud->unlockAudioMutex_internal();
	}

	result Bus::setChannels(unsigned int aChannels)
	{
		if (aChannels == 0 || aChannels == 3 || aChannels == 5 || aChannels == 7 || aChannels > MAX_CHANNELS)
			return INVALID_PARAMETER;
		mChannels = aChannels;
		return SO_NO_ERROR;
	}

	void Bus::setVisualizationEnable(bool aEnable)
	{
		if (aEnable)
		{
			mFlags |= AudioSource::VISUALIZATION_DATA;
		}
		else
		{
			mFlags &= ~AudioSource::VISUALIZATION_DATA;
		}
	}

	// ###### flutter_soloud local patch (per-bus visualization) ######
	void Bus::setAudioTap(BusAudioTap *aTap)
	{
		if (mSoloud)
		{
			mSoloud->lockAudioMutex_internal();
			mAudioTap = aTap;
			mSoloud->unlockAudioMutex_internal();
		}
		else
		{
			// Never played, so no instance can be reading it.
			mAudioTap = aTap;
		}
	}
		
	float * Bus::calcFFT()
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// mInstance is cleared under the audio mutex when the engine deletes
		// the bus voice, so only check it while holding the lock.
		if (mSoloud)
		{
			float temp[1024];
			int i;
			mSoloud->lockAudioMutex_internal();
			if (!mInstance)
			{
				mSoloud->unlockAudioMutex_internal();
				return mFFTData;
			}
			for (i = 0; i < 256; i++)
			{
				temp[i*2] = mInstance->mVisualizationWaveData[i];
				temp[i*2+1] = 0;
				temp[i+512] = 0;
				temp[i+768] = 0;
			}
			mSoloud->unlockAudioMutex_internal();

			SoLoud::FFT::fft1024(temp);

			for (i = 0; i < 256; i++)
			{
				float real = temp[i * 2];
				float imag = temp[i * 2 + 1];
				mFFTData[i] = (float)sqrt(real*real+imag*imag);
			}
		}

		return mFFTData;
	}

	float * Bus::getWave()
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Checked under the audio mutex, as in calcFFT.
		if (mSoloud)
		{
			int i;
			mSoloud->lockAudioMutex_internal();
			if (mInstance)
			{
				for (i = 0; i < 256; i++)
					mWaveData[i] = mInstance->mVisualizationWaveData[i];
			}
			mSoloud->unlockAudioMutex_internal();
		}
		return mWaveData;
	}

	float Bus::getApproximateVolume(unsigned int aChannel)
	{
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Was `aChannel > mChannels`, which read past the channel volumes.
		if (aChannel >= mChannels)
			return 0;
		float vol = 0;
		// Checked under the audio mutex, as in calcFFT.
		if (mSoloud)
		{
			mSoloud->lockAudioMutex_internal();
			if (mInstance)
				vol = mInstance->mVisualizationChannelVolume[aChannel];
			mSoloud->unlockAudioMutex_internal();
		}
		return vol;
	}

	unsigned int Bus::getActiveVoiceCount()
	{
		int i;
		unsigned int count = 0;
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// No handle means the bus is not playing. 0 is the main bus's handle:
		// counting its voices would count everything playing on the engine.
		handle bus = getPlayHandle_internal();
		if (bus == 0)
			return 0;
		mSoloud->lockAudioMutex_internal();
		for (i = 0; i < VOICE_COUNT; i++)
			if (mSoloud->mVoice[i] && mSoloud->mVoice[i]->mBusHandle == bus)
				count++;
		mSoloud->unlockAudioMutex_internal();
		return count;
	}

	unsigned int Bus::getResampler()
	{
		return mResampler;
	}

	void Bus::setResampler(unsigned int aResampler)
	{
		if (aResampler <= Soloud::RESAMPLER_CATMULLROM)
			mResampler = aResampler;
	}

};
