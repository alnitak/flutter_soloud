/*
* SoLoud audio engine
*
* Mix checkpoints (flutter_soloud "Option B" retrofit, Phase 2 of
* OPTION_B_RETROACTIVE_REMIX_PLAN.md).
*
* At the end of every mix quantum (still under the audio mutex) the engine
* snapshots all state needed to reproduce that quantum's mix bit-exactly:
* engine POD state, per-voice POD state, resampler ping-pong block contents
* and -- where supported -- filter and source-consumption state via the
* captureState()/captureSourceState() virtuals. A retroactive event (Phase 3)
* restores the checkpoint at or before the event time and re-mixes forward.
*
* Storage is a fixed-size circular pool allocated in postinit_internal when
* the render-ahead ring is enabled; capture reuses the slots in place so the
* audio path never allocates (filters/sources that return heap snapshots are
* the documented exception -- Phase 2 built-ins all return nullptr).
*/

#ifndef SOLOUD_CHECKPOINT_H
#define SOLOUD_CHECKPOINT_H

#include "soloud.h"
#include "soloud_fader.h"
#include "soloud_filter.h"
#include "soloud_audiosource.h"

#include <vector>

namespace SoLoud
{
	// ###### flutter_soloud local patch (mix checkpoints) ######
	// Spare heap snapshots kept for reuse, so that capturing checkpoints on
	// the audio thread neither allocates nor frees in steady state: a
	// snapshot a checkpoint no longer needs is parked here and later refilled
	// in place (captureStateInto()/captureSourceStateInto()) by any voice of
	// the same snapshot type. Snapshots are grouped by their mKind tag; one
	// without a tag cannot be refilled and is deleted instead. Only used
	// under the audio mutex.
	template <class T>
	class SnapshotFreeList
	{
	public:
		enum { GROUPS = 16 };

		SnapshotFreeList() : mPerGroup(0)
		{
			unsigned int i;
			for (i = 0; i < GROUPS; i++)
				mKind[i] = 0;
		}
		~SnapshotFreeList() { clear(); }

		// Pre-size every group so that give() never allocates. A group that
		// is full deletes what it is given.
		void reserve(unsigned int aPerGroup)
		{
			mPerGroup = aPerGroup;
			unsigned int i;
			for (i = 0; i < GROUPS; i++)
				mItems[i].reserve(aPerGroup);
		}

		// Hands out a spare that aRefill(spare) accepted (it refills the
		// spare in place and returns true), or NULL. A group can hold
		// differently sized snapshots of one kind (e.g. an echo snapshot
		// taken before its delay line existed, next to ones with it), so up
		// to MAX_TRIES candidates per group are tried, newest first; a
		// refill rejects a mismatch before copying anything.
		enum { MAX_TRIES = 16 };
		template <class F>
		T *take(F aRefill)
		{
			unsigned int i;
			for (i = 0; i < GROUPS; i++)
			{
				std::vector<T *> &items = mItems[i];
				size_t tries = 0;
				size_t j = items.size();
				while (j > 0 && tries < MAX_TRIES)
				{
					j--;
					tries++;
					T *s = items[j];
					if (aRefill(s))
					{
						items[j] = items.back();
						items.pop_back();
						return s;
					}
				}
			}
			return 0;
		}

		// As take(), for a kind whose spares differ in size (a MusicStretch
		// makes them as large as its format needs): the spares aFits(spare)
		// rejects, without copying anything, are not counted as tries, so a
		// spare that fits is found however many others lie above it.
		template <class M, class F>
		T *take(M aFits, F aRefill)
		{
			unsigned int i;
			for (i = 0; i < GROUPS; i++)
			{
				std::vector<T *> &items = mItems[i];
				size_t tries = 0;
				size_t j = items.size();
				while (j > 0 && tries < MAX_TRIES)
				{
					j--;
					T *s = items[j];
					if (!aFits(s))
						continue;
					tries++;
					if (aRefill(s))
					{
						items[j] = items.back();
						items.pop_back();
						return s;
					}
				}
			}
			return 0;
		}

