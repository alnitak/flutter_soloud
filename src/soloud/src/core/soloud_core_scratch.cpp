/*
SoLoud audio engine - scratch

###### flutter_soloud local patch (scratch) ######
A file of flutter_soloud, not of SoLoud.

Copyright (c) 2023-2026 the flutter_soloud authors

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

#include <math.h>
#include <string.h>
#include <new>

#include "soloud_internal.h"
#include "soloud_disc.h"

namespace SoLoud
{
	namespace
	{
		// How many frames before the point it is at a resampler that looks
		// back aLookBack frames gives the sound of.
		unsigned int resamplerDelay(unsigned int aLookBack)
		{
			return aLookBack == 3 ? 2 : aLookBack;
		}

		double upTo(double aValue, double aMost)
		{
			return !(aValue > 0) ? 0 : aValue < aMost ? aValue : aMost;
		}

		double clampPlace(double aPlace, const DiscSound &aSound)
		{
			return upTo(aPlace, aSound.mFrames);
		}
	}

	result Soloud::scratchBegin(handle aVoiceHandle, time *aPosition)
	{
		// One voice at a time, as in setPreservePitch(): a disc is allocated
		// with the audio mutex released.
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
		time at = 0;
		if (!inGroup)
		{
			const result res = scratchVoice_internal(aVoiceHandle, NULL, at);
			if (res == SO_NO_ERROR && aPosition != NULL)
				*aPosition = at;
			return res;
		}
		result res = SO_NO_ERROR;
		time first = 0;
		bool any = false;
		unsigned int i;
		for (i = 0; i < count; i++)
		{
			const result r = scratchVoice_internal(members[i], any ? &first : NULL, at);
			if (r == SO_NO_ERROR && !any)
			{
				first = at;
				any = true;
			}
			// A voice of the group that has ended meanwhile is no error.
			if (r != SO_NO_ERROR && r != INVALID_PARAMETER)
				res = r;
		}
		if (any && aPosition != NULL)
			*aPosition = first;
		return res;
	}

	result Soloud::scratchVoice_internal(handle aVoiceHandle, const time *aFrom, time &aStop)
	{
		Disc *fresh = NULL;
		result res = INVALID_PARAMETER;
		for (;;)
		{
			lockAudioMutex_internal();
			const int ch = getVoiceFromHandle_internal(aVoiceHandle);
			AudioSourceInstance *voice = ch >= 0 ? mVoice[ch] : NULL;
			// In the fade that ends it once its source has, a voice has ended,
			// as for a seek.
			const bool ended = voice == NULL ||
				(voice->mDeclickAction == AudioSourceInstance::DECLICK_STOP &&
				(time)voice->mDeclickSamplesLeft <= floor(AudioSourceInstance::GAP_FADE_TIME * (time)mSamplerate + 0.5) &&
				!voice->isScratched() && voice->hasEnded());
			if (ended)
				break;
			if (!canReverse_internal(ch))
			{
				res = NOT_IMPLEMENTED;
				break;
			}
			if (voice->mDisc == NULL && fresh == NULL)
			{
				const unsigned int checkpoints = (unsigned int)mCheckpointPool.size();
				unlockAudioMutex_internal();
				fresh = new (std::nothrow) Disc();
				// A state for each checkpoint, and for the voices born among
				// them.
				if (fresh == NULL || fresh->init(checkpoints > 0 ? checkpoints + 8 : 0) != SO_NO_ERROR)
				{
					delete fresh;
					return OUT_OF_MEMORY;
				}
				continue;
			}
			if (voice->mDisc == NULL)
			{
				voice->mDisc = fresh;
				fresh = NULL;
			}
			double at = 0;
			double speed = 0;
			if (!voice->isScratched())
			{
				DiscSound sound;
				discSound_internal(voice, sound);
				// Whether it is heard now: one that is not starts from a
				// stand.
				const bool heard = voice->mBlocksRead > 0 && voice->mResampleData[0] != NULL &&
					!(voice->mFlags & (AudioSourceInstance::PAUSED | AudioSourceInstance::INAUDIBLE)) &&
					!isHeldByBus_internal(ch);
				const unsigned int delay = resamplerDelay(resamplerLookBack_internal(voice));
				double place;
				time held = 0;
				if (heard && voice->mLeftoverSamples != 0 && voice->hasFilters(held))
				{
					// The filters have been given the whole block already: it
					// is played to its end, and the disc goes on from there.
					// How far past the end the resampler will be then:
					const int bus = voice->mBusHandle != 0 ? getVoiceFromHandle_internal(voice->mBusHandle) : -1;
					const float rate = bus >= 0 && mVoice[bus] != NULL ? mVoice[bus]->mSamplerate : (float)mSamplerate;
					const double left = unplayedFrames_internal(voice, false);
					const double step = rate > 0 ? voice->mSamplerate / rate : 0;
					const double past = left > 0 && step > 0 ? ceil(left / step) * step - left : 0;
					const double next = (double)voice->mSourceSamplePosition;
					place = voice->mReverse ? next - 1 - past + delay : next + past - delay;
				}
				else
				{
					uint64_t next;
					place = leaveBlock_internal(voice, next);
					if (voice->mBlocksRead > 0)
						place = voice->mReverse ? place - 1 + delay : place - delay;
				}
				// A loop goes on at its other end.
				if (sound.mLoops && voice->mSourceSamplePosition >= sound.mLoopStart && place < sound.mLoopStart)
					place += sound.mLoopEnd - sound.mLoopStart;
				at = clampPlace(place, sound) / sound.mSamplerate;
				speed = heard ? voice->positionSpeed() : 0;
			}
			const double stop = voice->mDisc->grab(at, speed);
			if (aFrom != NULL)
				voice->mDisc->setShift(stop - *aFrom);
			aStop = stop;
			DiscSound sound;
			discSound_internal(voice, sound);
			voice->mStreamPosition = clampPlace(stop * sound.mSamplerate, sound) / sound.mSamplerate;
			voice->mHeardShift = 0;
			voice->mHeardCarry = 0;
			voice->mWraps = 0;
			voice->mSourceDrained = false;
			voice->mSilentFrames = 0;
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// The finger is not journaled. What it does from here on is kept
			// by the disc.
			voiceStateChanged_internal(ch);
			res = SO_NO_ERROR;
			break;
		}
		unlockAudioMutex_internal();
		delete fresh;
		return res;
	}

	result Soloud::scratchTo(handle aVoiceHandle, time aPosition, time aWhen)
	{
		// NaN and infinite positions. A time that is not known is NaN.
		if (!(fabs(aPosition) < 1e9) || fabs(aWhen) > 1e12)
			return INVALID_PARAMETER;
		FOR_ALL_VOICES_PRE
			if (mVoice[ch]->isScratched())
			{
				mVoice[ch]->mDisc->moveTo(aPosition, aWhen);
				moveUnheardDisc_internal(ch);
			}
		FOR_ALL_VOICES_POST
		return SO_NO_ERROR;
	}

	result Soloud::scratchEnd(handle aVoiceHandle, time aInertia)
	{
		if (!(aInertia >= 0) || aInertia > 1e6)
			return INVALID_PARAMETER;
		FOR_ALL_VOICES_PRE
			if (mVoice[ch]->isScratched())
			{
				mVoice[ch]->mDisc->letGo(aInertia);
				moveUnheardDisc_internal(ch);
			}
		FOR_ALL_VOICES_POST
		return SO_NO_ERROR;
	}

	bool Soloud::isScratched(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		const int ch = getVoiceFromHandle_internal(aVoiceHandle);
		const bool scratched = ch != -1 && mVoice[ch]->isScratched();
		unlockAudioMutex_internal();
		return scratched;
	}

	result Soloud::seekDisc_internal(unsigned int aVoice, time aSeconds)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		DiscSound sound;
		discSound_internal(voice, sound);
		if (!(sound.mSamplerate > 0))
			return INVALID_PARAMETER;
		const double at = clampPlace(aSeconds * sound.mSamplerate, sound) / sound.mSamplerate;
		voice->mDisc->jump(at);
		voice->mStreamPosition = at;
		// As in seek(): what is left of the block, and what the filters hold,
		// is from before.
		dropResampleBlock_internal(voice);
		for (unsigned int slot = 0; slot < FILTERS_PER_STREAM; slot++)
			if (voice->mFilter[slot])
				voice->mFilter[slot]->dropDelayedAudio();
		return SO_NO_ERROR;
	}

	void Soloud::mixDisc_internal(AudioSourceInstance *aVoice, float *aOutput, unsigned int aSamples,
		unsigned int aStride, float aSamplerate)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (aSamples == 0 || !(aSamplerate > 0))
			return;
		Disc *disc = aVoice->mDisc;
		DiscSound sound;
		discSound_internal(aVoice, sound);
		float *window = aVoice->mResampleData[0];
		float *block = aVoice->mResampleData[1];
		const bool heard = aOutput != NULL && window != NULL && block != NULL;
		if (aOutput != NULL && !heard)
		{
			for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
				memset(aOutput + (size_t)ch * aStride, 0, sizeof(float) * aSamples);
		}
		const bool over = disc->render(aVoice, sound, aVoice->positionSpeed(), heard ? aOutput : NULL,
			aSamples, aStride, window, aSamplerate);
		aVoice->mLoopCount += disc->takeWraps();
		aVoice->mStreamPosition = clampPlace(disc->place(sound), sound) / sound.mSamplerate;

		time held = 0;
		if (heard && aVoice->hasFilters(held))
		{
			// In blocks like those of the resampler, at an aligned address.
			unsigned int done = 0;
			while (done < aSamples)
			{
				const unsigned int count = aSamples - done < SAMPLE_GRANULARITY ? aSamples - done : SAMPLE_GRANULARITY;
				unsigned int ch, j;
				for (ch = 0; ch < aVoice->mChannels; ch++)
					memcpy(block + (size_t)ch * SAMPLE_GRANULARITY, aOutput + (size_t)ch * aStride + done, sizeof(float) * count);
				for (j = 0; j < FILTERS_PER_STREAM; j++)
				{
					if (aVoice->mFilter[j] == NULL)
						continue;
					aVoice->mFilter[j]->mSourceSamplerate = aVoice->mBaseSamplerate;
					aVoice->mFilter[j]->filterFaded(block, count, SAMPLE_GRANULARITY, aVoice->mChannels,
						aSamplerate, mStreamTime, mFilterFadeScratch.mData, (size_t)mFilterFadeScratch.mFloats);
				}
				for (ch = 0; ch < aVoice->mChannels; ch++)
					memcpy(aOutput + (size_t)ch * aStride + done, block + (size_t)ch * SAMPLE_GRANULARITY, sizeof(float) * count);
				done += count;
			}
		}
		if (over)
			leaveDisc_internal(aVoice, heard ? aOutput : NULL, aSamples, aStride, aSamplerate);
	}

	void Soloud::leaveDisc_internal(AudioSourceInstance *aVoice, const float *aOutput, unsigned int aSamples,
		unsigned int aStride, float aSamplerate)
	{
		DiscSound sound;
		discSound_internal(aVoice, sound);
		const double at = clampPlace(aVoice->mDisc->place(sound), sound);
		aVoice->mDisc->stop();

		const unsigned int lookBack = resamplerLookBack_internal(aVoice);
		const unsigned int delay = resamplerDelay(lookBack);
		const double step = aSamplerate > 0
			? fabs(aVoice->positionSpeed()) * sound.mSamplerate / aSamplerate : 0;
		time held = 0;
		// The filters go on with the frame after the last one they were given,
		// and the resampler goes from what they made of those to the ones to
		// come. Without filters it reads the frames again.
		const bool goesOn = aOutput != NULL && step > 0 && lookBack > 0 && aVoice->hasFilters(held);
		const double again = lookBack - delay;
		double first;
		if (aVoice->mReverse)
			first = goesOn ? ceil(at + step) : ceil(at) + 1 + again;
		else
			first = goesOn ? floor(at - step) + 1 : floor(at) - again;
		// Not one from the other side of a wrap.
		if (goesOn && sound.mLoops && at >= sound.mLoopStart && at < sound.mLoopEnd)
			first = first < sound.mLoopStart ? sound.mLoopStart : first < sound.mLoopEnd ? first : sound.mLoopEnd;
		first = clampPlace(first, sound);
		const double ahead = upTo(aVoice->mReverse ? first - 1 - at + delay : at - first + delay, SAMPLE_GRANULARITY);

		if (aVoice->mResampleData[0] != NULL)
		{
			// The frames before the block: silence at the start of the sound.
			for (unsigned int ch = 0; ch < aVoice->mChannels && ch < MAX_CHANNELS; ch++)
			{
				float *block = aVoice->mResampleData[0] + SAMPLE_GRANULARITY * ch;
				for (unsigned int k = 1; k <= 3; k++)
				{
					float value = 0;
					if (goesOn)
					{
						// So many samples before the next one.
						const double back = (ahead - delay + k) / step;
						const double from = upTo((double)aSamples - back, (double)aSamples - 1);
						const unsigned int i = (unsigned int)from;
						const float *out = aOutput + (size_t)ch * aStride;
						value = i + 1 < aSamples
							? out[i] + (out[i + 1] - out[i]) * (float)(from - i) : out[i];
					}
					block[SAMPLE_GRANULARITY - k] = value;
				}
			}
		}
		aVoice->seek(first / sound.mSamplerate, mScratch.mData, mScratchSize);
		aVoice->mSourceSamplePosition = (uint64_t)first;
		startResampleBlock_internal(aVoice, ahead);
		aVoice->mStreamPosition = at / sound.mSamplerate;
		aVoice->mSourceDrained = false;
		aVoice->mSilentFrames = 0;
		joinLoopFade_internal(aVoice, sound, aVoice->mDisc->fadesIn());
	}

	void Soloud::skipDisc_internal(AudioSourceInstance *aVoice, double aTime)
	{
		DiscSound sound;
		discSound_internal(aVoice, sound);
		const bool over = aVoice->mDisc->skip(sound, aTime);
		aVoice->mLoopCount += aVoice->mDisc->takeWraps();
		aVoice->mStreamPosition = clampPlace(aVoice->mDisc->place(sound), sound) / sound.mSamplerate;
		// What its resampler still held was from before.
		aVoice->mLeftoverSamples = 0;
		if (over)
			leaveDisc_internal(aVoice, NULL, 0, 0, (float)mSamplerate);
	}

	void Soloud::moveUnheardDisc_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		const unsigned int flags = mVoice[aVoice]->mFlags;
		const bool mixed = !(flags & AudioSourceInstance::PAUSED) &&
			(!(flags & AudioSourceInstance::INAUDIBLE) || (flags & AudioSourceInstance::INAUDIBLE_TICK)) &&
			!isHeldByBus_internal(aVoice);
		if (mixed)
			return;
		skipDisc_internal(mVoice[aVoice], 0);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// As after a seek.
		voiceStateChanged_internal(aVoice);
	}

	void Soloud::waitDiscs_internal(unsigned int aSamples)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (mSamplerate == 0)
			return;
		const double time_ = (double)aSamples / mSamplerate;
		// A bus mixes its voices a block at a time, and one that plays into
		// another waits for the one of that: until then a voice is not
		// known to be out of the mix.
		const double longest = time_ + (double)(4 * SAMPLE_GRANULARITY) / mSamplerate;
		unsigned int i;
		for (i = 0; i < mHighestVoice; i++)
		{
			AudioSourceInstance *voice = mVoice[i];
			if (voice == NULL || !voice->isScratched())
				continue;
			const double waited = voice->mDisc->wait(time_, longest);
			if (waited <= 0)
				continue;
			skipDisc_internal(voice, waited);
		}
	}
}
