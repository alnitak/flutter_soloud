/*
* SoLoud audio engine
*
* Mix checkpoints (flutter_soloud "Option B" retrofit, Phase 2 of
* OPTION_B_RETROACTIVE_REMIX_PLAN.md): capture and restore of the full mixer
* state at mix-quantum boundaries, so a retroactive event can roll the engine
* back and re-mix bit-identically.
*
* Capture runs on the audio thread at the end of mix_internal, under the
* audio mutex, so it must not allocate: the pool and all its buffers are
* pre-sized by allocateCheckpoints_internal() and reused in place. Filters
* and sources that support snapshotting keep their state in heap objects
* (captureState()/captureSourceState()); a capture refills the objects of the
* checkpoint slot it overwrites, or spares left by ended voices, in place
* (captureStateInto()/captureSourceStateInto()), so it only allocates while
* the number of snapshotted voices grows.
*
* Fader hazard (invariant respected by both capture and restore): Fader::get()
* treats a time before mStartTime as a clock rollover and restarts the fade
* (soloud_fader.cpp). Re-mixing must therefore always restore the full fader
* POD before any fader is ticked against restored-past times; faders are
* copied by value here and never re-created.
*/

#include <math.h> // fabs
// ###### flutter_soloud local patch (voice snapshot allocation) ######
#include <new>
#include <stdio.h> // fprintf (debug log)
#include <string.h> // memcpy, memset

#include "soloud.h"
#include "soloud_audiosource.h"
#include "soloud_checkpoint.h"
// ###### flutter_soloud local patch (time stretch) ######
#include "soloud_timestretch.h"
#include "soloud_musicstretch.h"
// ###### flutter_soloud local patch (scratch) ######
#include "soloud_disc.h"

namespace SoLoud
{
	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// Duration used for retroactive parameter changes: long enough to keep
	// Fader::get() off its 0-duration NaN path, short enough to be a step at
	// quantum-tick granularity (~4 samples at 44.1 kHz).
	static const double RETRO_FADE_TIME = 1e-4;

	// ###### flutter_soloud local patch (fade starting values) ######
	// The value a voice parameter has at voice time aTime: what its fader
	// gives then, or aSet when no fader is running. Evaluates a copy, since
	// Fader::get() updates the fader.
	static float faderValueAt(const Fader &aFader, float aSet, time aTime)
	{
		if (aFader.mActive <= 0)
			return aSet;
		Fader f = aFader;
		return f.get(aTime);
	}

	// ###### flutter_soloud local patch (reverse) ######
	// With the render-ahead ring a speed set at once is a fade of
	// RETRO_FADE_TIME, which starts with a mix quantum that may be still to
	// come: until then the voice has the speed before it.
	float Soloud::lastSetSpeed_internal(unsigned int aVoice) const
	{
		const AudioSourceInstance *voice = mVoice[aVoice];
		const Fader &fader = voice->mRelativePlaySpeedFader;
		if ((fader.mActive == 1 || fader.mActive == 3) && fader.mTime <= RETRO_FADE_TIME)
			return fader.mTo;
		return voice->signedPlaySpeed();
	}