		// How many spares a group keeps: give() deletes what a full one is
		// given.
		unsigned int room() const { return mPerGroup; }

		// The first spare aFound(spare) accepts, in their order, or NULL.
		template <class F>
		T *find(F aFound) const
		{
			unsigned int i;
			size_t j;
			for (i = 0; i < GROUPS; i++)
			{
				for (j = 0; j < mItems[i].size(); j++)
				{
					if (aFound(mItems[i][j]))
						return mItems[i][j];
				}
			}
			return 0;
		}

		// How many spares aMatch(spare) accepts.
		template <class F>
		unsigned int count(F aMatch) const
		{
			unsigned int n = 0;
			unsigned int i;
			size_t j;
			for (i = 0; i < GROUPS; i++)
			{
				for (j = 0; j < mItems[i].size(); j++)
				{
					if (aMatch(mItems[i][j]))
						n++;
				}
			}
			return n;
		}

		void give(T *aSnapshot)
		{
			if (aSnapshot == 0)
				return;
			if (aSnapshot->mKind != 0 && mPerGroup != 0)
			{
				int group = -1;
				unsigned int i;
				for (i = 0; i < GROUPS && group < 0; i++)
				{
					if (mKind[i] == aSnapshot->mKind)
						group = (int)i;
				}
				for (i = 0; i < GROUPS && group < 0; i++)
				{
					if (mItems[i].empty())
						group = (int)i;
				}
				if (group >= 0 && mItems[group].size() < mPerGroup)
				{
					mKind[group] = aSnapshot->mKind;
					mItems[group].push_back(aSnapshot);
					return;
				}
			}
			delete aSnapshot;
		}

		void clear()
		{
			unsigned int i;
			size_t j;
			for (i = 0; i < GROUPS; i++)
			{
				for (j = 0; j < mItems[i].size(); j++)
					delete mItems[i][j];
				mItems[i].clear();
				mKind[i] = 0;
			}
		}

	private:
		const void *mKind[GROUPS];
		std::vector<T *> mItems[GROUPS];
		unsigned int mPerGroup;
	};

