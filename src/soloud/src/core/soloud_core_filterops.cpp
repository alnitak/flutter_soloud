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
// ###### flutter_soloud local patch (live filter allocation) ######
#include <memory>

// Core operations related to filters

namespace SoLoud
{
	// ###### flutter_soloud local patch (render-ahead worker) ######
	// Both locks held.
	static void updateGlobalFilterMask(Soloud &aSoloud)
	{
		unsigned int mask = 0;
		unsigned int i;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			if (aSoloud.mFilterInstance[i] != NULL)
				mask |= 1u << i;
		}
		aSoloud.mGlobalFilterMask.store(mask, std::memory_order_release);
	}

	// ###### flutter_soloud local patch (filter fade) ######
	// A new instance that fades in from the unfiltered sound.
	static void fadeInNewInstance(FilterInstance *aInstance, time aFadeTime)
	{
		if (aInstance != NULL && aFadeTime > 0)
		{
			aInstance->mFadeGain = 0.0f;
			aInstance->fade(true, aFadeTime);
		}
	}

	void Soloud::setGlobalFilter(unsigned int aFilterId, Filter *aFilter, time aFadeTime)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		// ###### flutter_soloud local patch (live filter allocation) ######
		// Do the throwing work before taking either mixer lock.
		FilterInstance *instance = aFilter ? aFilter->createInstance() : NULL;
		lockAudioMutex_internal();
		// ###### flutter_soloud local patch (render-ahead worker) ######
		// The device callback runs global filters under this lock only.
		lockGlobalFilters_internal();
		delete mFilterInstance[aFilterId];
		// ###### flutter_soloud local patch (live filter allocation) ######
		mFilter[aFilterId] = aFilter;
		mFilterInstance[aFilterId] = instance;
		fadeInNewInstance(instance, aFadeTime);
		updateGlobalFilterMask(*this);
		unlockGlobalFilters_internal();
		unlockAudioMutex_internal();
	}

	void Soloud::moveGlobalFilter(unsigned int aFromSlot, unsigned int aToSlot)
	{
		if (aFromSlot >= FILTERS_PER_STREAM || aToSlot >= FILTERS_PER_STREAM)
			return;

		lockAudioMutex_internal();
		lockGlobalFilters_internal();
		delete mFilterInstance[aToSlot];
		mFilter[aToSlot] = mFilter[aFromSlot];
		mFilterInstance[aToSlot] = mFilterInstance[aFromSlot];
		mFilter[aFromSlot] = 0;
		mFilterInstance[aFromSlot] = 0;
		updateGlobalFilterMask(*this);
		unlockGlobalFilters_internal();
		unlockAudioMutex_internal();
	}

	// ###### flutter_soloud local patch (filter order) ######
	void Soloud::insertGlobalFilter(unsigned int aSlot, Filter *aFilter, time aFadeTime)
	{
		const unsigned int last = FILTERS_PER_STREAM - 1;
		if (aSlot > last || aFilter == NULL)
			return;

		// ###### flutter_soloud local patch (live filter allocation) ######
		std::unique_ptr<FilterInstance> instance(aFilter->createInstance());
		lockAudioMutex_internal();
		lockGlobalFilters_internal();
		if (mFilter[last] == NULL && mFilterInstance[last] == NULL)
		{
			mFilter[last] = aFilter;
			// ###### flutter_soloud local patch (live filter allocation) ######
			mFilterInstance[last] = instance.release();
			fadeInNewInstance(mFilterInstance[last], aFadeTime);
			rotateSlots_internal(mFilter, last, aSlot);
			rotateSlots_internal(mFilterInstance, last, aSlot);
			updateGlobalFilterMask(*this);
		}
		unlockGlobalFilters_internal();
		unlockAudioMutex_internal();
	}

	void Soloud::reorderGlobalFilter(unsigned int aFromSlot, unsigned int aToSlot)
	{
		if (aFromSlot >= FILTERS_PER_STREAM || aToSlot >= FILTERS_PER_STREAM || aFromSlot == aToSlot)
			return;

		lockAudioMutex_internal();
		lockGlobalFilters_internal();
		rotateSlots_internal(mFilter, aFromSlot, aToSlot);
		rotateSlots_internal(mFilterInstance, aFromSlot, aToSlot);
		updateGlobalFilterMask(*this);
		unlockGlobalFilters_internal();
		unlockAudioMutex_internal();
	}

	float Soloud::getFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId)
	{
		float ret = INVALID_PARAMETER;
		if (aFilterId >= FILTERS_PER_STREAM)
			return ret;

		if (aVoiceHandle == 0)
		{
			lockAudioMutex_internal();
			lockGlobalFilters_internal();
			if (mFilterInstance[aFilterId])
			{
				ret = mFilterInstance[aFilterId]->getFilterParameter(aAttributeId);
			}
			unlockGlobalFilters_internal();
			unlockAudioMutex_internal();
			return ret;
		}

		// ###### flutter_soloud local patch (filter getter voice lifetime) ######
		// Resolving the handle reads the voice table and the voice's play
		// index, which the mixer changes when a voice ends or a new play
		// reuses its slot: resolve it under the lock too.
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return ret;
		}
		if (mVoice[ch] &&
			mVoice[ch]->mFilter[aFilterId])
		{
			ret = mVoice[ch]->mFilter[aFilterId]->getFilterParameter(aAttributeId);
		}
		unlockAudioMutex_internal();

		return ret;
	}

	void Soloud::setFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId, float aValue)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		if (aVoiceHandle == 0)
		{
			lockAudioMutex_internal();
			lockGlobalFilters_internal();
			if (mFilterInstance[aFilterId])
			{
				mFilterInstance[aFilterId]->setFilterParameter(aAttributeId, aValue);
			}
			unlockGlobalFilters_internal();
			unlockAudioMutex_internal();
			return;
		}

		FOR_ALL_VOICES_PRE
		if (mVoice[ch] &&
			mVoice[ch]->mFilter[aFilterId])
		{
			mVoice[ch]->mFilter[aFilterId]->setFilterParameter(aAttributeId, aValue);
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			// Filter snapshots hold the parameters.
			voiceStateChanged_internal(ch);
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (source filters) ######
	// The voice filter operations on the voice in slot aVoice, audio mutex
	// held: the bodies of removeVoiceFilter() and the others below, shared
	// with the source filter operations.
	static void removeFilterOfVoice(Soloud &aSoloud, unsigned int aVoice, unsigned int aFilterId)
	{
		AudioSourceInstance *voice = aSoloud.mVoice[aVoice];
		// delete of a NULL instance is a no-op
		delete voice->mFilter[aFilterId];
		unsigned int i;
		for (i = aFilterId; i < FILTERS_PER_STREAM - 1; i++)
		{
			voice->mFilter[i] = voice->mFilter[i + 1];
		}
		voice->mFilter[FILTERS_PER_STREAM - 1] = NULL;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		aSoloud.voiceStateChanged_internal(aVoice);
	}

	static void addFilterToVoice(Soloud &aSoloud, unsigned int aVoice, unsigned int aFilterId, Filter *aFilter, time aFadeTime)
	{
		AudioSourceInstance *voice = aSoloud.mVoice[aVoice];
		if (voice->mFilter[aFilterId] != NULL)
			return;
		voice->mFilter[aFilterId] = aFilter->createInstance();
		fadeInNewInstance(voice->mFilter[aFilterId], aFadeTime);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		aSoloud.voiceStateChanged_internal(aVoice);
	}

	// ###### flutter_soloud local patch (filter order) ######
	static void insertFilterInVoice(Soloud &aSoloud, unsigned int aVoice, unsigned int aSlot, Filter *aFilter, time aFadeTime)
	{
		const unsigned int last = FILTERS_PER_STREAM - 1;
		AudioSourceInstance *voice = aSoloud.mVoice[aVoice];
		if (voice->mFilter[last] != NULL)
			return;
		voice->mFilter[last] = aFilter->createInstance();
		fadeInNewInstance(voice->mFilter[last], aFadeTime);
		rotateSlots_internal(voice->mFilter, last, aSlot);
		// The checkpoints of the voice hold its filters slot by slot.
		aSoloud.voiceStateChanged_internal(aVoice);
	}

	static void reorderFiltersOfVoice(Soloud &aSoloud, unsigned int aVoice, unsigned int aFromSlot, unsigned int aToSlot)
	{
		rotateSlots_internal(aSoloud.mVoice[aVoice]->mFilter, aFromSlot, aToSlot);
		aSoloud.voiceStateChanged_internal(aVoice);
	}

	void Soloud::removeVoiceFilter(handle aVoiceHandle, unsigned int aFilterId)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		FOR_ALL_VOICES_PRE
		if (mVoice[ch])
		{
			removeFilterOfVoice(*this, ch, aFilterId);
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::addVoiceFilter(handle aVoiceHandle, unsigned int aFilterId, Filter *aFilter, time aFadeTime)
	{
		if (aFilterId >= FILTERS_PER_STREAM || aFilter == NULL)
			return;

		FOR_ALL_VOICES_PRE
		if (mVoice[ch])
		{
			addFilterToVoice(*this, ch, aFilterId, aFilter, aFadeTime);
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (filter order) ######
	void Soloud::insertVoiceFilter(handle aVoiceHandle, unsigned int aSlot, Filter *aFilter, time aFadeTime)
	{
		const unsigned int last = FILTERS_PER_STREAM - 1;
		if (aSlot > last || aFilter == NULL)
			return;

		FOR_ALL_VOICES_PRE
		if (mVoice[ch])
		{
			insertFilterInVoice(*this, ch, aSlot, aFilter, aFadeTime);
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::reorderVoiceFilter(handle aVoiceHandle, unsigned int aFromSlot, unsigned int aToSlot)
	{
		if (aFromSlot >= FILTERS_PER_STREAM || aToSlot >= FILTERS_PER_STREAM || aFromSlot == aToSlot)
			return;

		FOR_ALL_VOICES_PRE
		if (mVoice[ch])
		{
			reorderFiltersOfVoice(*this, ch, aFromSlot, aToSlot);
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (source filters) ######
	// The voices of aSound, by slot. Audio mutex held.
	template <typename VoiceOp>
	static void forVoicesOfSource(Soloud &aSoloud, const AudioSource &aSound, VoiceOp aOp)
	{
		if (!aSound.mAudioSourceID)
			return;
		for (unsigned int i = 0; i < aSoloud.mHighestVoice; i++)
		{
			if (aSoloud.mVoice[i] && aSoloud.mVoice[i]->mAudioSourceID == aSound.mAudioSourceID)
				aOp(i);
		}
	}

	// ###### flutter_soloud local patch (live filter allocation) ######
	// Prepare every voice before changing any chain. A failed second
	// instance must not leave the first voice referring to a filter the
	// caller is about to destroy. Keep play serialized with both passes.
	static void attachSourceFilter(Soloud &aSoloud, AudioSource &aSound, unsigned int aSlot,
	                               Filter *aFilter, time aFadeTime, bool aInsert)
	{
		if (aSlot >= FILTERS_PER_STREAM || aFilter == NULL)
			return;
		const unsigned int freeSlot = aInsert ? FILTERS_PER_STREAM - 1 : aSlot;
		std::unique_ptr<FilterInstance> instances[VOICE_COUNT];
		aSoloud.lockAudioMutex_internal();
		if (aInsert && aSound.mFilter[freeSlot] != NULL)
		{
			aSoloud.unlockAudioMutex_internal();
			return;
		}
		try
		{
			forVoicesOfSource(aSoloud, aSound, [&](unsigned int i)
			{
				if (!aSoloud.mVoice[i]->mFilter[freeSlot])
					instances[i].reset(aFilter->createInstance());
			});
		}
		catch (...)
		{
			aSoloud.unlockAudioMutex_internal();
			throw;
		}
		aSound.mFilter[freeSlot] = aFilter;
		if (aInsert)
			rotateSlots_internal(aSound.mFilter, freeSlot, aSlot);
		forVoicesOfSource(aSoloud, aSound, [&](unsigned int i)
		{
			auto &filters = aSoloud.mVoice[i]->mFilter;
			if (filters[freeSlot])
				return;
			filters[freeSlot] = instances[i].release();
			fadeInNewInstance(filters[freeSlot], aFadeTime);
			if (aInsert)
				rotateSlots_internal(filters, freeSlot, aSlot);
			aSoloud.voiceStateChanged_internal(i);
		});
		aSoloud.unlockAudioMutex_internal();
	}

	void Soloud::addSourceFilter(AudioSource &aSound, unsigned int aFilterId, Filter *aFilter, time aFadeTime)
	{
		attachSourceFilter(*this, aSound, aFilterId, aFilter, aFadeTime, false);
	}

	void Soloud::insertSourceFilter(AudioSource &aSound, unsigned int aSlot, Filter *aFilter, time aFadeTime)
	{
		attachSourceFilter(*this, aSound, aSlot, aFilter, aFadeTime, true);
	}

	void Soloud::removeSourceFilter(AudioSource &aSound, unsigned int aFilterId)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		lockAudioMutex_internal();
		unsigned int i;
		for (i = aFilterId; i < FILTERS_PER_STREAM - 1; i++)
		{
			aSound.mFilter[i] = aSound.mFilter[i + 1];
		}
		aSound.mFilter[FILTERS_PER_STREAM - 1] = NULL;
		forVoicesOfSource(*this, aSound, [&](unsigned int aVoice)
			{ removeFilterOfVoice(*this, aVoice, aFilterId); });
		unlockAudioMutex_internal();
	}

	void Soloud::reorderSourceFilter(AudioSource &aSound, unsigned int aFromSlot, unsigned int aToSlot)
	{
		if (aFromSlot >= FILTERS_PER_STREAM || aToSlot >= FILTERS_PER_STREAM || aFromSlot == aToSlot)
			return;

		lockAudioMutex_internal();
		rotateSlots_internal(aSound.mFilter, aFromSlot, aToSlot);
		forVoicesOfSource(*this, aSound, [&](unsigned int aVoice)
			{ reorderFiltersOfVoice(*this, aVoice, aFromSlot, aToSlot); });
		unlockAudioMutex_internal();
	}

	void Soloud::fadeFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId, float aTo, double aTime)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		if (aVoiceHandle == 0)
		{
			lockAudioMutex_internal();
			lockGlobalFilters_internal();
			if (mFilterInstance[aFilterId])
			{
				time t = (isRenderAheadEnabled() && mRenderRing.isInited())
					? playheadTimeLocked_internal()
					: mStreamTime;
				mFilterInstance[aFilterId]->fadeFilterParameter(aAttributeId, aTo, aTime, t);
			}
			unlockGlobalFilters_internal();
			unlockAudioMutex_internal();
			return;
		}

		FOR_ALL_VOICES_PRE
		if (mVoice[ch] &&
			mVoice[ch]->mFilter[aFilterId])
		{
			mVoice[ch]->mFilter[aFilterId]->fadeFilterParameter(aAttributeId, aTo, aTime, mStreamTime);
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (filter fade) ######
	void Soloud::fadeFilter(handle aVoiceHandle, unsigned int aFilterId, bool aOn, time aTime)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		if (aVoiceHandle == 0)
		{
			lockAudioMutex_internal();
			lockGlobalFilters_internal();
			if (mFilterInstance[aFilterId])
			{
				mFilterInstance[aFilterId]->fade(aOn, aTime);
			}
			unlockGlobalFilters_internal();
			unlockAudioMutex_internal();
			return;
		}

		FOR_ALL_VOICES_PRE
		if (mVoice[ch] &&
			mVoice[ch]->mFilter[aFilterId])
		{
			mVoice[ch]->mFilter[aFilterId]->fade(aOn, aTime);
			// The checkpoints taken from here on hold the fade.
			voiceStateChanged_internal(ch);
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (filter fade) ######
	bool Soloud::isFilterFadeDone(handle aVoiceHandle, unsigned int aFilterId)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return true;

		bool done = true;
		if (aVoiceHandle == 0)
		{
			lockAudioMutex_internal();
			lockGlobalFilters_internal();
			if (mFilterInstance[aFilterId])
			{
				done = mFilterInstance[aFilterId]->mFadeGain == mFilterInstance[aFilterId]->mFadeTarget;
			}
			unlockGlobalFilters_internal();
			unlockAudioMutex_internal();
			return done;
		}

		FOR_ALL_VOICES_PRE
		if (mVoice[ch] &&
			mVoice[ch]->mFilter[aFilterId])
		{
			const AudioSourceInstance *voice = mVoice[ch];
			const FilterInstance *filter = voice->mFilter[aFilterId];
			// The fade of a voice that is not mixed does not advance, and
			// nothing of it is heard.
			const bool mixed =
				!(voice->mFlags & (AudioSourceInstance::PAUSED | AudioSourceInstance::INAUDIBLE)) &&
				voice->mDelaySamples == 0;
			if (mixed && filter->mFadeGain != filter->mFadeTarget)
				done = false;
		}
		FOR_ALL_VOICES_POST
		return done;
	}

	void Soloud::oscillateFilterParameter(handle aVoiceHandle, unsigned int aFilterId, unsigned int aAttributeId, float aFrom, float aTo, double aTime)
	{
		if (aFilterId >= FILTERS_PER_STREAM)
			return;

		if (aVoiceHandle == 0)
		{
			lockAudioMutex_internal();
			lockGlobalFilters_internal();
			if (mFilterInstance[aFilterId])
			{
				time t = (isRenderAheadEnabled() && mRenderRing.isInited())
					? playheadTimeLocked_internal()
					: mStreamTime;
				mFilterInstance[aFilterId]->oscillateFilterParameter(aAttributeId, aFrom, aTo, aTime, t);
			}
			unlockGlobalFilters_internal();
			unlockAudioMutex_internal();
			return;
		}

		FOR_ALL_VOICES_PRE
		if (mVoice[ch] &&
			mVoice[ch]->mFilter[aFilterId])
		{
			mVoice[ch]->mFilter[aFilterId]->oscillateFilterParameter(aAttributeId, aFrom, aTo, aTime, mStreamTime);
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		}
		FOR_ALL_VOICES_POST
	}

}