	// Delete the heap snapshots owned by a checkpoint slot, preparing it for
	// reuse or teardown. CheckpointVoice/MixCheckpoint stay POD-copyable on
	// purpose (no destructors), so cleanup is explicit.
	static void releaseCheckpointStorage(MixCheckpoint &aCheckpoint)
	{
		unsigned int i;
		size_t v;
		for (v = 0; v < aCheckpoint.mVoices.size(); v++)
		{
			CheckpointVoice &voice = aCheckpoint.mVoices[v];
			for (i = 0; i < FILTERS_PER_STREAM; i++)
			{
				delete voice.mFilterState[i];
				voice.mFilterState[i] = NULL;
			}
			delete voice.mSourceState;
			voice.mSourceState = NULL;
			// ###### flutter_soloud local patch (time stretch) ######
			delete voice.mStretchState;
			voice.mStretchState = NULL;
		}
		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			delete aCheckpoint.mFilterState[i];
			aCheckpoint.mFilterState[i] = NULL;
		}
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// Hand the heap snapshots owned by a journal entry's birth record to the
	// spare pools.
	static void releaseJournalEntry(Soloud &aSoloud, RetroJournalEntry &aEntry)
	{
		if (aEntry.mType != RetroJournalEntry::BIRTH)
			return;
		unsigned int i;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			aSoloud.mFilterSnapshotSpares.give(aEntry.mBirth.mFilterState[i]);
			aEntry.mBirth.mFilterState[i] = NULL;
		}
		aSoloud.mSourceSnapshotSpares.give(aEntry.mBirth.mSourceState);
		aEntry.mBirth.mSourceState = NULL;
		// ###### flutter_soloud local patch (time stretch) ######
		aSoloud.mFilterSnapshotSpares.give(aEntry.mBirth.mStretchState);
		aEntry.mBirth.mStretchState = NULL;
	}

	// Time of the oldest checkpoint a rollback can still target (0 when the
	// pool is empty or unwritten). Journal entries at or before this time can
	// never be replayed again and are pruned.
	static time oldestRetainedCheckpointTime(Soloud &aSoloud)
	{
		time oldest = 0;
		bool found = false;
		unsigned int i;
		for (i = 0; i < aSoloud.mCheckpointPool.size(); i++)
		{
			const MixCheckpoint &cp = aSoloud.mCheckpointPool[i];
			if (cp.mSerial == 0 ||
				cp.mSerial + aSoloud.mCheckpointPool.size() <= aSoloud.mCheckpointCounter)
				continue;
			if (!found || cp.mTime < oldest)
			{
				oldest = cp.mTime;
				found = true;
			}
		}
		return found ? oldest : 0;
	}

	// Drop journal entries that can never be replayed again (see above).
	// Entries exactly AT the oldest retained checkpoint time are kept: a
	// rollback to that checkpoint still needs them (replay is >= based).
	// Runs on API-call threads under the audio mutex.
	static void pruneJournal(Soloud &aSoloud)
	{
		const time oldest = oldestRetainedCheckpointTime(aSoloud);
		size_t dropCount = 0;
		while (dropCount < aSoloud.mRetroJournal.size() &&
			aSoloud.mRetroJournal[dropCount].mTime < oldest)
		{
			releaseJournalEntry(aSoloud, aSoloud.mRetroJournal[dropCount]);
			dropCount++;
		}
		if (dropCount > 0)
		{
			aSoloud.mRetroJournal.erase(
				aSoloud.mRetroJournal.begin(),
				aSoloud.mRetroJournal.begin() + dropCount);
		}
	}

	// Insert an entry keeping the journal sorted by event time. When full,
	// the oldest entry is dropped (a later rollback that needed it degrades
	// to legacy behavior). Runs under the audio mutex; never allocates
	// beyond the reserved capacity.
	static void insertJournalEntry(Soloud &aSoloud, RetroJournalEntry &aEntry)
	{
		pruneJournal(aSoloud);
		size_t pos = aSoloud.mRetroJournal.size();
		while (pos > 0 &&
			(aSoloud.mRetroJournal[pos - 1].mTime > aEntry.mTime ||
			 (aSoloud.mRetroJournal[pos - 1].mTime == aEntry.mTime &&
			  aEntry.mType == RetroJournalEntry::BIRTH &&
			  aSoloud.mRetroJournal[pos - 1].mType != RetroJournalEntry::BIRTH)))
			pos--;
		if (aSoloud.mRetroJournal.size() >= RETRO_JOURNAL_CAPACITY)
		{
			releaseJournalEntry(aSoloud, aSoloud.mRetroJournal.front());
			aSoloud.mRetroJournal.erase(aSoloud.mRetroJournal.begin());
			if (pos > 0)
				pos--;
		}
		aSoloud.mRetroJournal.insert(aSoloud.mRetroJournal.begin() + pos, aEntry);
	}

	// ###### flutter_soloud local patch (retroactive start) ######
	// Move the journaled birth of a voice to another event time, keeping the
	// state it was born with: as if it had been put into the mix at
	// aInsertTime, to start at aTime. Returns false when the voice has no
	// birth in the journal.
	static bool moveBirthEntry(Soloud &aSoloud, unsigned int aSlot, unsigned int aPlayIndex, time aTime, time aInsertTime)
	{
		size_t i;
		for (i = 0; i < aSoloud.mRetroJournal.size(); i++)
		{
			const RetroJournalEntry &e = aSoloud.mRetroJournal[i];
			if (e.mType != RetroJournalEntry::BIRTH || e.mSlot != aSlot ||
				e.mPlayIndex != aPlayIndex)
				continue;
			RetroJournalEntry moved = e;
			moved.mTime = aTime;
			moved.mSnapshotEngineTime = aInsertTime;
			moved.mBirth.mDelaySamples = (unsigned int)floor(
				(aTime - aInsertTime) * (time)aSoloud.mSamplerate + 0.5);
			// ###### flutter_soloud local patch (held voice replay) ######
			// No checkpoint captured so far has the voice start there.
			moved.mStamp = aSoloud.mCheckpointCaptures;
			aSoloud.mRetroJournal.erase(aSoloud.mRetroJournal.begin() + i);
			insertJournalEntry(aSoloud, moved);
			return true;
		}
		return false;
	}

	// The time a voice is started at by the rollback retroactiveBegin_internal
	// just prepared: the event time, moved after the crossfade the rewrite
	// begins with (see mRemixFirstCleanPos), so the voice is heard from its
	// first sample at full level. Costs RETRO_REWRITE_CROSSFADE_FRAMES of
	// latency for a voice that starts now.
	static time startAfterCrossfade(Soloud &aSoloud)
	{
		if (aSoloud.mRemixEventPos < aSoloud.mRemixFirstCleanPos)
		{
			// mRemixStartPos is still the checkpoint's ring position here.
			aSoloud.mRemixEventPos = aSoloud.mRemixFirstCleanPos;
			aSoloud.mRemixEventTime = aSoloud.mRemixCheckpointTime +
				(time)(aSoloud.mRemixEventPos - aSoloud.mRemixStartPos) /
				(time)aSoloud.mSamplerate;
		}
		return aSoloud.mRemixEventTime;
	}

	// Whether the journaled birth of a voice can be replayed.
	static bool birthEntryRestorable(const Soloud &aSoloud, unsigned int aSlot, unsigned int aPlayIndex)
	{
		size_t i;
		for (i = 0; i < aSoloud.mRetroJournal.size(); i++)
		{
			const RetroJournalEntry &e = aSoloud.mRetroJournal[i];
			if (e.mType == RetroJournalEntry::BIRTH && e.mSlot == aSlot &&
				e.mPlayIndex == aPlayIndex)
				return e.mRestorable;
		}
		return false;
	}

	// Allocate (or free, when aPoolSize == 0) the circular checkpoint pool.
	// All buffers are pre-sized here so capture never grows a vector on the
	// audio path.
	void Soloud::allocateCheckpoints_internal(unsigned int aPoolSize)
	{
		releaseCheckpoints_internal();
		if (aPoolSize == 0)
			return;

		mCheckpointPool.resize(aPoolSize);
		mCheckpointWriteIndex = 0;
		mCheckpointCounter = 0;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// Preallocate the in-window event journal; journal writes happen on
		// API-call threads under the audio mutex and must not grow it.
		mRetroJournal.reserve(RETRO_JOURNAL_CAPACITY);
		unsigned int i, j;
		mCheckpointRecycle.clear();
		mCheckpointRecycle.reserve(mMaxActiveVoices > 128 ? mMaxActiveVoices : 128);
		// Room for the snapshots of every voice a checkpoint slot can hold,
		// twice over, per snapshot type.
		const unsigned int spares = 2 * (mMaxActiveVoices > 128 ? mMaxActiveVoices : 128);
		mSourceSnapshotSpares.reserve(spares);
		// ###### flutter_soloud local patch (time stretch) ######
		// The snapshots of MusicStretches, of every format, share a group,
		// and a voice keeps one for each checkpoint and two more: room for
		// MUSIC_SNAPSHOT_ROOM of them (about 500 MB in stereo at 48 kHz).
		// setVoicePreservePitch_internal() makes no more than that, so that
		// what comes back to the spares is kept, not deleted.
		mFilterSnapshotSpares.reserve(spares > MUSIC_SNAPSHOT_ROOM ? spares : MUSIC_SNAPSHOT_ROOM);
		for (i = 0; i < aPoolSize; i++)
		{
			MixCheckpoint &cp = mCheckpointPool[i];
			const unsigned int voiceCapacity = mMaxActiveVoices > 128 ? mMaxActiveVoices : 128;
			cp.mVoices.reserve(voiceCapacity);
			// The resample pool holds 2 blocks per active voice.
			cp.mResampleBlocks.reserve(voiceCapacity * 2);
			for (j = 0; j < voiceCapacity * 2; j++)
			{
				// Pre-size the block content buffers; capture fills only the
				// live region.
				cp.mResampleBlocks.push_back(CheckpointResampleBlock());
				cp.mResampleBlocks[j].mData.resize(SAMPLE_GRANULARITY * MAX_CHANNELS);
			}
			for (j = 0; j < FILTERS_PER_STREAM; j++)
				cp.mFilterState[j] = NULL;
		}
	}

	void Soloud::releaseCheckpoints_internal()
	{
		unsigned int i;
		for (i = 0; i < mCheckpointPool.size(); i++)
			releaseCheckpointStorage(mCheckpointPool[i]);
		mCheckpointPool.clear();
		mCheckpointWriteIndex = 0;
		mCheckpointCounter = 0;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		for (i = 0; i < mRetroJournal.size(); i++)
			releaseJournalEntry(*this, mRetroJournal[i]);
		mRetroJournal.clear();
		mSourceSnapshotSpares.clear();
		mFilterSnapshotSpares.clear();
		// ###### flutter_soloud local patch (retired voices) ######
		// Without checkpoints there is no rollback to keep a voice for.
		releaseRetiredVoices_internal();
	}

	// ###### flutter_soloud local patch (retired voices) ######

	int Soloud::findRetiredVoice_internal(unsigned int aSlot, unsigned int aPlayIndex) const
	{
		unsigned int i;
		for (i = 0; i < mRetiredVoiceCount; i++)
		{
			if (mRetiredVoice[i].mSlot == aSlot && mRetiredVoice[i].mPlayIndex == aPlayIndex)
				return (int)i;
		}
		return -1;
	}

	AudioSourceInstance *Soloud::rollbackVoice_internal(unsigned int aSlot, unsigned int aPlayIndex) const
	{
		if (aSlot >= VOICE_COUNT)
			return NULL;
		if (mVoice[aSlot] != NULL)
			return mVoice[aSlot]->mPlayIndex == aPlayIndex ? mVoice[aSlot] : NULL;
		const int r = findRetiredVoice_internal(aSlot, aPlayIndex);
		return r < 0 ? NULL : mRetiredVoice[r].mInstance;
	}

	bool Soloud::isVoiceSlotReserved_internal(unsigned int aSlot) const
	{
		unsigned int i;
		for (i = 0; i < mRetiredVoiceCount; i++)
		{
			if (mRetiredVoice[i].mSlot == aSlot)
				return true;
		}
		return false;
	}

	bool Soloud::retireVoice_internal(AudioSourceInstance *aVoice, unsigned int aSlot, time aEndTime, bool aExactEnd, bool aHeld)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (aVoice == NULL || aSlot >= VOICE_COUNT || mCheckpointPool.empty() ||
			!mRenderRing.isInited())
			return false;
		if (!aHeld && !aVoice->canBeRetired())
			return false;
		if (!mRemixing)
			purgeRetiredVoices_internal();
		// ###### flutter_soloud local patch (retroactive start) ######
		// The last place is for the voice a retroactive start is placing.
		if (mRetiredVoiceCount >= RETRO_RETIRED_CAPACITY + (aHeld ? 1u : 0u))
		{
			// Make room: the voice that ended first is the one a rollback
			// is least likely to reach.
			int oldest = -1;
			unsigned int i;
			for (i = 0; i < mRetiredVoiceCount; i++)
			{
				const RetiredVoice &r = mRetiredVoice[i];
				if (!r.mInTable && !r.mHeld &&
					(oldest < 0 || r.mEndTime < mRetiredVoice[oldest].mEndTime))
					oldest = (int)i;
			}
			if (oldest < 0)
				return false;
			releaseRetiredVoice_internal((unsigned int)oldest);
		}
		RetiredVoice &r = mRetiredVoice[mRetiredVoiceCount++];
		r.mInstance = aVoice;
		r.mSlot = aSlot;
		r.mPlayIndex = aVoice->mPlayIndex;
		r.mEndTime = aEndTime;
		r.mExactEnd = aExactEnd;
		r.mInTable = false;
		r.mHeld = aHeld;
		// A rollback gives the instance the state it had at the checkpoint,
		// or at its birth. A countdown left here would pass for a stop
		// scheduled since (see restoreMixCheckpoint_internal()), and the
		// resample blocks belong to other voices by then.
		aVoice->mStopSamplesLeft = -1;
		// ###### flutter_soloud local patch (stop fade) ######
		// A voice cut inside a quantum by its scheduled stop is cut there
		// again when a rollback plays it once more (aExactEnd), with the
		// fade that stop had. Any other end has none.
		if (!aExactEnd)
			aVoice->mStopFadeSamples = 0;
		aVoice->mResampleData[0] = NULL;
		aVoice->mResampleData[1] = NULL;
		return true;
	}

	void Soloud::resurrectRetiredVoice_internal(unsigned int aIndex)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		RetiredVoice &r = mRetiredVoice[aIndex];
		if (r.mInTable)
			return;
		SOLOUD_ASSERT(mVoice[r.mSlot] == NULL);
		mVoice[r.mSlot] = r.mInstance;
		if (r.mSlot + 1 > mHighestVoice)
			mHighestVoice = r.mSlot + 1;
		r.mInTable = true;
		mActiveVoiceDirty = true;
	}

	void Soloud::unresurrectRetiredVoice_internal(unsigned int aIndex)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		RetiredVoice &r = mRetiredVoice[aIndex];
		if (!r.mInTable)
			return;
		AudioSourceInstance *v = r.mInstance;
		if (mVoice[r.mSlot] == v)
			mVoice[r.mSlot] = NULL;
		unsigned int i;
		for (i = 0; i < mMaxActiveVoices; i++)
		{
			if (mResampleDataOwner[i] == v)
				mResampleDataOwner[i] = NULL;
		}
		v->mStopSamplesLeft = -1;
		v->mResampleData[0] = NULL;
		v->mResampleData[1] = NULL;
		r.mInTable = false;
		mActiveVoiceDirty = true;
	}

	void Soloud::releaseRetiredVoice_internal(unsigned int aIndex)
	{
		SOLOUD_ASSERT(aIndex < mRetiredVoiceCount && !mRetiredVoice[aIndex].mInTable);
		delete mRetiredVoice[aIndex].mInstance;
		mRetiredVoice[aIndex] = mRetiredVoice[--mRetiredVoiceCount];
	}

	void Soloud::purgeRetiredVoices_internal()
	{
		if (mRetiredVoiceCount == 0)
			return;
		// A rollback restores a retained checkpoint. A voice that ended
		// before the oldest of them is in none, and no re-mix reaches back
		// to where it played.
		const time oldest = oldestRetainedCheckpointTime(*this);
		unsigned int i = 0;
		while (i < mRetiredVoiceCount)
		{
			const RetiredVoice &r = mRetiredVoice[i];
			if (!r.mInTable && !r.mHeld && r.mEndTime < oldest)
				releaseRetiredVoice_internal(i);
			else
				i++;
		}
	}

	void Soloud::releaseRetiredVoicesOfSource_internal(unsigned int aAudioSourceID)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		unsigned int i = 0;
		while (i < mRetiredVoiceCount)
		{
			const RetiredVoice &r = mRetiredVoice[i];
			if (!r.mInTable && r.mInstance->mAudioSourceID == aAudioSourceID)
				releaseRetiredVoice_internal(i);
			else
				i++;
		}
	}

	void Soloud::releaseRetiredVoices_internal()
	{
		// Not under the audio mutex when the engine is torn down: nothing
		// mixes by then. Never during a re-mix, so none is in the table.
		while (mRetiredVoiceCount > 0)
		{
			mRetiredVoiceCount--;
			delete mRetiredVoice[mRetiredVoiceCount].mInstance;
		}
	}

	// Take the filter snapshot the previous capture recorded for the same
	// voice instance and filter slot out of aRecycle (ownership passes to the
	// caller), or return NULL.
	static FilterStateSnapshot *takeRecycledFilterState(std::vector<CheckpointVoice> *aRecycle,
		const int *aRecycleIdxBySlot, unsigned int aSlot, unsigned int aPlayIndex, unsigned int aFilter)
	{
		if (aRecycle == NULL)
			return NULL;
		if (aRecycleIdxBySlot != NULL && aSlot < VOICE_COUNT)
		{
			const int idx = aRecycleIdxBySlot[aSlot];
			if (idx < 0)
				return NULL;
			CheckpointVoice &old = (*aRecycle)[(size_t)idx];
			if (old.mSlot == aSlot && old.mPlayIndex == aPlayIndex)
			{
				FilterStateSnapshot *s = old.mFilterState[aFilter];
				old.mFilterState[aFilter] = NULL;
				return s;
			}
			return NULL;
		}
		size_t v;
		for (v = 0; v < aRecycle->size(); v++)
		{
			CheckpointVoice &old = (*aRecycle)[v];
			if (old.mSlot == aSlot && old.mPlayIndex == aPlayIndex)
			{
				FilterStateSnapshot *s = old.mFilterState[aFilter];
				old.mFilterState[aFilter] = NULL;
				return s;
			}
		}
		return NULL;
	}

	// Take the source snapshot the previous capture recorded for the same
	// voice instance out of aRecycle (ownership passes to the caller), or
	// return NULL.
	static SourceStateSnapshot *takeRecycledSourceState(std::vector<CheckpointVoice> *aRecycle,
		const int *aRecycleIdxBySlot, unsigned int aSlot, unsigned int aPlayIndex)
	{
		if (aRecycle == NULL)
			return NULL;
		if (aRecycleIdxBySlot != NULL && aSlot < VOICE_COUNT)
		{
			const int idx = aRecycleIdxBySlot[aSlot];
			if (idx < 0)
				return NULL;
			CheckpointVoice &old = (*aRecycle)[(size_t)idx];
			if (old.mSlot == aSlot && old.mPlayIndex == aPlayIndex)
			{
				SourceStateSnapshot *s = old.mSourceState;
				old.mSourceState = NULL;
				return s;
			}
			return NULL;
		}
		size_t v;
		for (v = 0; v < aRecycle->size(); v++)
		{
			CheckpointVoice &old = (*aRecycle)[v];
			if (old.mSlot == aSlot && old.mPlayIndex == aPlayIndex)
			{
				SourceStateSnapshot *s = old.mSourceState;
				old.mSourceState = NULL;
				return s;
			}
		}
		return NULL;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	// Take the time stretch snapshot the previous capture recorded for the
	// same voice instance out of aRecycle (ownership passes to the caller),
	// or return NULL.
	static FilterStateSnapshot *takeRecycledStretchState(std::vector<CheckpointVoice> *aRecycle,
		const int *aRecycleIdxBySlot, unsigned int aSlot, unsigned int aPlayIndex)
	{
		if (aRecycle == NULL)
			return NULL;
		size_t v;
		if (aRecycleIdxBySlot != NULL && aSlot < VOICE_COUNT)
		{
			const int idx = aRecycleIdxBySlot[aSlot];
			if (idx < 0)
				return NULL;
			v = (size_t)idx;
		}
		else
		{
			for (v = 0; v < aRecycle->size(); v++)
			{
				if ((*aRecycle)[v].mSlot == aSlot && (*aRecycle)[v].mPlayIndex == aPlayIndex)
					break;
			}
			if (v == aRecycle->size())
				return NULL;
		}
		CheckpointVoice &old = (*aRecycle)[v];
		if (old.mSlot != aSlot || old.mPlayIndex != aPlayIndex)
			return NULL;
		FilterStateSnapshot *s = old.mStretchState;
		old.mStretchState = NULL;
		return s;
	}

	// Fill aVoiceState with the full mix-relevant POD state of the voice at
	// aSlot, plus owned heap snapshots of its filter instances and source
	// consumption state. Shared by checkpoint capture and journal births.
	// aRecycle (may be NULL) holds snapshots of an earlier capture to refill
	// in place instead of allocating new ones.
	static void fillCheckpointVoice(Soloud &aSoloud, CheckpointVoice &cv, unsigned int aSlot,
		std::vector<CheckpointVoice> *aRecycle = NULL, const int *aRecycleIdxBySlot = NULL)
	{
		AudioSourceInstance *v = aSoloud.mVoice[aSlot];
		unsigned int i;

		cv.mSlot = aSlot;
		cv.mHandle = aSoloud.getHandleFromVoice_internal(aSlot);
		cv.mPlayIndex = v->mPlayIndex;
		cv.mLoopCount = v->mLoopCount;
		cv.mFlags = v->mFlags;
		cv.mPan = v->mPan;
		for (i = 0; i < MAX_CHANNELS; i++)
		{
			cv.mChannelVolume[i] = v->mChannelVolume[i];
			cv.mCurrentChannelVolume[i] = v->mCurrentChannelVolume[i];
		}
		cv.mSetVolume = v->mSetVolume;
		cv.mOverallVolume = v->mOverallVolume;
		cv.mSamplerate = v->mSamplerate;
		cv.mChannels = v->mChannels;
		cv.mSetRelativePlaySpeed = v->mSetRelativePlaySpeed;
		cv.mOverallRelativePlaySpeed = v->mOverallRelativePlaySpeed;
		// ###### flutter_soloud local patch (time stretch) ######
		cv.mResampleSpeed = v->mResampleSpeed;
		cv.mPreservePitch = v->mPreservePitch;
		cv.mStretches = v->mStretches;
		cv.mStretchLive = v->mTimeStretch != NULL;
		cv.mHeardShift = v->mHeardShift;
		cv.mHeardCarry = v->mHeardCarry;
		cv.mWraps = v->mWraps;
		cv.mWrapFrom = v->mWrapFrom;
		cv.mWrapTo = v->mWrapTo;
		cv.mBlocksRead = v->mBlocksRead;
		cv.mBusRunStart = v->mBusRunStart;
		cv.mBusRunEnd = v->mBusRunEnd;
		cv.mBusRunOf = v->mBusRunOf;
		// ###### flutter_soloud local patch (reverse) ######
		cv.mReverse = v->mReverse;
		cv.mBlockFrame = v->mBlockFrame;
		cv.mBlockLoopStart = v->mBlockLoopStart;
		cv.mBlockLoopEnd = v->mBlockLoopEnd;
		// ###### flutter_soloud local patch (scratch) ######
		cv.mDiscTime = v->mDisc != NULL ? v->mDisc->keep() : -1;
		cv.mStreamTime = v->mStreamTime;
		cv.mStreamPosition = v->mStreamPosition;
		// Faders copied by value, never re-created (see header comment).
		cv.mPanFader = v->mPanFader;
		cv.mVolumeFader = v->mVolumeFader;
		cv.mRelativePlaySpeedFader = v->mRelativePlaySpeedFader;
		cv.mPauseScheduler = v->mPauseScheduler;
		cv.mStopScheduler = v->mStopScheduler;
		cv.mActiveFader = v->mActiveFader;
		cv.mAudioSourceID = v->mAudioSourceID;
		cv.mBusHandle = v->mBusHandle;
		cv.mSrcOffset = v->mSrcOffset;
		cv.mLeftoverSamples = v->mLeftoverSamples;
		// ###### flutter_soloud local patch (voice tail) ######
		cv.mSourceDrained = v->mSourceDrained;
		// ###### flutter_soloud local patch (filter tail) ######
		cv.mSilentFrames = v->mSilentFrames;
		cv.mDelaySamples = v->mDelaySamples;
		cv.mStopSamplesLeft = v->mStopSamplesLeft;
		// ###### flutter_soloud local patch (declick) ######
		cv.mDeclickGain = v->mDeclickGain;
		cv.mDeclickTarget = v->mDeclickTarget;
		cv.mDeclickSamplesLeft = v->mDeclickSamplesLeft;
		cv.mDeclickDelaySamples = v->mDeclickDelaySamples;
		cv.mDeclickAction = v->mDeclickAction;
		// ###### flutter_soloud local patch (virtual voice fade in) ######
		cv.mLeftMix = v->mLeftMix;
		// ###### flutter_soloud local patch (gap fade) ######
		cv.mGapHadAudio = v->mGapHadAudio;
		cv.mGapFadeInFrames = v->mGapFadeInFrames;
		cv.mGapFadeInLeft = v->mGapFadeInLeft;
		cv.mLoopPoint = v->mLoopPoint;
		cv.mLoopEndPoint = v->mLoopEndPoint;
		cv.mLoopStartFrame = v->mLoopStartFrame;
		cv.mLoopEndFrame = v->mLoopEndFrame;
		cv.mSourceSamplePosition = v->mSourceSamplePosition;
		// ###### flutter_soloud local patch (loop fade) ######
		cv.mLoopFadeTime = v->mLoopFadeTime;
		cv.mLoopFadeOutEnd = v->mLoopFadeOutEnd;
		cv.mLoopFadeOutFrames = v->mLoopFadeOutFrames;
		cv.mLoopFadeInStart = v->mLoopFadeInStart;
		cv.mLoopFadeInFrames = v->mLoopFadeInFrames;

		// Resample ping-pong pointers become pool block indices.
		for (i = 0; i < 2; i++)
		{
			cv.mResampleBlock[i] = -1;
			if (v->mResampleData[i] != NULL && aSoloud.mResampleDataBuffer.mData != NULL)
			{
				size_t off = (size_t)(v->mResampleData[i] - aSoloud.mResampleDataBuffer.mData);
				cv.mResampleBlock[i] = (int)(off / (SAMPLE_GRANULARITY * MAX_CHANNELS));
			}
		}

		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			cv.mFilterLive[i] = v->mFilter[i] != NULL;
			cv.mFilterId[i] = v->mFilter[i] != NULL ? v->mFilter[i]->mInstanceId : 0;
			// ###### flutter_soloud local patch (filter fade) ######
			cv.mFilterFadeGain[i] = v->mFilter[i] != NULL ? v->mFilter[i]->mFadeGain : 1.0f;
			cv.mFilterFadeTarget[i] = v->mFilter[i] != NULL ? v->mFilter[i]->mFadeTarget : 1.0f;
			cv.mFilterFadeTime[i] = v->mFilter[i] != NULL ? v->mFilter[i]->mFadeTime : 0;
			// Refill, in order of preference, the snapshot this same filter
			// produced last time, a spare of the same type, or allocate.
			FilterStateSnapshot *reuse = takeRecycledFilterState(aRecycle, aRecycleIdxBySlot, aSlot, v->mPlayIndex, i);
			FilterInstance *filter = v->mFilter[i];
			cv.mFilterState[i] = NULL;
			if (filter != NULL)
			{
				if (reuse != NULL && filter->captureStateInto(reuse))
				{
					cv.mFilterState[i] = reuse;
					reuse = NULL;
				}
				else
				{
					cv.mFilterState[i] = aSoloud.mFilterSnapshotSpares.take(
						[filter](FilterStateSnapshot *s) { return filter->captureStateInto(s); });
				}
				if (cv.mFilterState[i] == NULL)
					cv.mFilterState[i] = filter->captureState();
			}
			aSoloud.mFilterSnapshotSpares.give(reuse);
		}
		SourceStateSnapshot *reuse = takeRecycledSourceState(aRecycle, aRecycleIdxBySlot, aSlot, v->mPlayIndex);
		if (reuse != NULL && v->captureSourceStateInto(reuse))
		{
			cv.mSourceState = reuse;
			reuse = NULL;
		}
		else
		{
			cv.mSourceState = aSoloud.mSourceSnapshotSpares.take(
				[v](SourceStateSnapshot *s) { return v->captureSourceStateInto(s); });
		}
		if (cv.mSourceState == NULL)
			cv.mSourceState = v->captureSourceState();
		aSoloud.mSourceSnapshotSpares.give(reuse);
		// ###### flutter_soloud local patch (time stretch) ######
		// As a filter: the snapshot this voice's stretch filled last time, a
		// spare of the same type, or a new one. Only a snapshot with room for
		// all the stretch can hold: one that fits only what it holds now (at
		// speed 1 it holds nothing) would have to be replaced, by an
		// allocation, as soon as it holds more.
		FilterStateSnapshot *stretchReuse = takeRecycledStretchState(aRecycle, aRecycleIdxBySlot, aSlot, v->mPlayIndex);
		TimeStretch *stretch = v->mTimeStretch;
		cv.mStretchState = NULL;
		if (stretch != NULL)
		{
			if (stretch->fitsSnapshot(stretchReuse) && stretch->captureStateInto(stretchReuse))
			{
				cv.mStretchState = stretchReuse;
				stretchReuse = NULL;
			}
			else
			{
				// Those of MusicStretches of other formats do not fit, and
				// may lie above (setVoicePreservePitch_internal() counts
				// all those that fit).
				cv.mStretchState = aSoloud.mFilterSnapshotSpares.take(
					[stretch](FilterStateSnapshot *s) { return stretch->fitsSnapshot(s); },
					[stretch](FilterStateSnapshot *s) { return stretch->captureStateInto(s); });
			}
			if (cv.mStretchState == NULL)
				cv.mStretchState = stretch->captureState();
		}
		aSoloud.mFilterSnapshotSpares.give(stretchReuse);
	}

	// Whether a voice described by a snapshot can be re-mixed bit-exactly:
	// its source and every live filter instance produced a complete snapshot.
	// A re-mix runs the voice's DSP over the rolled-back window a second time;
	// without a complete snapshot that DSP would continue from state already
	// advanced past the window (delay lines, envelopes, oscillator phase, a
	// user callback's or VST3 plugin's internal state) and the rewritten
	// audio would not match what was already heard. Such a rollback degrades
	// to legacy (going-forward) placement instead.
	// Paused voices are exempt: neither their source nor their filters run
	// while paused (the mix skips them), so their state does not advance.
	static bool voiceSnapshotRestorable(const CheckpointVoice &aVoiceState)
	{
		if (aVoiceState.mFlags & AudioSourceInstance::PAUSED)
			return true;
		if (aVoiceState.mSourceState == NULL || !aVoiceState.mSourceState->mComplete)
			return false;
		// ###### flutter_soloud local patch (time stretch) ######
		if (aVoiceState.mStretchLive &&
			(aVoiceState.mStretchState == NULL || !aVoiceState.mStretchState->mComplete))
			return false;
		unsigned int i;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			if (aVoiceState.mFilterLive[i] &&
				(aVoiceState.mFilterState[i] == NULL ||
				 !aVoiceState.mFilterState[i]->mComplete))
				return false;
		}
		return true;
	}

	// Whether aVoice still has exactly the filter instances aVoiceState was
	// captured with. Filter snapshots are concrete per filter type and are
	// restored with a static_cast, so a snapshot must never reach a different
	// instance (a filter removed, added, moved to another slot or replaced
	// since the capture).
	static bool voiceFiltersMatch(const CheckpointVoice &aVoiceState, const AudioSourceInstance *aVoice)
	{
		unsigned int i;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			const unsigned long long live =
				aVoice->mFilter[i] != NULL ? aVoice->mFilter[i]->mInstanceId : 0;
			if (live != aVoiceState.mFilterId[i])
				return false;
		}
		return true;
	}

	// ###### flutter_soloud local patch (filter fade) ######
	// Put the fade of the filter in slot aSlot back where the snapshot has
	// it, when the slot still holds the instance the snapshot was taken of.
	static void restoreFilterFade(const CheckpointVoice &aVoiceState, AudioSourceInstance *aVoice, unsigned int aSlot)
	{
		FilterInstance *filter = aVoice->mFilter[aSlot];
		if (filter == NULL || filter->mInstanceId != aVoiceState.mFilterId[aSlot])
			return;
		filter->mFadeGain = aVoiceState.mFilterFadeGain[aSlot];
		filter->mFadeTarget = aVoiceState.mFilterFadeTarget[aSlot];
		filter->mFadeTime = aVoiceState.mFilterFadeTime[aSlot];
	}

	// ###### flutter_soloud local patch (time stretch) ######
	// Put the time stretch of the voice back where the snapshot has it. A
	// voice keeps its stretch until it ends, so one captured without a
	// stretch had none yet: the stretch the voice got since is emptied. One
	// captured with a stretch and without its state (no memory for it) is
	// restored only while paused (see voiceSnapshotRestorable()): its
	// stretch has not moved since.
	static void restoreTimeStretch(const CheckpointVoice &aVoiceState, AudioSourceInstance *aVoice)
	{
		TimeStretch *stretch = aVoice->mTimeStretch;
		if (stretch == NULL)
			return;
		if (aVoiceState.mStretchState != NULL)
			stretch->restoreState(aVoiceState.mStretchState);
		else if (!aVoiceState.mStretchLive)
			stretch->reset();
	}

	// Copy the POD fields of a voice snapshot back onto a live instance.
	// Handles, resample pointers, filter instance pointers and source/filter
	// heap snapshots are NOT touched here (the callers handle them).
	static void applyCheckpointVoice(const CheckpointVoice &cv, AudioSourceInstance *v)
	{
		unsigned int i;
		v->mLoopCount = cv.mLoopCount;
		v->mFlags = cv.mFlags;
		v->mPan = cv.mPan;
		for (i = 0; i < MAX_CHANNELS; i++)
		{
			v->mChannelVolume[i] = cv.mChannelVolume[i];
			v->mCurrentChannelVolume[i] = cv.mCurrentChannelVolume[i];
		}
		v->mSetVolume = cv.mSetVolume;
		v->mOverallVolume = cv.mOverallVolume;
		v->mSamplerate = cv.mSamplerate;
		v->mChannels = cv.mChannels;
		v->mSetRelativePlaySpeed = cv.mSetRelativePlaySpeed;
		v->mOverallRelativePlaySpeed = cv.mOverallRelativePlaySpeed;
		// ###### flutter_soloud local patch (time stretch) ######
		v->mResampleSpeed = cv.mResampleSpeed;
		v->mPreservePitch = cv.mPreservePitch;
		v->mStretches = cv.mStretches;
		v->mHeardShift = cv.mHeardShift;
		v->mHeardCarry = cv.mHeardCarry;
		v->mWraps = cv.mWraps;
		v->mWrapFrom = cv.mWrapFrom;
		v->mWrapTo = cv.mWrapTo;
		v->mBlocksRead = cv.mBlocksRead;
		v->mBusRunStart = cv.mBusRunStart;
		v->mBusRunEnd = cv.mBusRunEnd;
		v->mBusRunOf = cv.mBusRunOf;
		// ###### flutter_soloud local patch (reverse) ######
		v->mReverse = cv.mReverse;
		v->mBlockFrame = cv.mBlockFrame;
		v->mBlockLoopStart = cv.mBlockLoopStart;
		v->mBlockLoopEnd = cv.mBlockLoopEnd;
		// ###### flutter_soloud local patch (scratch) ######
		// The state is there: the disc keeps one for each checkpoint, and a
		// voice that got its disc later is not restored from this one (see
		// voiceStateChanged_internal()).
		if (v->mDisc != NULL && !v->mDisc->restore(cv.mDiscTime))
			v->mDisc->stop();
		v->mStreamTime = cv.mStreamTime;
		v->mStreamPosition = cv.mStreamPosition;
		// Faders restored by value before anything ticks them against
		// restored-past times (see the fader hazard note at the top).
		v->mPanFader = cv.mPanFader;
		v->mVolumeFader = cv.mVolumeFader;
		v->mRelativePlaySpeedFader = cv.mRelativePlaySpeedFader;
		v->mPauseScheduler = cv.mPauseScheduler;
		v->mStopScheduler = cv.mStopScheduler;
		v->mActiveFader = cv.mActiveFader;
		v->mAudioSourceID = cv.mAudioSourceID;
		v->mBusHandle = cv.mBusHandle;
		v->mSrcOffset = cv.mSrcOffset;
		v->mLeftoverSamples = cv.mLeftoverSamples;
		// ###### flutter_soloud local patch (voice tail) ######
		v->mSourceDrained = cv.mSourceDrained;
		// ###### flutter_soloud local patch (filter tail) ######
		v->mSilentFrames = cv.mSilentFrames;
		v->mDelaySamples = cv.mDelaySamples;
		if (cv.mStopSamplesLeft >= 0 || v->mStopSamplesLeft < 0)
			v->mStopSamplesLeft = cv.mStopSamplesLeft;
		// ###### flutter_soloud local patch (declick) ######
		v->mDeclickGain = cv.mDeclickGain;
		v->mDeclickTarget = cv.mDeclickTarget;
		v->mDeclickSamplesLeft = cv.mDeclickSamplesLeft;
		v->mDeclickDelaySamples = cv.mDeclickDelaySamples;
		v->mDeclickAction = cv.mDeclickAction;
		// ###### flutter_soloud local patch (virtual voice fade in) ######
		v->mLeftMix = cv.mLeftMix;
		// ###### flutter_soloud local patch (gap fade) ######
		v->mGapHadAudio = cv.mGapHadAudio;
		v->mGapFadeInFrames = cv.mGapFadeInFrames;
		v->mGapFadeInLeft = cv.mGapFadeInLeft;
		v->mLoopPoint = cv.mLoopPoint;
		v->mLoopEndPoint = cv.mLoopEndPoint;
		v->mLoopStartFrame = cv.mLoopStartFrame;
		v->mLoopEndFrame = cv.mLoopEndFrame;
		v->mSourceSamplePosition = cv.mSourceSamplePosition;
		// ###### flutter_soloud local patch (loop fade) ######
		v->mLoopFadeTime = cv.mLoopFadeTime;
		v->mLoopFadeOutEnd = cv.mLoopFadeOutEnd;
		v->mLoopFadeOutFrames = cv.mLoopFadeOutFrames;
		v->mLoopFadeInStart = cv.mLoopFadeInStart;
		v->mLoopFadeInFrames = cv.mLoopFadeInFrames;
		// mBaseSamplerate is immutable; mFilter pointers are instance
		// identity.
	}

	// Snapshot one voice into aCheckpoint. Appends to mVoices; the caller
	// guarantees capacity (no allocation on the audio path).
	static void captureVoice(Soloud &aSoloud, MixCheckpoint &aCheckpoint, unsigned int aSlot,
		std::vector<CheckpointVoice> *aRecycle, const int *aRecycleIdxBySlot)
	{
		CheckpointVoice cv;
		fillCheckpointVoice(aSoloud, cv, aSlot, aRecycle, aRecycleIdxBySlot);
		aCheckpoint.mVoices.push_back(cv);
	}

	void Soloud::captureMixCheckpoint_internal()
	{
		if (mCheckpointPool.empty())
			return;

		unsigned int targetIndex = mCheckpointWriteIndex;
		bool foundExisting = false;
		if (mRemixing)
		{
			unsigned int k;
			for (k = 0; k < mCheckpointPool.size(); k++)
			{
				if (mCheckpointPool[k].mSerial != 0 &&
					fabs(mCheckpointPool[k].mTime - mStreamTime) < 1e-6)
				{
					targetIndex = k;
					foundExisting = true;
					break;
				}
			}
		}

		if (!foundExisting)
		{
			mCheckpointWriteIndex = (mCheckpointWriteIndex + 1) % (unsigned int)mCheckpointPool.size();
			mCheckpointCounter++;
		}

		MixCheckpoint &cp = mCheckpointPool[targetIndex];
		// Set the slot's previous voices aside (swap keeps both vectors'
		// reserved capacity, so nothing allocates) so their snapshots can be
		// refilled below by the same voices. The snapshots of voices that have
		// ended since become spares right away, for voices started since.
		mCheckpointRecycle.clear();
		std::swap(cp.mVoices, mCheckpointRecycle);
		int recycleIdxBySlot[VOICE_COUNT];
		if (mHighestVoice > 0)
			memset(recycleIdxBySlot, -1, sizeof(int) * mHighestVoice);
		{
			size_t r;
			unsigned int f;
			for (r = 0; r < mCheckpointRecycle.size(); r++)
			{
				CheckpointVoice &old = mCheckpointRecycle[r];
				if (old.mSlot < mHighestVoice && mVoice[old.mSlot] != NULL &&
					mVoice[old.mSlot]->mPlayIndex == old.mPlayIndex)
				{
					recycleIdxBySlot[old.mSlot] = (int)r;
					continue;
				}
				mSourceSnapshotSpares.give(old.mSourceState);
				old.mSourceState = NULL;
				for (f = 0; f < FILTERS_PER_STREAM; f++)
				{
					mFilterSnapshotSpares.give(old.mFilterState[f]);
					old.mFilterState[f] = NULL;
				}
				// ###### flutter_soloud local patch (time stretch) ######
				mFilterSnapshotSpares.give(old.mStretchState);
				old.mStretchState = NULL;
			}
			for (f = 0; f < FILTERS_PER_STREAM; f++)
			{
				delete cp.mFilterState[f];
				cp.mFilterState[f] = NULL;
			}
		}
		cp.mSerial = mCheckpointCounter;
		// ###### flutter_soloud local patch (held voice replay) ######
		cp.mCaptureStamp = ++mCheckpointCaptures;
		cp.mTime = mStreamTime;
		if (mMixingToRenderRing)
		{
			cp.mRingWritePosition = mRenderRing.getWritePosition() + mBufferSize;
		}
		else if (mRemixing)
		{
			cp.mRingWritePosition = mRemixStartPos;
		}
		else if (mSamplerate > 0)
		{
			long long framesMixed = (long long)floor(mStreamTime * (time)mSamplerate + 0.5);
			cp.mRingWritePosition = (unsigned long long)(framesMixed >= 0 ? framesMixed : 0);
		}
		else
		{
			cp.mRingWritePosition = 0;
		}

		// Engine-level POD state.
		// ###### flutter_soloud local patch (global volume rollback) ######
		// What the re-mixed quantum has left is not what the next one starts
		// from, if the volume was changed in between: the checkpoint has it.
		if (foundExisting)
		{
			// ###### flutter_soloud local patch (worklet global volume) ######
			storeGlobalVolume_internal(cp.mGlobalVolume);
			mGlobalVolumeFader = cp.mGlobalVolumeFader;
		}
		else
		{
			cp.mGlobalVolume = mGlobalVolume;
			cp.mGlobalVolumeFader = mGlobalVolumeFader;
		}
		cp.mHighestVoice = mHighestVoice;
		cp.mPlayIndex = mPlayIndex;
		cp.mAudioSourceID = mAudioSourceID;
		if (mActiveVoiceCount > 0)
			memcpy(cp.mActiveVoice, mActiveVoice, sizeof(unsigned int) * mActiveVoiceCount);
		cp.mActiveVoiceCount = mActiveVoiceCount;
		cp.mActiveVoiceDirty = mActiveVoiceDirty;
		unsigned int i;
		bool restorable = true;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
		{
			// Checkpoints only exist with the render-ahead ring, where the
			// global filters run post-ring at the playhead (in the device
			// callback, under their own lock): a re-mix never rolls them
			// back, so their state is not captured.
			cp.mFilterState[i] = NULL;
		}

		// Voices. Pass 1: the active (sounding) voices, so they are always
		// covered even if the total voice count exceeds the reserved
		// capacity. Pass 2: the remaining live voices (paused, inaudible) in
		// slot order, until capacity. Voices beyond capacity are treated as
		// absent on restore and left running (see restoreMixCheckpoint).
		unsigned char slotCaptured[VOICE_COUNT];
		if (mHighestVoice > 0)
			memset(slotCaptured, 0, mHighestVoice);
		const size_t capacity = cp.mVoices.capacity();
		for (i = 0; i < mActiveVoiceCount && cp.mVoices.size() < capacity; i++)
		{
			unsigned int slot = mActiveVoice[i];
			if (slot < mHighestVoice && mVoice[slot] != NULL && !slotCaptured[slot])
			{
				slotCaptured[slot] = 1;
				captureVoice(*this, cp, slot, &mCheckpointRecycle, recycleIdxBySlot);
			}
		}
		for (i = 0; i < mHighestVoice && cp.mVoices.size() < capacity; i++)
		{
			if (mVoice[i] == NULL || slotCaptured[i])
				continue;
			slotCaptured[i] = 1;
			captureVoice(*this, cp, i, &mCheckpointRecycle, recycleIdxBySlot);
		}
		// Park whatever the previous voices left unclaimed (voices beyond the
		// capture capacity, removed filters) as spares.
		{
			size_t r;
			unsigned int f;
			for (r = 0; r < mCheckpointRecycle.size(); r++)
			{
				mSourceSnapshotSpares.give(mCheckpointRecycle[r].mSourceState);
				mCheckpointRecycle[r].mSourceState = NULL;
				for (f = 0; f < FILTERS_PER_STREAM; f++)
				{
					mFilterSnapshotSpares.give(mCheckpointRecycle[r].mFilterState[f]);
					mCheckpointRecycle[r].mFilterState[f] = NULL;
				}
				// ###### flutter_soloud local patch (time stretch) ######
				mFilterSnapshotSpares.give(mCheckpointRecycle[r].mStretchState);
				mCheckpointRecycle[r].mStretchState = NULL;
			}
			mCheckpointRecycle.clear();
		}

		// Resample pool: snapshot every block that has an owner. Owner entry o
		// owns the consecutive block pair 2o and 2o+1 (see
		// mapResampleBuffers_internal). Only the live region (owner's
		// channels * SAMPLE_GRANULARITY floats, stored channel-planar
		// contiguously) is copied; the reserved blocks are reused in place.
		int ownerSlotByIdx[VOICE_COUNT];
		if (mMaxActiveVoices > 0)
			memset(ownerSlotByIdx, -1, sizeof(int) * mMaxActiveVoices);
		unsigned int liveVoices = 0;
		for (i = 0; i < mHighestVoice; i++)
		{
			AudioSourceInstance *v = mVoice[i];
			if (v == NULL)
				continue;
			liveVoices++;
			if (v->mResampleData[0] != NULL && mResampleDataBuffer.mData != NULL)
			{
				size_t off = (size_t)(v->mResampleData[0] - mResampleDataBuffer.mData);
				unsigned int pairIdx = (unsigned int)(off / (2 * SAMPLE_GRANULARITY * MAX_CHANNELS));
				if (pairIdx < mMaxActiveVoices && mResampleDataOwner[pairIdx] == v)
					ownerSlotByIdx[pairIdx] = (int)i;
			}
		}
		unsigned int usedBlocks = 0;
		for (i = 0; i < mMaxActiveVoices && usedBlocks < cp.mResampleBlocks.size(); i++)
		{
			if (mResampleDataOwner[i] == NULL)
				continue;
			int ownerSlot = ownerSlotByIdx[i];
			if (ownerSlot < 0)
				continue;
			unsigned int k;
			for (k = 0; k < 2 && usedBlocks < cp.mResampleBlocks.size(); k++)
			{
				CheckpointResampleBlock &b = cp.mResampleBlocks[usedBlocks++];
				b.mBlock = (int)(i * 2 + k);
				b.mOwnerSlot = ownerSlot;
				b.mChannels = mResampleDataOwner[i]->mChannels;
				unsigned int liveFloats = b.mChannels * SAMPLE_GRANULARITY;
				if (liveFloats > (unsigned int)b.mData.size())
					liveFloats = (unsigned int)b.mData.size();
				memcpy(b.mData.data(), mResampleData[i * 2 + k], liveFloats * sizeof(float));
			}
		}
		// Mark the remaining reserved blocks unused for this capture.
		for (i = usedBlocks; i < cp.mResampleBlocks.size(); i++)
			cp.mResampleBlocks[i].mBlock = -1;

		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// Restorability gate for rollbacks targeting this checkpoint: every
		// live voice must be captured and restorable (an uncaptured voice
		// would keep its post-window state across the rollback and jump
		// ahead in the re-mix), and no live global filter may be
		// unrestorable (computed above).
		if ((size_t)liveVoices != cp.mVoices.size())
			restorable = false;
		size_t v;
		for (v = 0; v < cp.mVoices.size(); v++)
		{
			if (!voiceSnapshotRestorable(cp.mVoices[v]))
				restorable = false;
		}
		cp.mRestorable = restorable;

		// ###### flutter_soloud local patch (retired voices) ######
		// This capture replaced the oldest checkpoint: let go of the ended
		// voices only that one could bring back. A re-mix has some of them
		// in the voice table, and frees nothing.
		if (!mRemixing)
			purgeRetiredVoices_internal();
	}

	int Soloud::findCheckpointAtOrBefore_internal(time aTime)
	{
		int found = -1;
		unsigned int i;
		for (i = 0; i < mCheckpointPool.size(); i++)
		{
			const MixCheckpoint &cp = mCheckpointPool[i];
			// A slot is valid while its serial is within one pool size of the
			// capture counter; older slots have been overwritten.
			if (cp.mSerial == 0 || cp.mSerial + mCheckpointPool.size() <= mCheckpointCounter)
				continue;
			if (cp.mTime > aTime)
				continue;
			// A re-mix re-captures boundaries it rewrites, so two slots can
			// share a time: prefer the newer capture (higher serial), which
			// incorporates the retroactive event.
			if (found < 0 || cp.mTime > mCheckpointPool[found].mTime ||
				(cp.mTime == mCheckpointPool[found].mTime &&
				 cp.mSerial > mCheckpointPool[found].mSerial))
				found = (int)i;
		}
		return found;
	}

	bool Soloud::restoreMixCheckpoint_internal(int aPoolIndex)
	{
		if (aPoolIndex < 0 || aPoolIndex >= (int)mCheckpointPool.size())
			return false;
		MixCheckpoint &cp = mCheckpointPool[aPoolIndex];
		if (cp.mSerial == 0 || cp.mSerial + mCheckpointPool.size() <= mCheckpointCounter)
			return false;

		unsigned int i;
		size_t v;

		// Engine-level POD state. mPlayIndex and mAudioSourceID are
		// monotonic id counters: voices and sources created after the
		// checkpoint must keep their ids, so restore takes the max instead of
		// rolling the counter back (which would reissue existing handles).
		const time oldStreamTime = mStreamTime;
		const long long rollbackSamples =
			(oldStreamTime > cp.mTime && mSamplerate > 0)
				? (long long)floor((oldStreamTime - cp.mTime) * (time)mSamplerate + 0.5)
				: 0;
		for (i = 0; i < mHighestVoice; i++)
		{
			if (mVoice[i] != NULL && mVoice[i]->mStopSamplesLeft >= 0)
			{
				mVoice[i]->mStopSamplesLeft += rollbackSamples;
			}
		}
		mStreamTime = cp.mTime;
		// ###### flutter_soloud local patch (worklet global volume) ######
		storeGlobalVolume_internal(cp.mGlobalVolume);
		mGlobalVolumeFader = cp.mGlobalVolumeFader;
		// Voices created after the checkpoint are left running (Phase 2
		// policy), so the voice table must stay at least as tall as it is.
		mHighestVoice = cp.mHighestVoice > mHighestVoice ? cp.mHighestVoice : mHighestVoice;
		mPlayIndex = cp.mPlayIndex > mPlayIndex ? cp.mPlayIndex : mPlayIndex;
		mAudioSourceID = cp.mAudioSourceID > mAudioSourceID ? cp.mAudioSourceID : mAudioSourceID;

		// Global filters are never restored: they run after the ring, on the
		// device's timeline (see captureMixCheckpoint_internal).

		// Voices. slotRestored tracks which current voice objects were
		// restored from the checkpoint; anything else still in the table is a
		// voice the checkpoint does not cover (created after it, or past the
		// capture capacity) and is left running.
		unsigned char slotRestored[VOICE_COUNT];
		memset(slotRestored, 0, sizeof(slotRestored));
		for (v = 0; v < cp.mVoices.size(); v++)
		{
			const CheckpointVoice &cv = cp.mVoices[v];
			if (cv.mSlot >= VOICE_COUNT)
				continue;
			AudioSourceInstance *voice = mVoice[cv.mSlot];
			// Same slot + same play index = same object. A mismatch means the
			// slot was reused by a different voice after the checkpoint; skip
			// (its current state is authoritative going forward).
			if (voice == NULL || voice->mPlayIndex != cv.mPlayIndex)
			{
#ifndef NDEBUG
				fprintf(stderr, "SoLoud: restoreMixCheckpoint skips slot %u (voice %s)\n",
					cv.mSlot, voice == NULL ? "gone" : "reused");
#endif
				continue;
			}
			slotRestored[cv.mSlot] = 1;

			voice->mPlayIndex = cv.mPlayIndex;
			const long long stopSamplesLeft = voice->mStopSamplesLeft;
			applyCheckpointVoice(cv, voice);
			if (stopSamplesLeft >= 0)
			{
				voice->mStopSamplesLeft = stopSamplesLeft;
			}
			// Resample pointers are rebuilt from block indices below, after
			// the pool contents are restored.

			if (cv.mSourceState != NULL)
				voice->restoreSourceState(cv.mSourceState);
			for (i = 0; i < FILTERS_PER_STREAM; i++)
			{
				if (cv.mFilterState[i] != NULL && voice->mFilter[i] != NULL &&
					voice->mFilter[i]->mInstanceId == cv.mFilterId[i])
					voice->mFilter[i]->restoreState(cv.mFilterState[i]);
				// ###### flutter_soloud local patch (filter fade) ######
				restoreFilterFade(cv, voice, i);
			}
			// ###### flutter_soloud local patch (time stretch) ######
			restoreTimeStretch(cv, voice);
		}

		// Resample pool: rebuild the owner table from the checkpoint, restore
		// block contents, then point each restored voice's ping-pong pointers
		// at its blocks.
		for (i = 0; i < mMaxActiveVoices; i++)
			mResampleDataOwner[i] = NULL;
		for (v = 0; v < cp.mResampleBlocks.size(); v++)
		{
			const CheckpointResampleBlock &b = cp.mResampleBlocks[v];
			if (b.mBlock < 0)
				break;
			if (b.mOwnerSlot < 0 || b.mOwnerSlot >= (int)mHighestVoice ||
				!slotRestored[b.mOwnerSlot])
				continue; // owner voice did not survive the restore
			if ((unsigned int)b.mBlock >= mMaxActiveVoices * 2)
				continue; // captured against a larger, since replaced pool
			// Owner entry o owns the block pair 2o and 2o+1.
			mResampleDataOwner[b.mBlock / 2] = mVoice[b.mOwnerSlot];
			unsigned int liveFloats = b.mChannels * SAMPLE_GRANULARITY;
			if (liveFloats > (unsigned int)b.mData.size())
				liveFloats = (unsigned int)b.mData.size();
			memcpy(mResampleData[b.mBlock], b.mData.data(), liveFloats * sizeof(float));
		}
		for (v = 0; v < cp.mVoices.size(); v++)
		{
			const CheckpointVoice &cv = cp.mVoices[v];
			if (cv.mSlot >= VOICE_COUNT || !slotRestored[cv.mSlot])
				continue;
			AudioSourceInstance *voice = mVoice[cv.mSlot];
			for (i = 0; i < 2; i++)
			{
				voice->mResampleData[i] =
					(cv.mResampleBlock[i] >= 0 &&
					 (unsigned int)cv.mResampleBlock[i] < mMaxActiveVoices * 2)
					? mResampleData[cv.mResampleBlock[i]] : NULL;
			}
		}
		// Voices the checkpoint does not cover keep their pool blocks;
		// re-register their ownership so mapResampleBuffers_internal() stays
		// consistent. (Phase 2 leaves such voices running untouched.)
		for (i = 0; i < mHighestVoice; i++)
		{
			AudioSourceInstance *voice = mVoice[i];
			if (voice == NULL || slotRestored[i] || voice->mResampleData[0] == NULL)
				continue;
			size_t off = (size_t)(voice->mResampleData[0] - mResampleDataBuffer.mData);
			unsigned int block = (unsigned int)(off / (SAMPLE_GRANULARITY * MAX_CHANNELS));
			if (block < mMaxActiveVoices * 2 && mResampleDataOwner[block / 2] == NULL)
				mResampleDataOwner[block / 2] = voice;
		}

		// Active voice list: restore it exactly when the voice set is
		// unchanged (floating-point summation order depends on it); any
		// uncovered or skipped voice forces a recalculation instead.
		bool exact = true;
		for (i = 0; i < mHighestVoice; i++)
		{
			if (mVoice[i] != NULL && !slotRestored[i])
			{
				exact = false;
				break;
			}
		}
		if (exact)
		{
			if (cp.mActiveVoiceCount > 0)
				memcpy(mActiveVoice, cp.mActiveVoice, sizeof(unsigned int) * cp.mActiveVoiceCount);
			mActiveVoiceCount = cp.mActiveVoiceCount;
			mActiveVoiceDirty = cp.mActiveVoiceDirty;
		}
		else
		{
			mActiveVoiceDirty = true;
		}

		reapply3dVoices_internal();
		return true;
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######

	time Soloud::playheadTimeLocked_internal()
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
#if defined(SOLOUD_RETRO_TEST_HOOKS)
		if (mPlayheadTestHook != nullptr)
			mPlayheadTestHook(this);
#endif
		time t = mStreamTime;
		if (isRenderAheadEnabled() && mRenderRing.isInited() && mSamplerate > 0)
			t -= (time)mRenderRing.availableToRead() / (time)mSamplerate;
		return t > 0 ? t : 0;
	}

	// ###### flutter_soloud local patch (per-bus visualization) ######
	long long Soloud::ringPlayheadFrame_internal() const
	{
		if (!isRenderAheadEnabled() || !mRenderRing.isInited() || mSamplerate == 0)
			return -1;
		// See renderRingTopUp_internal(): the ring origin is the engine time of
		// ring frame 0, so the frame of the read position is on the mix clock.
		const double origin = mRenderRingTimeOrigin.load(std::memory_order_acquire);
		return (long long)llround(origin * (double)mSamplerate) +
			(long long)mRenderRing.getReadPosition();
	}

	// ###### flutter_soloud local patch (voice snapshot allocation) ######
	// The voice or its filter change is already live. Failure to snapshot
	// it must not unwind through the audio lock. Keep the entry so replay
	// knows to fall back to forward-only placement. Its normal cleanup
	// releases any snapshots that were completed before the failure.
	static void captureBirthSnapshot(Soloud &aSoloud, RetroJournalEntry &e)
	{
		// ###### flutter_soloud local patch (held voice replay) ######
		// No checkpoint captured so far holds the voice as this record has it.
		e.mStamp = aSoloud.mCheckpointCaptures;
		try
		{
			fillCheckpointVoice(aSoloud, e.mBirth, e.mSlot);
			e.mRestorable = voiceSnapshotRestorable(e.mBirth);
		}
		catch (const std::bad_alloc &)
		{
			e.mRestorable = false;
		}
	}

	void Soloud::journalBirth_internal(unsigned int aSlot, time aBirthTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!mRenderRing.isInited() || aSlot >= VOICE_COUNT || mVoice[aSlot] == NULL)
			return;
		const unsigned int playIndex = mVoice[aSlot]->mPlayIndex;

		// Upsert by slot + play index: composite play paths (playScheduled,
		// playClocked) journal once after their final configuration is
		// applied, replacing the record the inner play() made.
		size_t i;
		for (i = 0; i < mRetroJournal.size(); i++)
		{
			RetroJournalEntry &e = mRetroJournal[i];
			if (e.mType == RetroJournalEntry::BIRTH && e.mSlot == aSlot &&
				e.mPlayIndex == playIndex)
			{
				releaseJournalEntry(*this, e);
				mRetroJournal.erase(mRetroJournal.begin() + i);
				break;
			}
		}

		RetroJournalEntry e;
		e.mType = RetroJournalEntry::BIRTH;
		e.mTime = aBirthTime;
		e.mSnapshotEngineTime = mStreamTime;
		e.mSlot = aSlot;
		e.mPlayIndex = playIndex;
		e.mBirth.mSourceState = NULL;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
			e.mBirth.mFilterState[i] = NULL;
		// ###### flutter_soloud local patch (time stretch) ######
		e.mBirth.mStretchState = NULL;
		// ###### flutter_soloud local patch (voice snapshot allocation) ######
		captureBirthSnapshot(*this, e);
		insertJournalEntry(*this, e);
	}

	void Soloud::journalDeath_internal(unsigned int aSlot, unsigned int aPlayIndex)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!mRenderRing.isInited() || mRemixing)
			return;
		RetroJournalEntry e;
		e.mType = RetroJournalEntry::DEATH;
		e.mTime = mStreamTime;
		e.mSnapshotEngineTime = mStreamTime;
		e.mSlot = aSlot;
		e.mPlayIndex = aPlayIndex;
		e.mRestorable = false;
		e.mBirth.mSourceState = NULL;
		unsigned int i;
		for (i = 0; i < FILTERS_PER_STREAM; i++)
			e.mBirth.mFilterState[i] = NULL;
		// ###### flutter_soloud local patch (time stretch) ######
		e.mBirth.mStretchState = NULL;
		insertJournalEntry(*this, e);
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	void Soloud::journalParam_internal(unsigned int aSlot, unsigned int aPlayIndex, int aParam, float aValue, time aTime, time aDuration, int aDeclickAction)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!mRenderRing.isInited())
			return;

		// Upsert by slot + playIndex + param: a voice only has one fader per
		// parameter, so a newer fade or setter on the same parameter replaces
		// any earlier scheduled fade on that parameter.
		size_t i = 0;
		while (i < mRetroJournal.size())
		{
			RetroJournalEntry &existing = mRetroJournal[i];
			if (existing.mType == RetroJournalEntry::PARAM &&
				existing.mSlot == aSlot &&
				existing.mPlayIndex == aPlayIndex &&
				existing.mParam == aParam)
			{
				releaseJournalEntry(*this, existing);
				mRetroJournal.erase(mRetroJournal.begin() + i);
			}
			else
			{
				i++;
			}
		}

		float fromVal = aValue;
		if (aSlot < VOICE_COUNT && mVoice[aSlot] != NULL && mVoice[aSlot]->mPlayIndex == aPlayIndex)
		{
			switch (aParam)
			{
			case RetroJournalEntry::PARAM_VOLUME:
				fromVal = mVoice[aSlot]->mVolumeFader.mActive == 3
					? mVoice[aSlot]->mVolumeFader.mFrom
					: mVoice[aSlot]->mSetVolume;
				break;
			case RetroJournalEntry::PARAM_PAN:
				fromVal = mVoice[aSlot]->mPanFader.mActive == 3
					? mVoice[aSlot]->mPanFader.mFrom
					: mVoice[aSlot]->mPan;
				break;
			case RetroJournalEntry::PARAM_SPEED:
				fromVal = mVoice[aSlot]->mRelativePlaySpeedFader.mActive == 3
					? mVoice[aSlot]->mRelativePlaySpeedFader.mFrom
					: mVoice[aSlot]->signedPlaySpeed();
				break;
			default:
				fromVal = 1.0f;
				break;
			}
		}

		RetroJournalEntry e;
		e.mType = RetroJournalEntry::PARAM;
		e.mTime = aTime;
		e.mSnapshotEngineTime = mStreamTime;
		e.mSlot = aSlot;
		e.mPlayIndex = aPlayIndex;
		e.mRestorable = true;
		e.mParam = aParam;
		e.mFrom = fromVal;
		e.mValue = aValue;
		e.mDuration = aDuration;
		// ###### flutter_soloud local patch (declick) ######
		e.mDeclickAction = aDeclickAction;
		e.mBirth = CheckpointVoice();
		e.mBirth.mSourceState = NULL;
		// ###### flutter_soloud local patch (time stretch) ######
		e.mBirth.mStretchState = NULL;
		insertJournalEntry(*this, e);
	}

	// ###### flutter_soloud local patch (time stretch) ######
	// Whether aState is a snapshot of a MusicStretch of this format.
	static bool isMusicSnapshotOf(const FilterStateSnapshot *aState, float aSamplerate, unsigned int aChannels)
	{
		if (!MusicStretch::isSnapshot(aState))
			return false;
		const MusicStretchSnapshot *m = static_cast<const MusicStretchSnapshot *>(aState);
		return m->mSamplerate == aSamplerate && m->mChannels == aChannels;
	}

	// Whether aVoice (NULL: one that has ended) has a MusicStretch of this
	// format, in use or not: it may stretch with it at any time, without an
	// allocation.
	static bool hasMusicOf(const AudioSourceInstance *aVoice, float aSamplerate, unsigned int aChannels)
	{
		return aVoice != NULL && aVoice->mTimeStretch != NULL &&
			aVoice->mTimeStretch->hasMusicFor(aSamplerate, aChannels);
	}

	// The voices that have a MusicStretch of this format.
	static unsigned int musicVoices(const Soloud &aSoloud, float aSamplerate, unsigned int aChannels)
	{
		unsigned int n = 0;
		unsigned int i;
		for (i = 0; i < aSoloud.mHighestVoice; i++)
		{
			if (hasMusicOf(aSoloud.mVoice[i], aSamplerate, aChannels))
				n++;
		}
		return n;
	}

	// The voice in slot aSlot if it is the one of play aPlayIndex, or NULL:
	// that one has ended.
	static const AudioSourceInstance *liveVoice(const Soloud &aSoloud, unsigned int aSlot, unsigned int aPlayIndex)
	{
		if (aSlot >= aSoloud.mHighestVoice)
			return NULL;
		const AudioSourceInstance *v = aSoloud.mVoice[aSlot];
		return v != NULL && v->mPlayIndex == aPlayIndex ? v : NULL;
	}

	// The stretch snapshots aMatch accepts: the spares, and those the
	// checkpoints and the journal hold for a voice aHolder accepts (given
	// the voice, NULL when it has ended).
	template <class M, class H>
	static unsigned int countStretchSnapshots(const Soloud &aSoloud, M aMatch, H aHolder)
	{
		unsigned int n = aSoloud.mFilterSnapshotSpares.count(aMatch);
		size_t i, v;
		for (i = 0; i < aSoloud.mCheckpointPool.size(); i++)
		{
			const MixCheckpoint &cp = aSoloud.mCheckpointPool[i];
			for (v = 0; v < cp.mVoices.size(); v++)
			{
				const CheckpointVoice &cv = cp.mVoices[v];
				if (aMatch(cv.mStretchState) && aHolder(liveVoice(aSoloud, cv.mSlot, cv.mPlayIndex)))
					n++;
			}
		}
		for (v = 0; v < aSoloud.mRetroJournal.size(); v++)
		{
			const RetroJournalEntry &e = aSoloud.mRetroJournal[v];
			if (e.mType == RetroJournalEntry::BIRTH && aMatch(e.mBirth.mStretchState) &&
				aHolder(liveVoice(aSoloud, e.mSlot, e.mPlayIndex)))
				n++;
		}
		return n;
	}

	// The snapshots of this format aMatch accepts that its voices can count
	// on: the spares, and those the checkpoints and the journal hold for a
	// voice that has a MusicStretch of the format, which it refills in
	// place. Those of a voice that has ended, or has a MusicStretch of
	// another format now, come back to the spares only as the checkpoints
	// that hold them are written again, the oldest first, or as the journal
	// drops its entries: not in time for the first captures of a voice that
	// starts now.
	template <class M>
	static unsigned int usableMusicSnapshots(const Soloud &aSoloud, float aSamplerate, unsigned int aChannels, M aMatch)
	{
		return countStretchSnapshots(aSoloud, aMatch,
			[aSamplerate, aChannels](const AudioSourceInstance *v) { return hasMusicOf(v, aSamplerate, aChannels); });
	}

	unsigned int Soloud::missingMusicSnapshots_internal(const MusicStretch &aMusic, float aSamplerate,
		unsigned int aChannels, unsigned int aMore) const
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		const unsigned int checkpoints = (unsigned int)mCheckpointPool.size();
		if (checkpoints == 0)
			return 0;
		const unsigned int voices = musicVoices(*this, aSamplerate, aChannels) + aMore;
		const unsigned int have = usableMusicSnapshots(*this, aSamplerate, aChannels,
			[&aMusic](const FilterStateSnapshot *s) { return aMusic.fitsSnapshot(s); });
		const unsigned int want = voices * (checkpoints + 2);
		return want > have ? want - have : 0;
	}

	unsigned int Soloud::musicSnapshotRoom_internal() const
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// Those of every format share a group of the spares, and all of them
		// come back to it, as their voices end: those of the voices that
		// have ended too.
		const unsigned int all = countStretchSnapshots(*this,
			[](const FilterStateSnapshot *s) { return MusicStretch::isSnapshot(s); },
			[](const AudioSourceInstance *) { return true; });
		const unsigned int room = mFilterSnapshotSpares.room();
		return room > all ? room - all : 0;
	}

	unsigned int Soloud::takeUnneededMusicSnapshots_internal(float aSamplerate, unsigned int aChannels,
		unsigned int aMore, FilterStateSnapshot **aOut, unsigned int aMax)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		const unsigned int checkpoints = (unsigned int)mCheckpointPool.size();
		if (checkpoints == 0 || aMax == 0)
			return 0;
		// The first format of the spares, in their order, with more snapshots
		// than its voices need: one for each checkpoint and two more for each
		// of them. Each format is counted at its first spare. Those its
		// voices cannot count on yet come back later, and go with a later
		// call.
		float rate = 0;
		unsigned int channels = 0;
		unsigned int surplus = 0;
		const FilterStateSnapshot *previous = NULL;
		mFilterSnapshotSpares.find([&](const FilterStateSnapshot *s)
		{
			if (!MusicStretch::isSnapshot(s))
				return false;
			const MusicStretchSnapshot *m = static_cast<const MusicStretchSnapshot *>(s);
			const float r = m->mSamplerate;
			const unsigned int ch = m->mChannels;
			// The spares of a format mostly lie together: one of the format
			// of the spare before is not the first.
			const bool again = previous != NULL && isMusicSnapshotOf(previous, r, ch);
			previous = s;
			if (again)
				return false;
			bool before = false;
			mFilterSnapshotSpares.find([&](const FilterStateSnapshot *x)
			{
				if (x == s)
					return true;
				before = isMusicSnapshotOf(x, r, ch);
				return before;
			});
			if (before)
				return false;
			unsigned int voices = musicVoices(*this, r, ch);
			if (r == aSamplerate && ch == aChannels)
				voices += aMore;
			const unsigned int have = usableMusicSnapshots(*this, r, ch,
				[r, ch](const FilterStateSnapshot *x) { return isMusicSnapshotOf(x, r, ch); });
			const unsigned int want = voices * (checkpoints + 2);
			if (have <= want)
				return false;
			rate = r;
			channels = ch;
			surplus = have - want;
			return true;
		});
		unsigned int n = 0;
		while (n < surplus && n < aMax)
		{
			FilterStateSnapshot *s = mFilterSnapshotSpares.take(
				[rate, channels](FilterStateSnapshot *x) { return isMusicSnapshotOf(x, rate, channels); },
				[](FilterStateSnapshot *) { return true; });
			if (s == NULL)
				break;
			aOut[n++] = s;
		}
		return n;
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	void Soloud::voiceStateChanged_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// Changes a rollback makes itself (restore, replay, re-mix) are not
		// user changes.
		if (mRemixing || mCheckpointPool.empty() || aVoice >= VOICE_COUNT ||
			mVoice[aVoice] == NULL)
			return;
		AudioSourceInstance *v = mVoice[aVoice];
		const unsigned int playIndex = v->mPlayIndex;
		const time halfSample = mSamplerate > 0 ? 0.5 / (time)mSamplerate : 0;

		size_t j;
		for (j = 0; j < mRetroJournal.size(); j++)
		{
			RetroJournalEntry &e = mRetroJournal[j];
			if (e.mType != RetroJournalEntry::BIRTH || e.mSlot != aVoice ||
				e.mPlayIndex != playIndex)
				continue;
			if (e.mSnapshotEngineTime >= mStreamTime - halfSample)
			{
				// No quantum has been mixed since the birth was recorded (the
				// usual case: a voice configured right after play()), so the
				// record can describe the voice as it is now.
				const unsigned int oldDelay = e.mBirth.mDelaySamples;
				unsigned int k;
				for (k = 0; k < FILTERS_PER_STREAM; k++)
				{
					mFilterSnapshotSpares.give(e.mBirth.mFilterState[k]);
					e.mBirth.mFilterState[k] = NULL;
				}
				mSourceSnapshotSpares.give(e.mBirth.mSourceState);
				e.mBirth.mSourceState = NULL;
				// ###### flutter_soloud local patch (time stretch) ######
				mFilterSnapshotSpares.give(e.mBirth.mStretchState);
				e.mBirth.mStretchState = NULL;
				// ###### flutter_soloud local patch (voice snapshot allocation) ######
				captureBirthSnapshot(*this, e);
				if (v->mDelaySamples != oldDelay && mSamplerate > 0)
				{
					// The first sounding sample moved with the delay; keep
					// the journal sorted by event time.
					RetroJournalEntry moved = e;
					moved.mTime += ((time)v->mDelaySamples - (time)oldDelay) / (time)mSamplerate;
					mRetroJournal.erase(mRetroJournal.begin() + j);
					insertJournalEntry(*this, moved);
				}
			}
			else
			{
				e.mRestorable = false;
			}
			break;
		}

		unsigned int i;
		for (i = 0; i < mCheckpointPool.size(); i++)
		{
			MixCheckpoint &cp = mCheckpointPool[i];
			if (!cp.mRestorable)
				continue;
			size_t k;
			for (k = 0; k < cp.mVoices.size(); k++)
			{
				if (cp.mVoices[k].mSlot == aVoice && cp.mVoices[k].mPlayIndex == playIndex)
				{
					cp.mRestorable = false;
					break;
				}
			}
		}
	}

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// Apps configure a voice right after they play it (protect it, say what
	// happens when it is inaudible). With the render-ahead ring that play
	// has just re-mixed the window, and the checkpoints it captured hold the
	// voice: treating such a call as a change no rollback can replay (see
	// voiceStateChanged_internal()) sent the next start, stop or change to
	// the end of the ring.
	void Soloud::voiceFlagsChanged_internal(unsigned int aVoice, unsigned int aMask)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (mCheckpointPool.empty() || aVoice >= VOICE_COUNT || mVoice[aVoice] == NULL)
			return;
		const unsigned int playIndex = mVoice[aVoice]->mPlayIndex;
		const unsigned int bits = mVoice[aVoice]->mFlags & aMask;
		size_t j;
		for (j = 0; j < mRetroJournal.size(); j++)
		{
			RetroJournalEntry &e = mRetroJournal[j];
			if (e.mType == RetroJournalEntry::BIRTH && e.mSlot == aVoice &&
				e.mPlayIndex == playIndex)
				e.mBirth.mFlags = (e.mBirth.mFlags & ~aMask) | bits;
		}
		unsigned int i;
		for (i = 0; i < mCheckpointPool.size(); i++)
		{
			MixCheckpoint &cp = mCheckpointPool[i];
			size_t k;
			for (k = 0; k < cp.mVoices.size(); k++)
			{
				CheckpointVoice &cv = cp.mVoices[k];
				if (cv.mSlot == aVoice && cv.mPlayIndex == playIndex)
					cv.mFlags = (cv.mFlags & ~aMask) | bits;
			}
		}
	}

	// ###### flutter_soloud local patch (global volume rollback) ######
	// Apps set the volume right after init(), or while a slider moves, and the
	// sounds started next must not wait for the write head, as late as the ring
	// is deep: a re-mix has to know the global volume that the mix had. The
	// checkpoint of every quantum boundary holds the one that the next quantum
	// starts from, and a re-mix takes it again at each of them (see
	// captureMixCheckpoint_internal()).
	void Soloud::globalVolumeChanged_internal()
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		const bool set = mGlobalVolumeFader.mActive == 0;
		unsigned int i;
		for (i = 0; i < mCheckpointPool.size(); i++)
		{
			MixCheckpoint &cp = mCheckpointPool[i];
			// A fade or an oscillation starts here, at the write head. A volume
			// that is set is the volume of a re-mix from where that starts.
			if (set || fabs(cp.mTime - mStreamTime) < 1e-6)
			{
				cp.mGlobalVolume = mGlobalVolume;
				cp.mGlobalVolumeFader = mGlobalVolumeFader;
			}
		}
	}

	void Soloud::reapply3dVoices_internal()
	{
		// Same locking as restoreMixCheckpoint_internal(), its caller.
		unsigned int i;
		for (i = 0; i < mHighestVoice; i++)
		{
			AudioSourceInstance *v = mVoice[i];
			if (v == NULL || !(v->mFlags & AudioSourceInstance::PROCESS_3D))
				continue;
			// The same derivation update3dAudio() applies, from the values
			// it last computed.
			updateVoiceRelativePlaySpeed_internal(i);
			updateVoiceVolume_internal(i);
			unsigned int j;
			for (j = 0; j < MAX_CHANNELS; j++)
				v->mChannelVolume[j] = m3dData[i].mChannelVolume[j];
			if (v->mOverallVolume < 0.001f)
				v->mFlags |= AudioSourceInstance::INAUDIBLE;
			else
				v->mFlags &= ~AudioSourceInstance::INAUDIBLE;
		}
	}

	// Puts a live voice back to its journaled birth, with its clocks and its
	// start delay counted from aFromTime, the time the mix is at.
	static void replayBirth(Soloud &aSoloud, const RetroJournalEntry &e, AudioSourceInstance *v, time aFromTime)
	{
		unsigned int k;
		const long long stopSamplesLeft = v->mStopSamplesLeft;
		// Reset the live instance to its birth state, with the start
		// delay recomputed relative to the restore point.
		applyCheckpointVoice(e.mBirth, v);
		if (stopSamplesLeft >= 0)
		{
			v->mStopSamplesLeft = stopSamplesLeft;
		}
		// ###### flutter_soloud local patch (paused voice replay) ######
		// A paused voice neither ticks nor consumes delay during the
		// re-mix. Keep its original clocks and delay for the resume.
		if (!(v->mFlags & AudioSourceInstance::PAUSED))
		{
			const time shift = e.mSnapshotEngineTime - aFromTime;
			v->mStreamTime = e.mBirth.mStreamTime - shift;
			// ###### flutter_soloud local patch (reverse) ######
			// In the direction it was born with, set above.
			v->mStreamPosition = e.mBirth.mStreamPosition -
				shift * v->positionSpeed();
			v->mDelaySamples = (unsigned int)floor(
				(e.mTime - aFromTime) * (time)aSoloud.mSamplerate + 0.5);
		}
		// Pristine resampler state: the birth snapshot predates any
		// pool block assignment; the next calcActiveVoices_internal
		// re-assigns and zeroes the blocks. Clear any owner entry that
		// restoreMixCheckpoint_internal may have registered for this
		// un-restored slot so mapResampleBuffers_internal actually
		// assigns fresh blocks instead of leaving mResampleData NULL.
		for (k = 0; k < aSoloud.mMaxActiveVoices; k++)
		{
			if (aSoloud.mResampleDataOwner[k] == v)
				aSoloud.mResampleDataOwner[k] = NULL;
		}
		v->mResampleData[0] = NULL;
		v->mResampleData[1] = NULL;
		v->mSrcOffset = 0;
		v->mLeftoverSamples = 0;
		// ###### flutter_soloud local patch (voice tail) ######
		v->mSourceDrained = false;
		// ###### flutter_soloud local patch (filter tail) ######
		v->mSilentFrames = 0;
		if (e.mBirth.mSourceState != NULL)
			v->restoreSourceState(e.mBirth.mSourceState);
		for (k = 0; k < FILTERS_PER_STREAM; k++)
		{
			if (e.mBirth.mFilterState[k] != NULL && v->mFilter[k] != NULL &&
				v->mFilter[k]->mInstanceId == e.mBirth.mFilterId[k])
				v->mFilter[k]->restoreState(e.mBirth.mFilterState[k]);
			// ###### flutter_soloud local patch (filter fade) ######
			restoreFilterFade(e.mBirth, v, k);
		}
		// ###### flutter_soloud local patch (time stretch) ######
		restoreTimeStretch(e.mBirth, v);
		aSoloud.mActiveVoiceDirty = true;
	}

	void Soloud::replayJournal_internal(const MixCheckpoint &aCheckpoint)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		const time aFromTime = aCheckpoint.mTime;
		mRemixSuppressEndedCount = 0;
		size_t i;
		// ###### flutter_soloud local patch (held voice replay) ######
		// A voice journaled before the checkpoint was captured, to start
		// after it (with a start delay), is in the checkpoint as its birth
		// made it, and the restore put it back there. Born again, it would
		// take its clocks and delay from the time since its birth, as if it
		// had played it, which a voice under a paused bus or beyond the
		// active voice count has not: it would start early once it plays. A
		// birth written or moved since the capture is replayed, as is that of
		// a voice the checkpoint does not hold.
		unsigned char held[VOICE_COUNT];
		memset(held, 0, sizeof(held));
		for (i = 0; i < aCheckpoint.mVoices.size(); i++)
		{
			const CheckpointVoice &cv = aCheckpoint.mVoices[i];
			if (cv.mSlot < VOICE_COUNT && mVoice[cv.mSlot] != NULL &&
				mVoice[cv.mSlot]->mPlayIndex == cv.mPlayIndex)
				held[cv.mSlot] = 1;
		}
		for (i = 0; i < mRetroJournal.size(); i++)
		{
			const RetroJournalEntry &e = mRetroJournal[i];
			// >=, not >: an event exactly at the checkpoint time postdates the
			// capture (the checkpoint was taken before the API call landed),
			// so it is not reflected in the restored state and must replay.
			if (e.mTime < aFromTime)
				continue;
			if (e.mSlot >= VOICE_COUNT)
				continue;
			AudioSourceInstance *v = mVoice[e.mSlot];
			// Same slot + same play index = same object. A mismatch means the
			// slot was stolen or the voice was stopped after the checkpoint:
			// drop the entry (its audio in the rewritten window is lost --
			// the instance is gone and replay must never dereference the
			// source to create a new one).
			if (v == NULL || v->mPlayIndex != e.mPlayIndex)
				continue;

			if (e.mType == RetroJournalEntry::BIRTH)
			{
				// ###### flutter_soloud local patch (held voice replay) ######
				if (held[e.mSlot] && e.mStamp < aCheckpoint.mCaptureStamp)
					continue;
				replayBirth(*this, e, v, aFromTime);
			}
			else if (e.mType == RetroJournalEntry::PARAM)
			{
				// Re-apply a parameter change as a scheduled fader at its
				// original time, anchored on the voice's (restored) stream
				// clock.
				const time voiceTime = v->mStreamTime + (e.mTime - aFromTime);
				const time dur = e.mDuration > 0 ? e.mDuration : RETRO_FADE_TIME;
				switch (e.mParam)
				{
				case RetroJournalEntry::PARAM_VOLUME:
					v->mVolumeFader.setScheduled(e.mFrom, e.mValue,
						dur, voiceTime);
					break;
				case RetroJournalEntry::PARAM_PAN:
					v->mPanFader.setScheduled(e.mFrom, e.mValue,
						dur, voiceTime);
					break;
				case RetroJournalEntry::PARAM_SPEED:
					v->mRelativePlaySpeedFader.setScheduled(
						e.mFrom, e.mValue, dur,
						voiceTime);
					break;
				case RetroJournalEntry::PARAM_PAUSE:
					if (!(v->mFlags & AudioSourceInstance::PAUSED))
						v->mPauseScheduler.setScheduled(1, 0, dur, voiceTime);
					break;
				case RetroJournalEntry::PARAM_STOP:
					v->mStopScheduler.setScheduled(1, 0, dur, voiceTime);
					break;
				// ###### flutter_soloud local patch (declick) ######
				// The ramp starts where it did, counted in the output
				// samples the re-mix produces from the restore point. Until
				// then the gain holds the value the checkpoint had.
				case RetroJournalEntry::PARAM_DECLICK:
					v->mDeclickTarget = e.mValue;
					v->mDeclickAction = e.mDeclickAction;
					v->mDeclickSamplesLeft = (unsigned int)floor(
						e.mDuration * (time)mSamplerate + 0.5);
					v->mDeclickDelaySamples = (unsigned int)floor(
						(e.mTime - aFromTime) * (time)mSamplerate + 0.5);
					if (v->mDeclickSamplesLeft == 0)
						v->mDeclickGain = v->mDeclickTarget;
					break;
				}
			}
			else if (findRetiredVoice_internal(e.mSlot, e.mPlayIndex) >= 0)
			{
				// ###### flutter_soloud local patch (retired voices) ######
				// The death of a voice the rollback put back into the table:
				// the re-mix takes it out again at the time its retired
				// record holds (see retroactiveEnd_internal()), the same
				// time as this entry or the exact one inside the quantum.
				// The countdown below would stop a voice that ended by
				// itself a little differently from how it ended.
			}
			else // DEATH
			{
				// Re-apply the stop as a scheduled absolute-time stop at the
				// journaled time, using the mStopSamplesLeft countdown (the
				// same machinery scheduleStopAt uses).
				long long samples = (long long)floor(
					(e.mTime - aFromTime) * (time)mSamplerate + 0.5);
				v->mStopSamplesLeft = samples;
				// ###### flutter_soloud local patch (stop fade) ######
				v->mStopFadeSamples = 0;
				// The original stop already queued or dispatched its ended
				// event; the re-mix's reproduction must not fire it again.
				if (mRemixSuppressEndedCount < RETRO_JOURNAL_CAPACITY)
				{
					mRemixSuppressEnded[mRemixSuppressEndedCount++] =
						(e.mSlot + 1) | (e.mPlayIndex << 12);
				}
			}
		}
	}

	int Soloud::retroactiveBegin_internal(time aEventTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!isRenderAheadEnabled() || !mRenderRing.isInited() || mSamplerate == 0)
			return -1;

		const time playhead = playheadTimeLocked_internal();
		if (aEventTime < playhead)
			aEventTime = playhead;
		const time halfSample = 0.5 / (time)mSamplerate;
		if (aEventTime >= mStreamTime - halfSample)
			return -1;

		const int ci = findCheckpointAtOrBefore_internal(aEventTime);
		if (ci < 0)
			return -1;
		MixCheckpoint &cp = mCheckpointPool[ci];

		// ###### flutter_soloud local patch (retroactive start) ######
		// The voice that is being placed again (see
		// retroactiveVoiceStart_internal()) is born at this event. The device
		// may have read past the time the caller asked for, and past a
		// checkpoint that has the voice playing already, from where it was
		// placed before: the replay only takes the births from the checkpoint
		// on, and without this one the voice would go on from its middle.
		if (mRemixHeldSlot < VOICE_COUNT)
			moveBirthEntry(*this, mRemixHeldSlot, mRemixHeldPlayIndex,
				aEventTime, cp.mTime);

		// Eligibility gate (plan §7): the checkpoint and every journaled
		// in-window birth the replay would re-apply must be restorable.
		// ">=" matches replayJournal_internal(): a birth exactly at the
		// checkpoint time postdates the capture and is replayed, so a stale
		// (non-restorable) one there must block the rollback too.
		if (!cp.mRestorable)
			return -1;
		size_t j;
		for (j = 0; j < mRetroJournal.size(); j++)
		{
			const RetroJournalEntry &e = mRetroJournal[j];
			if (e.mTime >= cp.mTime &&
				e.mType == RetroJournalEntry::BIRTH && !e.mRestorable)
				return -1;
		}
		// ###### flutter_soloud local patch (bounded source history) ######
		// Sources with a bounded history (disk streams) may no longer be able
		// to reproduce what followed a snapshot; ask the live instances the
		// restore and the replay would rewind.
		size_t cvi;
		for (cvi = 0; cvi < cp.mVoices.size(); cvi++)
		{
			const CheckpointVoice &cv = cp.mVoices[cvi];
			if (cv.mSourceState == NULL || cv.mSlot >= VOICE_COUNT)
				continue;
			// ###### flutter_soloud local patch (retired voices) ######
			// The live voice, or the retired one the rollback puts back.
			AudioSourceInstance *voice = rollbackVoice_internal(cv.mSlot, cv.mPlayIndex);
			if (voice != NULL && !voice->canRestoreSourceState(cv.mSourceState))
				return -1;
		}
		for (j = 0; j < mRetroJournal.size(); j++)
		{
			const RetroJournalEntry &e = mRetroJournal[j];
			if (e.mTime < cp.mTime || e.mType != RetroJournalEntry::BIRTH ||
				e.mBirth.mSourceState == NULL || e.mSlot >= VOICE_COUNT)
				continue;
			AudioSourceInstance *voice = rollbackVoice_internal(e.mSlot, e.mPlayIndex);
			if (voice != NULL && !voice->canRestoreSourceState(e.mBirth.mSourceState))
				return -1;
		}

		// Every voice that sounds in the window must be there to play it
		// again. A voice present in the checkpoint but gone from the live
		// table ended inside (C.time, writeHead]; a journaled birth whose
		// object is gone was born and ended inside the window. Either plays
		// its end again when its instance was kept (see RetiredVoice).
		// When it was deleted, degrade the event to legacy placement rather
		// than silently erasing that audio.
		size_t v2;
		for (v2 = 0; v2 < cp.mVoices.size(); v2++)
		{
			const CheckpointVoice &cvoice = cp.mVoices[v2];
			const AudioSourceInstance *voice =
				rollbackVoice_internal(cvoice.mSlot, cvoice.mPlayIndex);
			if (voice == NULL)
				return -1;
			// A filter graph changed since the capture: the old instances'
			// state is gone and the new ones have no state at cp.mTime.
			if (!voiceFiltersMatch(cvoice, voice))
				return -1;
		}
		for (j = 0; j < mRetroJournal.size(); j++)
		{
			const RetroJournalEntry &e = mRetroJournal[j];
			if (e.mType != RetroJournalEntry::BIRTH || e.mTime < cp.mTime)
				continue;
			const bool live = e.mSlot < VOICE_COUNT && mVoice[e.mSlot] != NULL &&
				mVoice[e.mSlot]->mPlayIndex == e.mPlayIndex;
			if (live)
			{
				if (!voiceFiltersMatch(e.mBirth, mVoice[e.mSlot]))
					return -1;
			}
			else if (e.mTime <= mStreamTime)
			{
				const AudioSourceInstance *voice =
					rollbackVoice_internal(e.mSlot, e.mPlayIndex);
				if (voice == NULL || !voiceFiltersMatch(e.mBirth, voice))
					return -1;
			}
		}
		// ###### flutter_soloud local patch (retired voices) ######
		// The other way round: a retired voice that ended after the
		// checkpoint sounds in the window, so the checkpoint or a journaled
		// birth must describe it. Neither does when its birth fell out of a
		// full journal: the re-mix would leave the voice out.
		unsigned int rv;
		for (rv = 0; rv < mRetiredVoiceCount; rv++)
		{
			const RetiredVoice &r = mRetiredVoice[rv];
			if (r.mEndTime <= cp.mTime + halfSample)
				continue;
			bool described = false;
			for (v2 = 0; v2 < cp.mVoices.size() && !described; v2++)
			{
				described = cp.mVoices[v2].mSlot == r.mSlot &&
					cp.mVoices[v2].mPlayIndex == r.mPlayIndex;
			}
			for (j = 0; j < mRetroJournal.size() && !described; j++)
			{
				const RetroJournalEntry &e = mRetroJournal[j];
				described = e.mType == RetroJournalEntry::BIRTH &&
					e.mTime >= cp.mTime && e.mSlot == r.mSlot &&
					e.mPlayIndex == r.mPlayIndex;
			}
			if (!described)
				return -1;
		}

		mRemixOldStreamTime = mStreamTime;
		mRemixWritePos = mRenderRing.getWritePosition();
		mRemixCheckpointTime = cp.mTime;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		mRemixEventTime = aEventTime;
		// The rewrite starts at the checkpoint's ring write position (the
		// beginning of the quantum starting at cp.mTime).
		mRemixStartPos = cp.mRingWritePosition;
		// ###### flutter_soloud local patch (retroactive start) ######
		// The event is never before the checkpoint (see above).
		mRemixEventPos = cp.mRingWritePosition + (unsigned long long)floor(
			(aEventTime - cp.mTime) * (time)mSamplerate + 0.5);
		mRemixMissedFrames = 0;
		// The rewrite starts at the playhead, or at the checkpoint when the
		// playhead is not past it (then it starts on a quantum boundary and
		// does not crossfade).
		const long long playheadFrames = (long long)floor(
			(playhead - cp.mTime) * (time)mSamplerate + 0.5);
		mRemixFirstCleanPos = cp.mRingWritePosition;
		if (playheadFrames > 0)
			mRemixFirstCleanPos += (unsigned long long)playheadFrames +
				RETRO_REWRITE_CROSSFADE_FRAMES;

		// Ended-event reconciliation (plan §4.5 step 8 / §4.6): drop queued
		// ended-events whose voice the restore is about to bring back, so a
		// voice that ends again in the re-mix is reported exactly once. (The
		// queue is normally empty here -- every unlock drains it -- so this
		// is defensive.) An already-dispatched callback cannot be un-sent;
		// with the ring enabled, ended callbacks may fire up to renderAhead
		// earlier than before.
		unsigned int q = 0;
		while (q < mEndedVoiceCount)
		{
			handle h = mEndedVoiceQueue[q].mHandle;
			unsigned int slot = (h & 0xfff) - 1;
			// Only a voice the restore will actually bring back -- live slot
			// with a matching play index -- may have its queued event
			// dropped; a genuinely ended voice (slot empty or reused) keeps
			// its event, so its callback still fires exactly once.
			bool dropping = slot < mHighestVoice && mVoice[slot] != NULL &&
				mVoice[slot]->mPlayIndex == (h >> 12);
			if (dropping)
			{
				size_t v;
				bool inCheckpoint = false;
				for (v = 0; v < cp.mVoices.size(); v++)
				{
					if (cp.mVoices[v].mSlot == slot &&
						cp.mVoices[v].mPlayIndex == (h >> 12))
					{
						inCheckpoint = true;
						break;
					}
				}
				dropping = inCheckpoint;
			}
			if (dropping)
			{
				mEndedVoiceCount--;
				memmove(&mEndedVoiceQueue[q], &mEndedVoiceQueue[q + 1],
					(mEndedVoiceCount - q) * sizeof(mEndedVoiceQueue[0]));
			}
			else
			{
				q++;
			}
		}

		// ###### flutter_soloud local patch (retired voices) ######
		// Put the voices that ended inside the window back into their slots:
		// those the checkpoint holds, and those born after it. From here to
		// the end of the re-mix they are voices like any other, except that
		// nothing about them is reported (see stopVoice_internal()). Their
		// ended events, queued or sent, stay as they are: the block above
		// only looked at voices that were live.
		for (v2 = 0; v2 < cp.mVoices.size(); v2++)
		{
			const CheckpointVoice &cvoice = cp.mVoices[v2];
			if (mVoice[cvoice.mSlot] != NULL)
				continue;
			const int r = findRetiredVoice_internal(cvoice.mSlot, cvoice.mPlayIndex);
			if (r >= 0)
				resurrectRetiredVoice_internal((unsigned int)r);
		}
		for (j = 0; j < mRetroJournal.size(); j++)
		{
			const RetroJournalEntry &e = mRetroJournal[j];
			if (e.mType != RetroJournalEntry::BIRTH || e.mTime < cp.mTime ||
				e.mTime > mStreamTime || e.mSlot >= VOICE_COUNT ||
				mVoice[e.mSlot] != NULL)
				continue;
			const int r = findRetiredVoice_internal(e.mSlot, e.mPlayIndex);
			if (r >= 0)
				resurrectRetiredVoice_internal((unsigned int)r);
		}

		if (!restoreMixCheckpoint_internal(ci))
		{
			for (rv = 0; rv < mRetiredVoiceCount; rv++)
				unresurrectRetiredVoice_internal(rv);
			return -1;
		}
		replayJournal_internal(cp);
		// ###### flutter_soloud local patch (retired voices) ######
		// A voice that a stop cut inside a quantum is cut there again. The
		// checkpoint holds the countdown of that stop when it was scheduled
		// before the capture; when the stop came later, count from here.
		for (rv = 0; rv < mRetiredVoiceCount; rv++)
		{
			const RetiredVoice &r = mRetiredVoice[rv];
			if (!r.mInTable || !r.mExactEnd || r.mHeld)
				continue;
			long long samples = (long long)floor(
				(r.mEndTime - cp.mTime) * (time)mSamplerate + 0.5);
			if (samples < 0)
				samples = 0;
			if (r.mInstance->mStopSamplesLeft < 0 ||
				samples < r.mInstance->mStopSamplesLeft)
				r.mInstance->mStopSamplesLeft = samples;
		}
		reapply3dVoices_internal();
		mRemixing = true;
		return ci;
	}

	void Soloud::retroactiveEnd_internal(int aPoolIndex, bool aPlacedAgain)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		SOLOUD_ASSERT(mRemixing);
		(void)aPoolIndex; // the context members carry everything

		// Re-mix forward from the checkpoint to the old write head,
		// overwriting the ring in place. Frames the device has read, or is
		// reading right now, belong to it and are never touched, so the first
		// quantum may be a partial rewrite. The ring heads do not move.
		const unsigned long long writePos = mRemixWritePos;
		unsigned long long pos = mRemixStartPos;
		// ###### flutter_soloud local patch (retroactive start) ######
		// The first of the frames that are mixed and not in the ring yet, at
		// the start of the staging buffer.
		unsigned long long staged = pos;
		// Whether a frame at or after the event has been reached yet.
		bool eventReached = false;
		// Whether what is mixed from here on stays out of the ring.
		bool heldBack = false;
		// How much the device reads in one go, as far as is known.
		unsigned int atOnce = mDevicePeriodFrames;
		if (mBackendClockFunc != NULL)
		{
			DeviceClockState device;
			mBackendClockFunc(this, device);
			if (device.mAtOnce > atOnce)
				atOnce = device.mAtOnce;
		}
		const time halfSample = 0.5 / (time)mSamplerate;
		unsigned int rv;
		while (pos < writePos)
		{
			// ###### flutter_soloud local patch (retired voices) ######
			// A voice the rollback put back is in the mix up to the time it
			// ended and no further. One that ended by itself does so again
			// in the quantum that ends at that time, as it plays the same
			// frames; one that was stopped from outside the mixer leaves
			// here, on the quantum boundary it was stopped at. The voice
			// being placed is the exception: it starts at another time than
			// it did, and ends where that takes it.
			for (rv = 0; rv < mRetiredVoiceCount; rv++)
			{
				const RetiredVoice &r = mRetiredVoice[rv];
				if (r.mInTable && !r.mHeld && r.mEndTime <= mStreamTime + halfSample)
					unresurrectRetiredVoice_internal(rv);
			}
			const unsigned long long readBefore = mRenderRing.getReadPosition();
			mRemixStartPos = pos + mBufferSize;
			remixQuantum_internal(
				mRenderRingStaging.mData + (size_t)(pos - staged) * mChannels, mBufferSize);
#if defined(SOLOUD_RETRO_TEST_HOOKS)
			if (mRemixTestHook != nullptr)
				mRemixTestHook(this);
#endif
			pos += mBufferSize;

			// ###### flutter_soloud local patch (retroactive start) ######
			// The device goes on reading while the window is mixed. Past the
			// end of what has been copied it finds the ring as it was before:
			// a hole in the sound that starts here. So when it can get there
			// before the next quantum is mixed (it reads as much as it did
			// during this one, and once more), the two are copied together.
			const unsigned long long read = mRenderRing.getReadPosition();
			if (heldBack || read >= pos)
			{
				staged = pos;
				continue;
			}
			if (pos < writePos &&
				read + (read - readBefore) + atOnce > pos &&
				(pos - staged + mBufferSize) * mChannels <= (unsigned long long)mRenderRingStaging.mFloats)
				continue;

			const unsigned long long end = pos < writePos ? pos : writePos;
			// The device callback reads the ring without the audio mutex:
			// fence the frames from there on for the duration of the copy
			// only (the mix above runs unfenced), and start past anything the
			// device has already claimed.
			const unsigned long long from = mRenderRing.beginRewrite(staged);
			if (from < end)
			{
				bool crossfade = from > staged;
				// ###### flutter_soloud local patch (retroactive start) ######
				// The first frame at or after the event that can be written as
				// the re-mix made it tells how much of the event is not heard
				// that way: what the device already took, and the crossfade
				// that follows when the rewrite starts inside the quantum.
				if (!eventReached && end > mRemixEventPos)
				{
					eventReached = true;
					const unsigned long long clean = crossfade ?
						from + RETRO_REWRITE_CROSSFADE_FRAMES : from;
					if (clean > mRemixEventPos)
						mRemixMissedFrames = (unsigned int)(clean - mRemixEventPos);
					// The caller places the event again, after what the device
					// took. The device goes on reading until then: from what is
					// left of the event here it would take a part of a sound
					// that is still to start. It finds the mix without it, as
					// it was.
					heldBack = aPlacedAgain && mRemixMissedFrames > 0;
					// Also when the device took the event up to the end of its
					// quantum: what follows does not continue what it took.
					if (from > mRemixEventPos)
						crossfade = true;
				}
				if (!heldBack)
				{
					const float *src = mRenderRingStaging.mData + (size_t)(from - staged) * mChannels;
					const unsigned int frames = (unsigned int)(end - from);
					if (crossfade)
					{
						mRenderRing.rewriteCrossfade(from, src, frames,
							RETRO_REWRITE_CROSSFADE_FRAMES);
					}
					else
					{
						mRenderRing.rewrite(from, src, frames);
					}
				}
			}
			mRenderRing.endRewrite();
			staged = pos;
		}
		// ###### flutter_soloud local patch (retroactive start) ######
		// The device took every frame from the event to the write head.
		if (!eventReached && writePos > mRemixEventPos)
			mRemixMissedFrames = (unsigned int)(writePos - mRemixEventPos);
		// ###### flutter_soloud local patch (retired voices) ######
		// The voices that were put back are over again. The one being
		// placed, if it now plays past the write head, is a live voice once
		// more.
		rv = 0;
		while (rv < mRetiredVoiceCount)
		{
			RetiredVoice &r = mRetiredVoice[rv];
			if (r.mInTable && r.mHeld)
			{
				mRetiredVoice[rv] = mRetiredVoice[--mRetiredVoiceCount];
				continue;
			}
			unresurrectRetiredVoice_internal(rv);
			rv++;
		}
		mRemixing = false;

		// The re-mix sums the same float buffer times from the same restored
		// base in the same order, reproducing the pre-rollback mix clock
		// bit-exactly.
		SOLOUD_ASSERT(fabs(mStreamTime - mRemixOldStreamTime) < 1e-9);
	}

	// ###### flutter_soloud local patch (retroactive start) ######
	void Soloud::startHeldVoiceAtWriteHead_internal()
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		SOLOUD_ASSERT(!mRemixing);
		const int r = findRetiredVoice_internal(mRemixHeldSlot, mRemixHeldPlayIndex);
		if (r >= 0)
		{
			// It ended in the window it was placed in: it is live again.
			resurrectRetiredVoice_internal((unsigned int)r);
			mRetiredVoice[r] = mRetiredVoice[--mRetiredVoiceCount];
		}
		AudioSourceInstance *v = mVoice[mRemixHeldSlot];
		if (v == NULL || v->mPlayIndex != mRemixHeldPlayIndex ||
			!moveBirthEntry(*this, mRemixHeldSlot, mRemixHeldPlayIndex, mStreamTime, mStreamTime))
			return;
		size_t i;
		for (i = 0; i < mRetroJournal.size(); i++)
		{
			const RetroJournalEntry &e = mRetroJournal[i];
			if (e.mType == RetroJournalEntry::BIRTH && e.mSlot == mRemixHeldSlot &&
				e.mPlayIndex == mRemixHeldPlayIndex)
				replayBirth(*this, e, v, mStreamTime);
		}
	}

	bool Soloud::retroactiveVoiceStart_internal(unsigned int aSlot, time aEventTime, AudioSource &aSound)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (aSlot >= VOICE_COUNT || mVoice[aSlot] == NULL)
			return false;
		const unsigned int newPlayIndex = mVoice[aSlot]->mPlayIndex;

		const time playhead = playheadTimeLocked_internal();
		if (aEventTime < playhead)
			aEventTime = playhead;

		const int ci = retroactiveBegin_internal(aEventTime);
		if (ci < 0)
			return false;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// The device reads the ring without the audio mutex: since the
		// playhead was read above, it may have moved past aEventTime and
		// past a checkpoint, which retroactiveBegin_internal() then
		// restored. Start the voice where that re-mix placed the event, at
		// the newer playhead: never before the checkpoint.
		// ###### flutter_soloud local patch (retroactive start) ######
		// And after the crossfade the rewrite begins with.
		aEventTime = startAfterCrossfade(*this);

		// The voice this event inserted survived the restore (the checkpoint
		// predates it, so it was left running); retarget its start to the
		// event time relative to the checkpoint.
		if (aSlot < mHighestVoice && mVoice[aSlot] != NULL &&
			mVoice[aSlot]->mPlayIndex == newPlayIndex)
		{
			AudioSourceInstance *voice = mVoice[aSlot];
			voice->mDelaySamples = (unsigned int)floor(
				(aEventTime - mRemixCheckpointTime) * (time)mSamplerate + 0.5);
			if (voice->mFlags & AudioSourceInstance::PAUSED)
				setVoicePause_internal(aSlot, 0);
			// The slot's 3d data is the one play() initialized: rollbacks
			// leave 3d state alone.
			(void)aSound;
			journalBirth_internal(aSlot, aEventTime);
			// ###### flutter_soloud local patch (retroactive start) ######
			// Keep the instance if it ends inside the window (see
			// mRemixHeldSlot): the start may have to be placed again. Only a
			// voice whose birth can be replayed can be placed again.
			if (birthEntryRestorable(*this, aSlot, newPlayIndex))
			{
				mRemixHeldSlot = aSlot;
				mRemixHeldPlayIndex = newPlayIndex;
			}
		}

		retroactiveEnd_internal(ci, mRemixHeldSlot == aSlot);

		// ###### flutter_soloud local patch (retroactive start) ######
		// The device reads the ring without the audio mutex. If it read
		// between the playhead read above and the moment the re-mix was to be
		// copied into the ring, it took the frames where the voice starts:
		// the beginning of the sound, or all of a sound shorter than what the
		// device read, would never be heard. That re-mix stays out of the
		// ring. Roll back again and start the voice after the frames the
		// device took and the crossfade of the rewrite that begins there: its
		// journaled birth holds the state it had before it played anything,
		// and the replay in retroactiveBegin_internal() puts it back there.
		// The device may read again meanwhile, so this is tried a few times.
		// A voice that cannot be replayed stays where it is.
		unsigned int attempt = 0;
		while (mRemixHeldSlot == aSlot && mRemixMissedFrames > 0)
		{
			const time missed = (time)mRemixMissedFrames / (time)mSamplerate;
			time retryTime = aEventTime + missed;
			attempt++;
			if (attempt == RETRO_START_ATTEMPTS)
			{
				// It reads whenever a quantum is mixed: the last time, leave it
				// as much to read as it took.
				const time ahead = playheadTimeLocked_internal() +
					(time)RETRO_REWRITE_CROSSFADE_FRAMES / (time)mSamplerate;
				retryTime = (retryTime > ahead ? retryTime : ahead) + missed;
			}
			const int retry = attempt <= RETRO_START_ATTEMPTS ?
				retroactiveBegin_internal(retryTime) : -1;
			if (retry < 0)
			{
				// The ring cannot take the start any more (for example the
				// device has reached the write head).
				startHeldVoiceAtWriteHead_internal();
				break;
			}
			// The replay started the voice at retryTime; the playhead may
			// have moved past it since, and the voice starts after the
			// crossfade of this rewrite.
			aEventTime = startAfterCrossfade(*this);
			if (mVoice[aSlot] != NULL && mVoice[aSlot]->mPlayIndex == newPlayIndex)
			{
				mVoice[aSlot]->mDelaySamples = (unsigned int)floor(
					(aEventTime - mRemixCheckpointTime) * (time)mSamplerate + 0.5);
				moveBirthEntry(*this, aSlot, newPlayIndex, aEventTime,
					mRemixCheckpointTime);
			}
			retroactiveEnd_internal(retry, true);
		}

		// The placement is final: the end of a voice that ended inside the
		// window is reported now, once (no death is journaled: the retired
		// record holds the time). Its instance is kept like that of any
		// ended voice, when its source allows it.
		if (mRemixHeldSlot == aSlot)
		{
			mRemixHeldSlot = VOICE_COUNT;
			const int r = findRetiredVoice_internal(aSlot, newPlayIndex);
			if (r >= 0 && mRetiredVoice[r].mHeld)
			{
				mRetiredVoice[r].mHeld = false;
				mVoiceInactiveCallbackPending = true;
				if (mEndedVoiceCount < VOICE_COUNT)
					mEndedVoiceQueue[mEndedVoiceCount++] = {(aSlot + 1) | (newPlayIndex << 12),
						endedPosition_internal(mRetiredVoice[r].mInstance)};
				// Its place is only for as long as a start is being placed.
				if (!mRetiredVoice[r].mInstance->canBeRetired() ||
					mRetiredVoiceCount > RETRO_RETIRED_CAPACITY)
					releaseRetiredVoice_internal((unsigned int)r);
			}
		}
		return true;
	}

	bool Soloud::retroactiveStopVoiceAt_internal(unsigned int aSlot, time aEngineTime, time aFadeTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!mRenderRing.isInited() || aSlot >= VOICE_COUNT || mVoice[aSlot] == NULL)
			return false;
		// A paused voice makes no sound inside the window; stop it right away
		// (legacy path), there is nothing to re-mix.
		if (mVoice[aSlot]->mFlags & AudioSourceInstance::PAUSED)
			return false;
		// A scheduled stop behind the playhead clamps to the playhead (the
		// as-soon-as-possible behavior of a plain stop()).
		const time playhead = playheadTimeLocked_internal();
		time t = playhead;
		if (aEngineTime > t)
			t = aEngineTime;
		// ###### flutter_soloud local patch (stop fade) ######
		// With a fade the sound changes from where the fade starts, so the
		// re-mix starts there: at the playhead when the fade should have
		// started before it, which leaves the fade the time there is. The
		// stop itself may be past the write head: the countdown goes on
		// after the re-mix.
		time from = t;
		if (aFadeTime > 0)
		{
			from = t - aFadeTime;
			if (from < playhead)
				from = playhead;
		}
		const int ci = retroactiveBegin_internal(from);
		if (ci < 0)
			return false;
		AudioSourceInstance *v = mVoice[aSlot];
		if (v == NULL)
		{
			retroactiveEnd_internal(ci);
			return false;
		}
		// Stop with sample accuracy inside the window using the
		// scheduleStopAt countdown machinery. The voice is stopped during the
		// re-mix; its ended-event queues there and dispatches at the final
		// unlock (exactly once: the original timeline never ended it). No
		// journal entry is needed: after the stop the voice is gone. A later
		// rollback that crosses this point either finds the instance
		// retired, with the time of this stop, and cuts it here again, or
		// takes the legacy path.
		// ###### flutter_soloud local patch (stop fade) ######
		// With a fade the stop may be far past the window: more samples
		// than a long long counts are a stop that never comes.
		const time left = (t - mRemixCheckpointTime) * (time)mSamplerate;
		long long samples = left >= 4.0e18 ? 4000000000000000000LL : (long long)floor(left + 0.5);
		if (samples < 0)
			samples = 0;
		v->mStopSamplesLeft = samples;
		v->mStopEngineTime = t;
		// ###### flutter_soloud local patch (stop fade) ######
		// None for a plain stop, which also clears the one of a stop
		// scheduled before. The checkpoint is not after the start of the
		// fade, so the fade is not longer than the countdown.
		const time fade = floor((t - from) * (time)mSamplerate + 0.5);
		v->mStopFadeSamples = fade >= 4294967295.0 ? 4294967295u : fade > 0 ? (unsigned int)fade : 0;
		retroactiveEnd_internal(ci);
		return true;
	}

	bool Soloud::retroactiveParam_internal(unsigned int aSlot, int aParam, float aValue, time aDuration, time aEventTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!mRenderRing.isInited() || aSlot >= VOICE_COUNT || mVoice[aSlot] == NULL)
			return false;
		// Paused voices make no sound inside the window; apply immediately
		// (legacy path). Unpausing is not retroactive either (v1).
		if (mVoice[aSlot]->mFlags & AudioSourceInstance::PAUSED)
			return false;
		if (aParam == RetroJournalEntry::PARAM_PAUSE && aValue == 0.0f)
			return false;
		const unsigned int playIndex = mVoice[aSlot]->mPlayIndex;
		time t = aEventTime;
		const time playhead = playheadTimeLocked_internal();
		if (t < playhead)
			t = playhead;
		const int ci = retroactiveBegin_internal(t);
		if (ci < 0)
			return false;
		AudioSourceInstance *v = mVoice[aSlot];
		if (v == NULL || v->mPlayIndex != playIndex)
		{
			retroactiveEnd_internal(ci);
			return false;
		}
		// Apply the change as a scheduled fader anchored on the voice's own
		// stream clock (which the restore and the journal replay have already
		// placed at the checkpoint time), so it takes effect at the event
		// time with quantum accuracy and stays correct if the voice pauses
		// meanwhile. A zero aDuration is a step change (RETRO_FADE_TIME keeps
		// Fader::get() off its 0-duration NaN path).
		const time dur = aDuration > 0 ? aDuration : RETRO_FADE_TIME;
		// ###### flutter_soloud local patch (retroactive speed) ######
		// The mixer sets a voice's speed once per quantum, for all of it. A
		// speed change inside the quantum the device is playing would re-mix
		// that quantum from its start at the new speed, and the device would
		// skip or repeat the source by (new - old speed) * (playhead -
		// quantum start) frames. Start it at the next quantum boundary
		// instead, the end of that quantum: up to there the re-mix plays
		// what the device has been playing. Two changes inside one quantum
		// so land together, and the later one replaces the earlier one.
		if (aParam == RetroJournalEntry::PARAM_SPEED)
		{
			const long long q = (long long)mBufferSize;
			const long long frames = (long long)floor(
				(mRemixEventTime - mRemixCheckpointTime) * (time)mSamplerate + 0.5);
			// A voice that starts at or after the playhead has played nothing
			// the device heard, so nothing can skip: change it at the event.
			if ((long long)v->mDelaySamples < frames)
				t = mRemixCheckpointTime + (time)((frames + q - 1) / q * q) / (time)mSamplerate;
		}
		const time voiceTime = v->mStreamTime + (t - mRemixCheckpointTime);
		// ###### flutter_soloud local patch (fade starting values) ######
		// Start from the value the voice has where the re-mix becomes
		// audible: at the playhead, or at the checkpoint when that is later.
		// The restore put the voice back at the checkpoint, and a fade
		// running there, or a change the journal replayed, may have moved
		// it on by the playhead. Until the event time the new fader holds
		// that value, as a scheduled fade does on the direct mix path.
		const time liveTime = v->mStreamTime +
			(playhead > mRemixCheckpointTime ? playhead - mRemixCheckpointTime : 0);
		switch (aParam)
		{
		case RetroJournalEntry::PARAM_VOLUME:
			v->mVolumeFader.setScheduled(faderValueAt(v->mVolumeFader, v->mSetVolume, liveTime), aValue, dur, voiceTime);
			break;
		case RetroJournalEntry::PARAM_PAN:
			v->mPanFader.setScheduled(faderValueAt(v->mPanFader, v->mPan, liveTime), aValue, dur, voiceTime);
			break;
		case RetroJournalEntry::PARAM_SPEED:
			// From the speed the voice has at the start time, which the
			// quantum ending there plays at.
			v->mRelativePlaySpeedFader.setScheduled(faderValueAt(v->mRelativePlaySpeedFader, v->signedPlaySpeed(), voiceTime), aValue, dur, voiceTime);
			break;
		case RetroJournalEntry::PARAM_PAUSE:
			v->mPauseScheduler.setScheduled(1, 0, dur, voiceTime);
			break;
		case RetroJournalEntry::PARAM_STOP:
			v->mStopScheduler.setScheduled(1, 0, dur, voiceTime);
			break;
		}
		journalParam_internal(aSlot, playIndex, aParam, aValue, t, aDuration);
		retroactiveEnd_internal(ci);
		return true;
	}
};