	// Per-voice snapshot: every mutable POD field of AudioSourceInstance,
	// copied by value. Pointers are never copied: mResampleData[0..1] are
	// stored as pool block indices and mFilter[] as owned heap snapshots.
	// mBaseSamplerate is immutable after init and intentionally not stored.
	struct CheckpointVoice
	{
		// Voice slot in Soloud::mVoice this snapshot belongs to.
		unsigned int mSlot;
		// Handle of the voice at capture time (diagnostics).
		handle mHandle;
		// Object identity: same slot + same play index = same instance.
		unsigned int mPlayIndex;
		unsigned int mLoopCount;
		unsigned int mFlags;
		float mPan;
		float mChannelVolume[MAX_CHANNELS];
		float mSetVolume;
		float mOverallVolume;
		float mSamplerate;
		unsigned int mChannels;
		float mSetRelativePlaySpeed;
		float mOverallRelativePlaySpeed;
		// ###### flutter_soloud local patch (time stretch) ######
		float mResampleSpeed;
		bool mPreservePitch;
		bool mStretches;
		// Whether the voice had a time stretch at capture time. A voice keeps
		// the one it is given until it ends.
		bool mStretchLive;
		double mHeardShift;
		double mHeardCarry;
		unsigned int mWraps;
		uint64_t mWrapFrom;
		uint64_t mWrapTo;
		unsigned int mBlocksRead;
		unsigned long long mBusRunStart;
		unsigned long long mBusRunEnd;
		unsigned int mBusRunOf;
		// ###### flutter_soloud local patch (reverse) ######
		bool mReverse;
		uint64_t mBlockFrame;
		uint64_t mBlockLoopStart;
		uint64_t mBlockLoopEnd;
		// ###### flutter_soloud local patch (scratch) ######
		// The time of the state its disc kept (Disc::keep()), below 0 for a
		// voice without a disc.
		double mDiscTime;
		time mStreamTime;
		time mStreamPosition;
		// Faders are POD and must be copied by value, never re-created:
		// Fader::get() treats a time before mStartTime as a clock rollover
		// and restarts the fade (soloud_fader.cpp), so the full fader state
		// must already be in place before any fader is ticked against
		// restored-past times.
		Fader mPanFader;
		Fader mVolumeFader;
		Fader mRelativePlaySpeedFader;
		Fader mPauseScheduler;
		Fader mStopScheduler;
		int mActiveFader;
		// Click-removal ramp state (panAndExpand); critical for bit-exactness.
		float mCurrentChannelVolume[MAX_CHANNELS];
		unsigned int mAudioSourceID;
		unsigned int mBusHandle;
		unsigned int mSrcOffset;
		unsigned int mLeftoverSamples;
		// ###### flutter_soloud local patch (voice tail) ######
		// Decides when the mixer auto-stops the voice.
		bool mSourceDrained;
		// ###### flutter_soloud local patch (filter tail) ######
		unsigned int mSilentFrames;
		unsigned int mDelaySamples;
		long long mStopSamplesLeft;
		// ###### flutter_soloud local patch (declick) ######
		float mDeclickGain;
		float mDeclickTarget;
		unsigned int mDeclickSamplesLeft;
		unsigned int mDeclickDelaySamples;
		int mDeclickAction;
		// ###### flutter_soloud local patch (virtual voice fade in) ######
		bool mLeftMix;
		// ###### flutter_soloud local patch (gap fade) ######
		bool mGapHadAudio;
		unsigned int mGapFadeInFrames;
		unsigned int mGapFadeInLeft;
		time mLoopPoint;
		time mLoopEndPoint;
		long long mLoopStartFrame;
		long long mLoopEndFrame;
		uint64_t mSourceSamplePosition;
		// ###### flutter_soloud local patch (loop fade) ######
		time mLoopFadeTime;
		uint64_t mLoopFadeOutEnd;
		uint64_t mLoopFadeOutFrames;
		uint64_t mLoopFadeInStart;
		uint64_t mLoopFadeInFrames;
		// Resample pool block indices mResampleData[0..1] pointed to, -1 for
		// NULL. The ping-pong order is significant: [0] holds the current
		// block, [1] the previous one.
		int mResampleBlock[2];
		// Whether mFilter[i] held a live filter instance at capture time
		// (mFilterState[i] alone cannot distinguish "no filter" from "filter
		// cannot be re-mixed").
		bool mFilterLive[FILTERS_PER_STREAM];
		// FilterInstance::mInstanceId of mFilter[i] at capture time, 0 for an
		// empty slot. Filters can be added, removed or replaced on a live
		// voice; a snapshot is only ever restored into the instance it came
		// from.
		unsigned long long mFilterId[FILTERS_PER_STREAM];
		// ###### flutter_soloud local patch (filter fade) ######
		// The fade of mFilter[i] (FilterInstance::mFadeGain and the two
		// fields after it), which the mixer moves on with the voice.
		float mFilterFadeGain[FILTERS_PER_STREAM];
		float mFilterFadeTarget[FILTERS_PER_STREAM];
		time mFilterFadeTime[FILTERS_PER_STREAM];
		// Owned heap snapshots of the voice's filter instances; nullptr where
		// the slot is empty or the filter cannot be re-mixed.
		FilterStateSnapshot *mFilterState[FILTERS_PER_STREAM];
		// Owned heap snapshot of the source-consumption state; nullptr when
		// the source is not restorable (live streams, synths).
		SourceStateSnapshot *mSourceState;
		// ###### flutter_soloud local patch (time stretch) ######
		// Owned heap snapshot of the voice's time stretch (a
		// TimeStretchSnapshot, recycled with the filter snapshots); nullptr
		// without a stretch, or when the capture failed.
		FilterStateSnapshot *mStretchState;
	};

