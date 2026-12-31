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
#include "soloud_musicstretch.h"
#include "../../../device_lifecycle_test_hooks.h"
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
		// ###### flutter_soloud local patch (global volume rollback) ######
		globalVolumeChanged_internal();
		unlockAudioMutex_internal();
	}		

	result Soloud::setRelativePlaySpeed(handle aVoiceHandle, float aSpeed)
	{
		result retVal = SO_NO_ERROR;
		FOR_ALL_VOICES_PRE
			// ###### flutter_soloud local patch (reverse) ######
			// The ones of a group that can take the speed do.
			const result set = setPlaySpeed_internal(ch, aSpeed);
			if (set != SO_NO_ERROR)
				retVal = set;
			FOR_ALL_VOICES_POST
		return retVal;
	}

	// ###### flutter_soloud local patch (reverse) ######
	result Soloud::setPlaySpeed_internal(unsigned int aVoice, float aSpeed)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// Before anything is changed: the render-ahead ring sets the speed
		// from inside the mixer, where nobody hears of an error.
		const result checked = checkSpeed_internal(aVoice, aSpeed, lastSetSpeed_internal(aVoice) < 0);
		if (checked != SO_NO_ERROR)
			return checked;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		if (retroactiveParam_internal(aVoice, RetroJournalEntry::PARAM_SPEED, aSpeed, 0, playheadTimeLocked_internal()))
			return SO_NO_ERROR;
		mVoice[aVoice]->mRelativePlaySpeedFader.mActive = 0;
		const result set = setVoiceRelativePlaySpeed_internal(aVoice, aSpeed);
		if (set == SO_NO_ERROR)
			journalParam_internal(aVoice, mVoice[aVoice]->mPlayIndex, RetroJournalEntry::PARAM_SPEED, aSpeed, mStreamTime, 0);
		return set;
	}

	// ###### flutter_soloud local patch (reverse) ######
	result Soloud::setReverse(handle aVoiceHandle, bool aReverse)
	{
		result retVal = SO_NO_ERROR;
		FOR_ALL_VOICES_PRE
			const float speed = fabsf(lastSetSpeed_internal(ch));
			const result set = setPlaySpeed_internal(ch, aReverse ? -speed : speed);
			if (set != SO_NO_ERROR)
				retVal = set;
		FOR_ALL_VOICES_POST
		return retVal;
	}

	// ###### flutter_soloud local patch (reverse) ######
	result Soloud::startReversed(handle aVoiceHandle)
	{
		result retVal = SO_NO_ERROR;
		FOR_ALL_VOICES_PRE
			const result started = startReversed_internal(ch);
			if (started == SO_NO_ERROR)
			{
				// ###### flutter_soloud local patch (retroactive re-mix) ######
				// A speed set before it is journaled without the direction.
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_SPEED,
					mVoice[ch]->signedPlaySpeed(), mStreamTime, 0);
				voiceStateChanged_internal(ch);
			}
			else
				retVal = started;
		FOR_ALL_VOICES_POST
		return retVal;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	// A bus mixes other voices, and a source that writes into the mix
	// directly places its audio from the voice's rate: neither can be
	// stretched.
	// ###### flutter_soloud local patch (reverse) ######
	// Nor can a voice that plays backwards, or that its speed fader takes
	// there: the stretch counts the position forwards.
	static bool canStretch(const AudioSourceInstance *aVoice)
	{
		const Fader &speed = aVoice->mRelativePlaySpeedFader;
		return !aVoice->mIsBus &&
			!(aVoice->mFlags & AudioSourceInstance::REALTIME_DIRECT) &&
			!aVoice->mReverse &&
			// ###### flutter_soloud local patch (scratch) ######
			!aVoice->isScratched() &&
			!(speed.mActive > 0 && (speed.mFrom < 0 || speed.mTo < 0));
	}

	// ###### flutter_soloud local patch (time stretch) ######
	result Soloud::setPreservePitch(handle aVoiceHandle, bool aPreserve, unsigned int aMode)
	{
		if (aVoiceHandle == 0 || (aMode != TimeStretch::SPEECH && aMode != TimeStretch::MUSIC))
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
			return setVoicePreservePitch_internal(aVoiceHandle, aPreserve, aMode);
		result res = SO_NO_ERROR;
		unsigned int i;
		for (i = 0; i < count; i++)
		{
			const result r = setVoicePreservePitch_internal(members[i], aPreserve, aMode);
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
		// The format the voice has, or the one the data of a source that
		// takes its format from its data has: the voice takes it with its
		// next read. Its data may have come since the stretch was made.
		const bool fromData = voice->takesFormatFromData();
		float samplerate = voice->mBaseSamplerate;
		unsigned int channels = voice->mChannels;
		if ((!fromData || voice->dataFormat(samplerate, channels)) &&
			!TimeStretch::supports(samplerate, channels))
			return NOT_IMPLEMENTED;
		// A stretch still giving what it held since it was turned off goes
		// on from there. An empty one starts again with the voice's format.
		const bool stretches = stretch->isEmpty()
			? stretch->configure(voice->mBaseSamplerate, voice->mChannels)
			: stretch->isConfigured();
		if (!stretches && !fromData)
			return NOT_IMPLEMENTED;
		voice->mPreservePitch = true;
		voice->mStretches = stretches;
		// What the resampler has not played yet was counted one source
		// frame each, as it applied the speed: the mixer counts it at the
		// speed now (TimeStretch::recountShift()).
		if (stretches && voice->mDeclickAction != AudioSourceInstance::DECLICK_STARVED)
			voice->mHeardShift += stretch->recountShift(1, voice->mSetRelativePlaySpeed,
				unplayedFrames_internal(voice, false));
		updateVoiceRelativePlaySpeed_internal(aVoice);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		voiceStateChanged_internal(aVoice);
		return SO_NO_ERROR;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	result Soloud::setTimeStretchMode_internal(unsigned int aVoice, unsigned int aMode, bool aMusicChanged)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		TimeStretch *stretch = voice->mTimeStretch;
		const bool changed = stretch->getMode() != aMode || aMusicChanged;
		stretch->setMode(aMode);
		if (!voice->mPreservePitch)
			return enableTimeStretch_internal(aVoice);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		if (changed)
			voiceStateChanged_internal(aVoice);
		return keepsPitch_internal(aVoice) ? SO_NO_ERROR : NOT_IMPLEMENTED;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	bool Soloud::keepsPitch_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		if (!voice->mPreservePitch)
			return false;
		if (!voice->takesFormatFromData())
			return voice->mStretches;
		// A source that takes its format from its data: the format its data
		// has, which the voice takes with its next read, and its stretch,
		// made for every format it supports, with it. Without data yet, as
		// after a reset of a stream, the voice keeps its pitch once data
		// comes in such a format.
		float samplerate = voice->mBaseSamplerate;
		unsigned int channels = voice->mChannels;
		return !voice->dataFormat(samplerate, channels) || TimeStretch::supports(samplerate, channels);
	}

	// ###### flutter_soloud local patch (time stretch) ######
	void Soloud::freeUnneededMusicSnapshots_internal(float aSamplerate, unsigned int aChannels, unsigned int aMore)
	{
		// A batch at a time, of one format: the audio mutex is held
		// briefly, and released while they are deleted.
		enum { BATCH = 64 };
		FilterStateSnapshot *batch[BATCH];
		unsigned int n = BATCH;
		while (n > 0)
		{
			lockAudioMutex_internal();
			n = takeUnneededMusicSnapshots_internal(aSamplerate, aChannels, aMore, batch, BATCH);
			unlockAudioMutex_internal();
			unsigned int i;
			for (i = 0; i < n; i++)
				delete batch[i];
		}
	}

	// ###### flutter_soloud local patch (time stretch) ######
	MusicSnapshotBatch::~MusicSnapshotBatch()
	{
		unsigned int i;
		for (i = mGiven; i < mCount; i++)
			delete mItems[i];
		delete[] mItems;
	}

	bool MusicSnapshotBatch::fill(const MusicStretch &aMusic, unsigned int aCount)
	{
		if (aCount <= mCount)
			return true;
		FilterStateSnapshot **items = new (std::nothrow) FilterStateSnapshot *[aCount];
		if (items == NULL)
			return false;
		unsigned int i;
		for (i = 0; i < mCount; i++)
			items[i] = mItems[i];
		delete[] mItems;
		mItems = items;
		while (mCount < aCount)
		{
			FilterStateSnapshot *s = aMusic.newSnapshot();
			if (s == NULL)
				return false;
			mItems[mCount++] = s;
		}
		return true;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	// A TimeStretch for a voice of this format, or for any supported format
	// when its source takes its format from its data. NULL, with aResult
	// set, when it cannot be made.
	static TimeStretch *makeTimeStretch(bool aFromData, float aSamplerate, unsigned int aChannels,
		result &aResult)
	{
		TimeStretch *stretch = new (std::nothrow) TimeStretch();
		if (stretch == NULL)
		{
			aResult = OUT_OF_MEMORY;
			return NULL;
		}
		aResult = aFromData
			? stretch->init((float)TimeStretch::MAX_SAMPLERATE, MAX_CHANNELS)
			: stretch->init(aSamplerate, aChannels);
		if (aResult != SO_NO_ERROR)
		{
			delete stretch;
			return NULL;
		}
		return stretch;
	}

	// A MusicStretch for this format; aSnapshots: with the render-ahead ring.
	// NULL, with aResult set, when it cannot be made.
	static MusicStretch *makeMusicStretch(float aSamplerate, unsigned int aChannels, bool aSnapshots,
		result &aResult)
	{
		MusicStretch *music = new (std::nothrow) MusicStretch();
		aResult = music != NULL ? music->init(aSamplerate, aChannels, aSnapshots) : OUT_OF_MEMORY;
		if (aResult != SO_NO_ERROR)
		{
			delete music;
			return NULL;
		}
		return music;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	result Soloud::setVoicePreservePitch_internal(handle aVoiceHandle, bool aPreserve, unsigned int aMode)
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
				// What the stretch has given and the resampler has not
				// played yet was counted at the speed: the mixer counts it
				// one source frame each now (TimeStretch::recountShift()).
				if (voice->mStretches && voice->mTimeStretch != NULL &&
					voice->mDeclickAction != AudioSourceInstance::DECLICK_STARVED)
					voice->mHeardShift += voice->mTimeStretch->recountShift(
						voice->mSetRelativePlaySpeed, 1, unplayedFrames_internal(voice, false));
				voice->mPreservePitch = false;
				voice->mStretches = false;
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
		// A source that takes its format from its data can change it while
		// it plays: its stretch fits any supported format. A MusicStretch is
		// made for one format: the one the voice has, or for such a source
		// the one its data has, which the voice takes with its next read.
		// Until data has given it there is none: the speech algorithm
		// stretches.
		const bool fromData = voice->takesFormatFromData();
		float samplerate = voice->mBaseSamplerate;
		unsigned int channels = voice->mChannels;
		const bool formatKnown = !fromData || voice->dataFormat(samplerate, channels);
		// A format the stretch does not support, the voice's or the one its
		// data has: the resampler applies the speed, and the voice is left
		// as it is (getPreservePitch() reads false). A source that does not
		// know its format yet takes the switch, and finds out with the data.
		if (formatKnown && !TimeStretch::supports(samplerate, channels))
		{
			unlockAudioMutex_internal();
			return NOT_IMPLEMENTED;
		}
		const bool needsStretch = voice->mTimeStretch == NULL;
		const bool wantsMusic = aMode == TimeStretch::MUSIC && formatKnown &&
			MusicStretch::supports(samplerate, channels);
		const bool needsMusic = wantsMusic &&
			(needsStretch || !voice->mTimeStretch->hasMusicFor(samplerate, channels));
		// With the render-ahead ring each checkpoint keeps a snapshot of the
		// stretch, captured on the audio thread. A voice that has its
		// MusicStretch may still find the spares short of snapshots for it:
		// they are made for all the voices of a format together, and the
		// other voices may have taken them meanwhile.
		const unsigned int checkpoints = (unsigned int)mCheckpointPool.size();
		const bool topUp = wantsMusic && !needsMusic && checkpoints > 0 &&
			missingMusicSnapshots_internal(*voice->mTimeStretch->getMusic(), samplerate, channels, 0) > 0;
		if (!needsStretch && !needsMusic && !topUp)
		{
			const result r = setTimeStretchMode_internal(ch, aMode, false);
			unlockAudioMutex_internal();
			if (checkpoints > 0)
				freeUnneededMusicSnapshots_internal(samplerate, channels, 0);
			return r;
		}
		unlockAudioMutex_internal();
		// The snapshots of MusicStretches in the spares that no voice needs
		// go first: those of formats no voice has any more, and those beyond
		// what the voices of a format need, this one counted.
		if (checkpoints > 0)
			freeUnneededMusicSnapshots_internal(samplerate, channels, needsMusic ? 1 : 0);

		TimeStretch *stretch = NULL;
		if (needsStretch)
		{
			result allocated;
			stretch = makeTimeStretch(fromData, samplerate, channels, allocated);
			if (stretch == NULL)
				return allocated;
		}
		// The MusicStretch the voice lacks; or, when it has one, one that
		// only makes the snapshots the spares lack.
		MusicStretch *music = NULL;
		if (needsMusic || topUp)
		{
			result allocated;
			music = makeMusicStretch(samplerate, channels, checkpoints > 0, allocated);
			if (music == NULL)
			{
				delete stretch;
				return allocated;
			}
		}

		// A snapshot of a MusicStretch is large (about 500 KB in stereo at
		// 48 kHz): rather than allocate them on the audio thread, the spares
		// get those the voices of the format lack, this one counted, made
		// with the audio mutex released. What the spares lack is counted
		// again as the voice gets its MusicStretch, with the mutex held
		// throughout: another call may have changed it meanwhile.
		enum { MAX_ROUNDS = 4 };
		MusicSnapshotBatch spares;
		result res = SO_NO_ERROR;
		MusicStretch *unused = music;
		unsigned int round;
		for (round = 0;; round++)
		{
			lockAudioMutex_internal();
			ch = getVoiceFromHandle_internal(aVoiceHandle);
			if (ch < 0 || !canStretch(mVoice[ch]))
			{
				res = ch < 0 ? INVALID_PARAMETER : NOT_IMPLEMENTED;
				unlockAudioMutex_internal();
				break;
			}
			voice = mVoice[ch];
			// Another call may have given the voice a stretch, or a
			// MusicStretch, meanwhile.
			const bool installs = needsMusic &&
				(voice->mTimeStretch == NULL || !voice->mTimeStretch->hasMusicFor(samplerate, channels));
			unsigned int wanted = 0;
			if (music != NULL && checkpoints > 0)
			{
				const unsigned int missing =
					missingMusicSnapshots_internal(*music, samplerate, channels, installs ? 1 : 0);
				// The spares delete what they have no room for, and the
				// audio thread would then allocate: a voice that needs more
				// snapshots than that gets no MusicStretch.
				const unsigned int room = musicSnapshotRoom_internal();
				if (installs && missing > room)
				{
					res = OUT_OF_MEMORY;
					unlockAudioMutex_internal();
					break;
				}
				wanted = missing < room ? missing : room;
			}
			if (spares.count() < wanted && round < MAX_ROUNDS)
			{
				unlockAudioMutex_internal();
				if (!spares.fill(*music, wanted))
				{
					res = OUT_OF_MEMORY;
					break;
				}
				SOLOUD_TEST_BARRIER(musicSparesMade);
				continue;
			}
			if (voice->mTimeStretch == NULL)
			{
				voice->mTimeStretch = stretch;
				stretch = NULL;
			}
			bool musicChanged = false;
			if (installs)
			{
				// The one it had, or music when the one it has holds audio.
				unused = voice->mTimeStretch->setMusic(music);
				musicChanged = unused != music;
				// Without it the voice needs no snapshots of the format.
				if (!musicChanged && wanted > 0)
				{
					const unsigned int missing = missingMusicSnapshots_internal(*music, samplerate, channels, 0);
					if (missing < wanted)
						wanted = missing;
				}
			}
			spares.give(mFilterSnapshotSpares, wanted);
			res = setTimeStretchMode_internal(ch, aMode, musicChanged);
			unlockAudioMutex_internal();
			break;
		}
		delete unused;
		delete stretch;
		return res;
	}

	// ###### flutter_soloud local patch (birth stretch) ######
	BirthStretch::BirthStretch(PreservePitchRequest *aRequest)
		: mRequest(aRequest), mInstall(false), mSamplerate(0), mChannels(0), mCheckpoints(0),
		  mStretch(NULL), mMusic(NULL)
	{
	}

	BirthStretch::~BirthStretch()
	{
		delete mMusic;
		delete mStretch;
	}

	bool BirthStretch::accepts(PreservePitchRequest *aRequest)
	{
		if (aRequest == NULL)
			return true;
		// The result of this play: the play reads it as it goes.
		const bool valid = aRequest->mMode == TimeStretch::SPEECH || aRequest->mMode == TimeStretch::MUSIC;
		aRequest->mResult = valid ? SO_NO_ERROR : INVALID_PARAMETER;
		return valid;
	}

	// ###### flutter_soloud local patch (birth stretch) ######
	void Soloud::prepareBirthStretch_internal(BirthStretch &aBirth, AudioSource &aSound,
		AudioSourceInstance *aInstance)
	{
		PreservePitchRequest *request = aBirth.mRequest;
		// What setVoicePreservePitch_internal() decides, from the instance:
		// its constructor sets what canStretch() and takesFormatFromData()
		// read, and it takes the format of the sound as it is inserted.
		if (!canStretch(aInstance))
		{
			request->mResult = NOT_IMPLEMENTED;
			return;
		}
		const bool fromData = aInstance->takesFormatFromData();
		lockAudioMutex_internal();
		float samplerate = aSound.mBaseSamplerate;
		unsigned int channels = aSound.mChannels;
		const bool formatKnown = !fromData || aInstance->dataFormat(samplerate, channels);
		const unsigned int checkpoints = (unsigned int)mCheckpointPool.size();
		unlockAudioMutex_internal();
		if (formatKnown && !TimeStretch::supports(samplerate, channels))
		{
			request->mResult = NOT_IMPLEMENTED;
			return;
		}
		const bool wantsMusic = request->mMode == TimeStretch::MUSIC && formatKnown &&
			MusicStretch::supports(samplerate, channels);
		// The snapshots of MusicStretches in the spares that no voice needs
		// go first, this one counted.
		if (checkpoints > 0)
			freeUnneededMusicSnapshots_internal(samplerate, channels, wantsMusic ? 1 : 0);
		result made;
		TimeStretch *stretch = makeTimeStretch(fromData, samplerate, channels, made);
		MusicStretch *music = NULL;
		if (stretch != NULL && wantsMusic)
		{
			music = makeMusicStretch(samplerate, channels, checkpoints > 0, made);
			if (music == NULL)
			{
				delete stretch;
				stretch = NULL;
			}
		}
		if (stretch == NULL)
		{
			// Only memory stops the play: the voice plays without a stretch
			// for a format it refuses.
			request->mResult = made == OUT_OF_MEMORY ? OUT_OF_MEMORY : NOT_IMPLEMENTED;
			return;
		}
		aBirth.mInstall = true;
		aBirth.mStretch = stretch;
		aBirth.mMusic = music;
		aBirth.mSamplerate = samplerate;
		aBirth.mChannels = channels;
		aBirth.mCheckpoints = checkpoints;
	}

	// ###### flutter_soloud local patch (birth stretch) ######
	bool Soloud::lockAudioMutexForBirth_internal(BirthStretch &aBirth, AudioSource &aSound,
		AudioSourceInstance *aInstance)
	{
		if (aBirth.mRequest == NULL)
		{
			lockAudioMutex_internal();
			return true;
		}
		prepareBirthStretch_internal(aBirth, aSound, aInstance);
		// With the render-ahead ring, as for setPreservePitch(): the spares
		// get the snapshots of MusicStretches the voices of the format lack,
		// this one counted, made with the mutex released, and counted again
		// with it held, until the batch has them all.
		enum { MAX_ROUNDS = 4 };
		unsigned int round;
		for (round = 0;; round++)
		{
			lockAudioMutex_internal();
			if (aBirth.mRequest->mResult == OUT_OF_MEMORY)
				return false;
			if (aBirth.mMusic == NULL || aBirth.mCheckpoints == 0)
				return true;
			const unsigned int missing =
				missingMusicSnapshots_internal(*aBirth.mMusic, aBirth.mSamplerate, aBirth.mChannels, 1);
			// The spares delete what they have no room for, and the audio
			// thread would then allocate: a voice that needs more snapshots
			// than that is not made.
			if (missing > musicSnapshotRoom_internal())
			{
				aBirth.mRequest->mResult = OUT_OF_MEMORY;
				return false;
			}
			if (aBirth.mSpares.count() >= missing || round >= MAX_ROUNDS)
				return true;
			unlockAudioMutex_internal();
			if (!aBirth.mSpares.fill(*aBirth.mMusic, missing))
			{
				aBirth.mRequest->mResult = OUT_OF_MEMORY;
			}
			else
			{
				SOLOUD_TEST_BARRIER(birthMusicSparesMade);
			}
		}
	}

	// ###### flutter_soloud local patch (birth stretch) ######
	void Soloud::installBirthStretch_internal(BirthStretch &aBirth, unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!aBirth.mInstall || aVoice >= VOICE_COUNT || mVoice[aVoice] == NULL)
			return;
		aBirth.mInstall = false;
		AudioSourceInstance *voice = mVoice[aVoice];
		voice->mTimeStretch = aBirth.mStretch;
		aBirth.mStretch = NULL;
		bool musicChanged = false;
		if (aBirth.mMusic != NULL)
		{
			// The new stretch had none: what comes back is for the birth to
			// delete.
			MusicStretch *unused = voice->mTimeStretch->setMusic(aBirth.mMusic);
			musicChanged = unused != aBirth.mMusic;
			aBirth.mMusic = unused;
		}
		const result r = setTimeStretchMode_internal(aVoice, aBirth.mRequest->mMode, musicChanged);
		if (r != SO_NO_ERROR)
		{
			// The voice does not have the format the stretch was made for
			// (the sound changed meanwhile): it plays without it.
			aBirth.mStretch = voice->mTimeStretch;
			voice->mTimeStretch = NULL;
			aBirth.mRequest->mResult = r;
			return;
		}
		// The spares get the snapshots made for the voice, counted again now
		// that it counts itself: its insertion may have stopped a voice of
		// the format (findFreeVoice_internal()).
		if (musicChanged && aBirth.mCheckpoints > 0)
		{
			const unsigned int missing = missingMusicSnapshots_internal(
				*voice->mTimeStretch->getMusic(), aBirth.mSamplerate, aBirth.mChannels, 0);
			const unsigned int room = musicSnapshotRoom_internal();
			aBirth.mSpares.give(mFilterSnapshotSpares, missing < room ? missing : room);
		}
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

	// ###### flutter_soloud local patch (mix checkpoints) ######
	// Moves the resample blocks that aCheckpoint refers to, a pair for each voice
	// that had them, to the first pairs of a pool of aPairs. False if they are
	// more than that: the checkpoint is as it was.
	static bool moveCheckpointBlocks(MixCheckpoint &aCheckpoint, unsigned int aPairs)
	{
		int place[VOICE_COUNT];
		memset(place, -1, sizeof(place));
		unsigned int used = 0;
		size_t b;
		for (b = 0; b < aCheckpoint.mResampleBlocks.size(); b++)
		{
			const int block = aCheckpoint.mResampleBlocks[b].mBlock;
			if (block < 0)
				break;
			if (place[block / 2] < 0)
				place[block / 2] = (int)used++;
		}
		if (used > aPairs)
			return false;
		const auto moved = [&place](int aBlock)
		{
			return aBlock < 0 || place[aBlock / 2] < 0 ? -1 : place[aBlock / 2] * 2 + aBlock % 2;
		};
		for (b = 0; b < aCheckpoint.mResampleBlocks.size(); b++)
		{
			CheckpointResampleBlock &block = aCheckpoint.mResampleBlocks[b];
			if (block.mBlock < 0)
				break;
			block.mBlock = moved(block.mBlock);
		}
		size_t v;
		for (v = 0; v < aCheckpoint.mVoices.size(); v++)
		{
			CheckpointVoice &voice = aCheckpoint.mVoices[v];
			voice.mResampleBlock[0] = moved(voice.mResampleBlock[0]);
			voice.mResampleBlock[1] = moved(voice.mResampleBlock[1]);
		}
		// The new limit is the one of a re-mix from here on.
		aCheckpoint.mActiveVoiceDirty = true;
		return true;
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
				// ###### flutter_soloud local patch (time stretch) ######
				// The rest of the block is never played: what the stretch
				// moves the position by for it does not apply.
				voice->mHeardShift = 0;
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
			// A checkpoint refers to the resample pool by block index. The new
			// one is as good for it, as long as it has room for all the voices
			// that had blocks then: they move to its first places. With fewer
			// voices than were playing, the mix cannot be made again.
			if (!moveCheckpointBlocks(mCheckpointPool[i], aVoiceCount))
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