	// One resample pool block that had an owner at capture time. Only the
	// live region (SAMPLE_GRANULARITY * owner's channel count floats, stored
	// channel-planar contiguously) is copied.
	struct CheckpointResampleBlock
	{
		// Block index in Soloud::mResampleData.
		int mBlock;
		// Voice slot of the block's owner at capture time.
		int mOwnerSlot;
		// Owner's channel count; the live region is mChannels *
		// SAMPLE_GRANULARITY floats at the start of mData.
		unsigned int mChannels;
		// Pre-sized to SAMPLE_GRANULARITY * MAX_CHANNELS floats.
		std::vector<float> mData;
	};

	// Full mixer snapshot at one mix-quantum boundary.
	struct MixCheckpoint
	{
		// Engine time (mStreamTime) at the boundary: the just-mixed quantum's
		// end = the next quantum's start.
		time mTime;
		// Render-ring write position in frames at capture time. The ring
		// top-up appends the just-mixed quantum right after mix_internal
		// returns, so at capture time the write head is one quantum behind
		// mTime (0 when mixing bypassed the ring entirely).
		unsigned long long mRingWritePosition;
		// Capture serial (1-based, monotonic); 0 = slot never written. A slot
		// is stale once the serial is more than one pool size behind the
		// engine's capture counter.
		unsigned long long mSerial = 0;
		// ###### flutter_soloud local patch (held voice replay) ######
		// Soloud::mCheckpointCaptures after this capture, re-captures in a
		// re-mix included: the checkpoint holds the births journaled at a
		// lower RetroJournalEntry::mStamp in the voices it captured.
		unsigned long long mCaptureStamp = 0;
		// Whether a rollback to this checkpoint can reproduce the mix
		// bit-exactly: every live voice is captured and restorable (paused
		// voices exempt -- their source state does not advance while paused)
		// and every global filter instance is snapshot-able. Computed at
		// capture time; when false, retroactive events degrade to
		// going-forward behavior (plan §7).
		bool mRestorable;

		// Engine-level POD state.
		float mGlobalVolume;
		Fader mGlobalVolumeFader;
		unsigned int mHighestVoice;
		unsigned int mPlayIndex;
		unsigned int mAudioSourceID;
		unsigned int mActiveVoice[VOICE_COUNT];
		unsigned int mActiveVoiceCount;
		bool mActiveVoiceDirty;

		// No 3d state: listener and source parameters are set through the
		// API, never by the mix, so a rollback keeps their live values (see
		// reapply3dVoices_internal). Nor the anchor of the clocked plays,
		// for the same reason: taken back, it would leave the next clocked
		// play to set another, away from the sounds placed with this one.

		// Owned heap snapshots of the global filter instances; nullptr where
		// the slot is empty or the filter cannot be re-mixed.
		FilterStateSnapshot *mFilterState[FILTERS_PER_STREAM];

		// Sparse per-voice snapshots, keyed by CheckpointVoice::mSlot.
		std::vector<CheckpointVoice> mVoices;
		// Resample pool blocks that had an owner at capture time.
		std::vector<CheckpointResampleBlock> mResampleBlocks;
	};

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// Capacity of the in-window event journal. If it ever fills, the oldest
	// entry is dropped and the next rollback that needed it degrades to
	// legacy behavior.
	#define RETRO_JOURNAL_CAPACITY 128

	// ###### flutter_soloud local patch (time stretch) ######
	// How many snapshots of MusicStretches, of all formats, the spares can
	// keep (see Soloud::musicSnapshotRoom_internal()).
	#define MUSIC_SNAPSHOT_ROOM 1024

	class MusicStretch;
	class TimeStretch;

	// ###### flutter_soloud local patch (time stretch) ######
	// Snapshots of a MusicStretch made for the spares with the audio mutex
	// released. Those not given to them are deleted.
	class MusicSnapshotBatch
	{
	public:
		MusicSnapshotBatch() : mItems(NULL), mCount(0), mGiven(0) {}
		~MusicSnapshotBatch();
		unsigned int count() const { return mCount; }
		// Makes snapshots with aMusic until there are aCount. False when
		// out of memory.
		bool fill(const MusicStretch &aMusic, unsigned int aCount);
		// Gives aSpares up to aCount of them. Under the audio mutex.
		void give(SnapshotFreeList<FilterStateSnapshot> &aSpares, unsigned int aCount)
		{
			while (mGiven < mCount && mGiven < aCount)
				aSpares.give(mItems[mGiven++]);
		}

	private:
		MusicSnapshotBatch(const MusicSnapshotBatch &);
		MusicSnapshotBatch &operator=(const MusicSnapshotBatch &);
		FilterStateSnapshot **mItems;
		unsigned int mCount;
		unsigned int mGiven;
	};

	// ###### flutter_soloud local patch (birth stretch) ######
	// What a play makes, with the audio mutex released, for a voice born with
	// its pitch kept (PreservePitchRequest; see
	// Soloud::lockAudioMutexForBirth_internal()). A local of the play: what
	// the voice does not take is deleted with it, once the play has released
	// the mutex.
	class BirthStretch
	{
	public:
		explicit BirthStretch(PreservePitchRequest *aRequest);
		~BirthStretch();
		// Whether a play can go on with aRequest (NULL, or a mode the
		// stretch has). Sets its result: SO_NO_ERROR, or INVALID_PARAMETER
		// when not.
		static bool accepts(PreservePitchRequest *aRequest);
		PreservePitchRequest *mRequest;
		// The stretch is made: the voice is to take it.
		bool mInstall;
		// The format it is made for: the sound's, or, for a source that
		// takes its format from its data, the one its data has.
		float mSamplerate;
		unsigned int mChannels;
		// The checkpoints of the render-ahead ring then.
		unsigned int mCheckpoints;
		TimeStretch *mStretch;
		// For the music algorithm, when the format is known.
		MusicStretch *mMusic;
		MusicSnapshotBatch mSpares;

	private:
		BirthStretch(const BirthStretch &);
		BirthStretch &operator=(const BirthStretch &);
	};

	// ###### flutter_soloud local patch (retroactive re-mix) ######
	// A rewrite of the ring that starts inside a mix quantum crossfades from
	// the old content over this many frames (see RenderRing::rewriteCrossfade):
	// the mixer ramps volumes over a whole quantum, so where the rewrite
	// starts the re-mixed audio may not continue the audio it replaces.
	#define RETRO_REWRITE_CROSSFADE_FRAMES 32

	// ###### flutter_soloud local patch (retroactive start) ######
	// How many times a retroactive voice start is placed again when the
	// device took the frames where the voice starts while the re-mix was
	// being computed (see Soloud::retroactiveVoiceStart_internal).
	#define RETRO_START_ATTEMPTS 3

	// ###### flutter_soloud local patch (retired voices) ######
	// How many ended voices are kept for a rollback at most (see
	// RetiredVoice). When one more ends, the one that ended first is deleted.
	#define RETRO_RETIRED_CAPACITY 64

	// A voice that has ended, kept for a rollback. The window a rollback
	// mixes again starts at the checkpoint at or before the playhead, so a
	// voice that ended after that checkpoint has to play its end again
	// there. Its instance is kept here, out of the voice table, and
	// retroactiveBegin_internal() puts it back into its slot for the length
	// of the re-mix. To everything else the voice is over: its handle is
	// invalid, its ended event was sent, and its slot stays empty, reserved
	// so that the instance can go back to it (findFreeVoice_internal()).
	struct RetiredVoice
	{
		AudioSourceInstance *mInstance;
		unsigned int mSlot;
		unsigned int mPlayIndex;
		// Engine time from which the voice is not in the mix: the mix clock
		// when it was stopped, which is the end of the quantum it ended in
		// when the mixer stopped it, or the time of the stop that cut it
		// inside a quantum (mExactEnd).
		time mEndTime;
		// mEndTime is where a scheduled or retroactive stop cut the voice,
		// inside a quantum: a re-mix stops it there again.
		bool mExactEnd;
		// The instance is back in the voice table, for the re-mix in
		// progress.
		bool mInTable;
		// The voice a retroactive start is placing, which ended inside the
		// window: its end is reported when the placement is final.
		bool mHeld;
	};

	// One entry of the in-window event journal. Events that landed after a
	// checkpoint was taken (voices played, voices stopped, parameters changed)
	// are erased from live state by a rollback to that checkpoint; the journal
	// re-applies them on top of the restore before the re-mix (plan §4.5).
	// Births never reference the AudioSource: replay resets the POD fields of
	// the live AudioSourceInstance object (same slot + same play index = same
	// object; a mismatch means the slot was stolen or stopped -- drop the
	// entry).
	struct RetroJournalEntry
	{
		enum Type
		{
			BIRTH = 0,
			DEATH = 1,
			// Immediate parameter change (volume/pan/speed/pause) applied
			// retroactively at mTime. Replayed as a zero-duration scheduled
			// fader, which ticks at quantum boundaries (quantum accuracy).
			PARAM = 2
		};
		// PARAM kinds.
		enum Param
		{
			PARAM_VOLUME = 0,
			PARAM_PAN = 1,
			PARAM_SPEED = 2,
			PARAM_PAUSE = 3,
			PARAM_STOP = 4,
			// ###### flutter_soloud local patch (declick) ######
			// A ramp of the declick gain (AudioSourceInstance::mDeclickGain)
			// to mValue over mDuration, followed by mDeclickAction. It is
			// never applied retroactively: it starts at the write head, and
			// replay puts it back at that time.
			PARAM_DECLICK = 5
		};
		int mType;
		// Engine time of the event: for births the first sounding sample,
		// for deaths the mix clock at the stop, for params the playhead time
		// the change takes effect at.
		time mTime;
		// Births only: engine mix clock when the snapshot was taken. Used to
		// keep the voice's own stream clocks consistent across nested
		// rollbacks (the voice starts ticking at the checkpoint time in the
		// re-mix, earlier than its real insertion).
		time mSnapshotEngineTime;
		// ###### flutter_soloud local patch (held voice replay) ######
		// Births only: Soloud::mCheckpointCaptures when the record was last
		// written or moved. A checkpoint captured since that holds the voice
		// has the voice as this birth made it.
		unsigned long long mStamp = 0;
		unsigned int mSlot;
		unsigned int mPlayIndex;
		// Births only: whether the voice can be re-mixed at all (its source
		// and filters produced snapshots at journal time). Paused-at-birth
		// voices are always restorable: their source state does not advance
		// while paused.
		bool mRestorable;
		// PARAM only: which parameter (enum Param), its starting value, and its new value.
		int mParam;
		float mFrom;
		float mValue;
		// PARAM only: fade duration in seconds (0 = step change; replay uses
		// the zero-duration RETRO_FADE_TIME step for it).
		time mDuration;
		// ###### flutter_soloud local patch (declick) ######
		// PARAM_DECLICK only: what follows the ramp
		// (AudioSourceInstance::DECLICK_ACTION).
		int mDeclickAction = 0;
		// Births only: full POD snapshot of the instance right after
		// creation, including owned heap snapshots of source/filter state.
		CheckpointVoice mBirth;
	};
};

#endif // SOLOUD_CHECKPOINT_H
