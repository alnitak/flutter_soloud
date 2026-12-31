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
// ###### flutter_soloud local patch (worklet global volume) ######
#include "../../../device_lifecycle_test_hooks.h"
#include "soloud_thread.h"
#include <cstdint>
#include <cstring>
#include <thread>

// Getters - return information about SoLoud state

namespace SoLoud
{
	unsigned int Soloud::getVersion() const
	{
		return SOLOUD_VERSION;
	}

	float Soloud::getPostClipScaler() const
	{
		return mPostClipScaler.load(std::memory_order_acquire);
	}

	unsigned int Soloud::getMainResampler() const
	{
		return mResampler;
	}

	float Soloud::getGlobalVolume() const
	{
		// ###### flutter_soloud local patch (published voice state) ######
		// The mixer writes mGlobalVolume while a fade runs, under the audio
		// mutex: read the copy its last release published, as the voice
		// getters do.
#if SOLOUD_PUBLISHED_VOICE_STATE
		// ###### flutter_soloud local patch (worklet global volume) ######
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
		if (!soloud_test::useWebGlobalVolumeGetter)
#endif
			return mPublishedGlobalVolume.load(std::memory_order_acquire);
#endif
		// The web publishes no copy. Nor does it take the audio mutex: an
		// AudioWorklet callback that finds it held outputs a block of
		// silence, so a read polled from the UI would drop blocks. The value
		// the last write left, the mixer's own mid-block too.
		return mGlobalVolumeNow.load(std::memory_order_relaxed);
	}

	handle Soloud::getHandleFromVoice_internal(unsigned int aVoice) const
	{
		if (mVoice[aVoice] == 0)
			return 0;
		return (aVoice + 1) | (mVoice[aVoice]->mPlayIndex << 12);
	}

	int Soloud::getVoiceFromHandle_internal(handle aVoiceHandle) const
	{
		// If this is a voice group handle, pick the first handle from the group
		handle *h = voiceGroupHandleToArray_internal(aVoiceHandle);
		if (h != NULL) aVoiceHandle = *h;

		if (aVoiceHandle == 0) 
		{
			return -1;
		}

		int ch = (aVoiceHandle & 0xfff) - 1;
		unsigned int idx = aVoiceHandle >> 12;
		// The 12-bit slot field can name up to 4095 slots, more than
		// VOICE_COUNT: a made-up handle must not index past mVoice.
		if (ch < 0 || ch >= VOICE_COUNT)
			return -1;
		if (mVoice[ch] &&
			(mVoice[ch]->mPlayIndex & 0xfffff) == idx)
		{
			return ch;
		}
		return -1;		
	}

	unsigned int Soloud::getMaxActiveVoiceCount() const
	{
		// ###### flutter_soloud local patch (voice limit reads) ######
		// A play can check the limit while another thread resizes the pool,
		// and the setter writes mMaxActiveVoices under the audio mutex: read
		// the copy it stores with it, without waiting for a mix block.
		return mPublishedMaxActiveVoices.load(std::memory_order_acquire);
	}

	unsigned int Soloud::getActiveVoiceCount()
	{
		lockAudioMutex_internal();
		if (mActiveVoiceDirty)
			calcActiveVoices_internal();
		unsigned int c = mActiveVoiceCount;
		unlockAudioMutex_internal();
		return c;
	}

	unsigned int Soloud::getVoiceCount()
	{
		lockAudioMutex_internal();
		int i;
		int c = 0;
		for (i = 0; i < (signed)mHighestVoice; i++)
		{
			if (mVoice[i]) 
			{
				c++;
			}
		}
		unlockAudioMutex_internal();
		return c;
	}

	bool Soloud::isValidVoiceHandle(handle aVoiceHandle)
	{
		// voice groups are not valid voice handles
		if ((aVoiceHandle & 0xfffff000) == 0xfffff000)
			return 0;

		// ###### flutter_soloud local patch (published voice state) ######
#if SOLOUD_PUBLISHED_VOICE_STATE
		PublishedVoiceValues v;
		return readPublishedSlot_internal(aVoiceHandle, v);
#else
		lockAudioMutex_internal();
		if (getVoiceFromHandle_internal(aVoiceHandle) != -1)
		{
			unlockAudioMutex_internal();
			return 1;
		}
		unlockAudioMutex_internal();
		return 0;
#endif
	}


	time Soloud::getLoopPoint(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		time v = mVoice[ch]->mLoopPoint;
		unlockAudioMutex_internal();
		return v;
	}

	time Soloud::getLoopEndPoint(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		time v = mVoice[ch]->mLoopEndPoint;
		unlockAudioMutex_internal();
		return v;
	}

	// ###### flutter_soloud local patch (loop fade) ######
	time Soloud::getLoopFadeTime(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		time v = mVoice[ch]->mLoopFadeTime;
		unlockAudioMutex_internal();
		return v;
	}

	bool Soloud::getLooping(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		bool v = (mVoice[ch]->mFlags & AudioSourceInstance::LOOPING) != 0;
		unlockAudioMutex_internal();
		return v;
	}

	bool Soloud::getAutoStop(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		bool v = (mVoice[ch]->mFlags & AudioSourceInstance::DISABLE_AUTOSTOP) != 0;
		unlockAudioMutex_internal();
		return !v;
	}

	float Soloud::getInfo(handle aVoiceHandle, unsigned int mInfoKey)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		float v = mVoice[ch]->getInfo(mInfoKey);
		unlockAudioMutex_internal();
		return v;
	}

	float Soloud::getVolume(handle aVoiceHandle)
	{
		// ###### flutter_soloud local patch (published voice state) ######
#if SOLOUD_PUBLISHED_VOICE_STATE
		PublishedVoiceValues v;
		return readPublishedVoice_internal(aVoiceHandle, v) ? v.mVolume : 0;
#else
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		float v = mVoice[ch]->mSetVolume;
		unlockAudioMutex_internal();
		return v;
#endif
	}

	float Soloud::getOverallVolume(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		float v = mVoice[ch]->mOverallVolume;
		unlockAudioMutex_internal();
		return v;
	}

	float Soloud::getPan(handle aVoiceHandle)
	{
		// ###### flutter_soloud local patch (published voice state) ######
#if SOLOUD_PUBLISHED_VOICE_STATE
		PublishedVoiceValues v;
		return readPublishedVoice_internal(aVoiceHandle, v) ? v.mPan : 0;
#else
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		float v = mVoice[ch]->mPan;
		unlockAudioMutex_internal();
		return v;
#endif
	}

	time Soloud::getStreamTime(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		double v = mVoice[ch]->mStreamTime;
		unlockAudioMutex_internal();
		return v;
	}

	// ###### flutter_soloud local patch (reverse) ######
	// The position moves on by whole blocks: at its end, a voice that plays
	// backwards is past the start of its source.
	static double publicPosition(const AudioSourceInstance *aVoice)
	{
		return aVoice->mStreamPosition < 0 ? 0 : aVoice->mStreamPosition;
	}

	time Soloud::getStreamPosition(handle aVoiceHandle)
	{
		// ###### flutter_soloud local patch (published voice state) ######
#if SOLOUD_PUBLISHED_VOICE_STATE
		PublishedVoiceValues v;
		return readPublishedVoice_internal(aVoiceHandle, v) ? v.mPosition : 0;
#else
		return getStreamPositionLocked(aVoiceHandle);
#endif
	}

	// ###### flutter_soloud local patch (exact position read) ######
	// The body getStreamPosition() had before the published voice state.
	time Soloud::getStreamPositionLocked(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		double v = publicPosition(mVoice[ch]);
		unlockAudioMutex_internal();
		return v;
	}

	float Soloud::getRelativePlaySpeed(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 1;
		}
		float v = lastSetSpeed_internal(ch);
		unlockAudioMutex_internal();
		return v;
	}

	// ###### flutter_soloud local patch (reverse) ######
	bool Soloud::getReverse(handle aVoiceHandle)
	{
		return getRelativePlaySpeed(aVoiceHandle) < 0;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	bool Soloud::getPreservePitch(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		const int ch = getVoiceFromHandle_internal(aVoiceHandle);
		bool v = false;
		if (ch != -1)
			v = keepsPitch_internal((unsigned int)ch);
		unlockAudioMutex_internal();
		return v;
	}

	float Soloud::getSamplerate(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		float v = mVoice[ch]->mBaseSamplerate;
		unlockAudioMutex_internal();
		return v;
	}

	bool Soloud::getPause(handle aVoiceHandle)
	{
		// ###### flutter_soloud local patch (published voice state) ######
#if SOLOUD_PUBLISHED_VOICE_STATE
		PublishedVoiceValues v;
		return readPublishedVoice_internal(aVoiceHandle, v) && v.mPaused;
#else
		return getPauseLocked(aVoiceHandle);
#endif
	}

	// ###### flutter_soloud local patch (exact pause read) ######
	// The body getPause() had before the published voice state.
	bool Soloud::getPauseLocked(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		int v = !!(mVoice[ch]->mFlags & AudioSourceInstance::PAUSED);
		// ###### flutter_soloud local patch (declick) ######
		// A voice that is fading to its pause (setPauseWithFade) is paused
		// for the caller already: the state is the one that was asked for.
		if (mVoice[ch]->goesToPause())
			v = 1;
		unlockAudioMutex_internal();
		return v != 0;
	}

	bool Soloud::getProtectVoice(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		int v = !!(mVoice[ch]->mFlags & AudioSourceInstance::PROTECTED);
		unlockAudioMutex_internal();
		return v != 0;
	}

	int Soloud::findFreeVoice_internal()
	{
		int i;
		unsigned int lowest_play_index_value = 0xffffffff;
		int lowest_play_index = -1;
		// ###### flutter_soloud local patch (retired voices) ######
		// An empty slot kept for a voice that ended (see RetiredVoice) is
		// passed over, so that a rollback can put that voice back into it.
		int reserved = -1;
		
		// (slowly) drag the highest active voice index down
		if (mHighestVoice > 0 && mVoice[mHighestVoice - 1] == NULL)
			mHighestVoice--;
		
		for (i = 0; i < VOICE_COUNT; i++)
		{
			if (mVoice[i] == NULL)
			{
				if (mRetiredVoiceCount > 0 && isVoiceSlotReserved_internal(i))
				{
					if (reserved < 0)
						reserved = i;
					continue;
				}
				if (i+1 > (signed)mHighestVoice)
				{
					mHighestVoice = i + 1;
				}
				return i;
			}
			if (((mVoice[i]->mFlags & AudioSourceInstance::PROTECTED) == 0) && 
				mVoice[i]->mPlayIndex < lowest_play_index_value)
			{
				lowest_play_index_value = mVoice[i]->mPlayIndex;
				lowest_play_index = i;
			}
		}
		if (reserved >= 0)
		{
			// Every other slot is taken: a new voice matters more than the
			// end of an old one.
			unsigned int r = 0;
			while (r < mRetiredVoiceCount)
			{
				if (mRetiredVoice[r].mSlot == (unsigned int)reserved)
					releaseRetiredVoice_internal(r);
				else
					r++;
			}
			if (reserved + 1 > (signed)mHighestVoice)
				mHighestVoice = reserved + 1;
			return reserved;
		}
		if (lowest_play_index < 0)
		{
			// Every voice is taken and protected, so there is nothing that can
			// be stopped to make room. Report the failure instead of falling
			// through to stopVoice_internal(-1), which would convert -1 to
			// UINT_MAX and index mVoice[] out of bounds.
			return -1;
		}
		stopVoice_internal(lowest_play_index);
		return lowest_play_index;
	}

	unsigned int Soloud::getLoopCount(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1) 
		{
			unlockAudioMutex_internal();
			return 0;
		}
		int v = mVoice[ch]->mLoopCount;
		unlockAudioMutex_internal();
		return v;
	}

	// Returns current backend ID
	unsigned int Soloud::getBackendId()
	{
		return mBackendID;

	}

	// Returns current backend string
	const char * Soloud::getBackendString()
	{
		return mBackendString;
	}

	// Returns current backend channel count (1 mono, 2 stereo, etc)
	unsigned int Soloud::getBackendChannels()
	{
		return mChannels;
	}

	// Returns current backend sample rate
	unsigned int Soloud::getBackendSamplerate()
	{
		return mSamplerate;
	}

	// Returns current backend buffer size
	unsigned int Soloud::getBackendBufferSize()
	{
		return mBufferSize;
	}

	// Get speaker position in 3d space
	result Soloud::getSpeakerPosition(unsigned int aChannel, float &aX, float &aY, float &aZ)
	{
		if (aChannel >= mChannels)
			return INVALID_PARAMETER;
		aX = m3dSpeakerPosition[3 * aChannel + 0];
		aY = m3dSpeakerPosition[3 * aChannel + 1];
		aZ = m3dSpeakerPosition[3 * aChannel + 2];
		return SO_NO_ERROR;
	}

	// ###### flutter_soloud local patch (published voice state) ######
	// See PublishedVoiceState in soloud.h. The writer holds the audio mutex,
	// so there is one at a time, and it never waits: the audio thread
	// publishes too. A reader retries while a write is under way, which only
	// lasts the few stores below unless the writer is preempted among them.

	// Whether a published value is the one to publish, bit for bit. As
	// numbers, -0.0 equals 0.0 and a NaN equals nothing: a volume or pan set
	// from 0 to -0 would never be published, and a NaN would be published
	// again on every release of the mutex.
	static bool sameBits(float aA, float aB)
	{
		uint32_t a, b;
		memcpy(&a, &aA, sizeof(a));
		memcpy(&b, &aB, sizeof(b));
		return a == b;
	}

	static bool sameBits(double aA, double aB)
	{
		uint64_t a, b;
		memcpy(&a, &aA, sizeof(a));
		memcpy(&b, &aB, sizeof(b));
		return a == b;
	}

	void Soloud::publishVoiceSlot_internal(unsigned int aSlot)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		PublishedVoiceState &p = mPublishedVoice[aSlot];
		const AudioSourceInstance *voice = mVoice[aSlot];
		unsigned int h = 0;
		float volume = 0;
		float pan = 0;
		double position = 0;
		unsigned int paused = 0;
		double fadeOutTimeLeft = 0;
		if (voice != NULL)
		{
			h = getHandleFromVoice_internal(aSlot);
			volume = voice->mSetVolume;
			pan = voice->mPan;
			position = publicPosition(voice);
			// As the locked getPause(): a voice fading to its pause is paused
			// for the caller already.
			paused = ((voice->mFlags & AudioSourceInstance::PAUSED) ||
				voice->goesToPause()) ? 1 : 0;
			// As the locked getFadeOutTimeLeft() for one voice.
			if (mSamplerate > 0)
				fadeOutTimeLeft = voice->fadeOutSamplesLeft() / (time)mSamplerate;
		}
		// Unchanged since the last write (the common case, and every empty
		// slot): no write, so the readers of this slot never retry for it.
		// Only this writer stores these fields, so relaxed loads see its own
		// last stores. Compared bit for bit (sameBits()).
		if (p.mHandle.load(std::memory_order_relaxed) == h &&
			(h == 0 ||
			(sameBits(p.mVolume.load(std::memory_order_relaxed), volume) &&
			sameBits(p.mPan.load(std::memory_order_relaxed), pan) &&
			sameBits(p.mPosition.load(std::memory_order_relaxed), position) &&
			p.mPaused.load(std::memory_order_relaxed) == paused &&
			sameBits(p.mFadeOutTimeLeft.load(std::memory_order_relaxed), fadeOutTimeLeft))))
			return;
		const unsigned int seq = p.mSeq.load(std::memory_order_relaxed);
		p.mSeq.store(seq + 1, std::memory_order_relaxed);
		std::atomic_thread_fence(std::memory_order_release);
		p.mHandle.store(h, std::memory_order_relaxed);
		p.mVolume.store(volume, std::memory_order_relaxed);
		p.mPan.store(pan, std::memory_order_relaxed);
		p.mPosition.store(position, std::memory_order_relaxed);
		p.mPaused.store(paused, std::memory_order_relaxed);
		p.mFadeOutTimeLeft.store(fadeOutTimeLeft, std::memory_order_relaxed);
		p.mSeq.store(seq + 2, std::memory_order_release);
	}

	void Soloud::publishVoiceStates_internal()
	{
#if SOLOUD_PUBLISHED_VOICE_STATE
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// Slots at or past mHighestVoice are empty. Those between it and the
		// count published last time held a voice then: clear them too.
		unsigned int count = mHighestVoice > mPublishedVoiceCount ? mHighestVoice : mPublishedVoiceCount;
		if (count > VOICE_COUNT)
			count = VOICE_COUNT;
		unsigned int i;
		for (i = 0; i < count; i++)
			publishVoiceSlot_internal(i);
		mPublishedVoiceCount = mHighestVoice;
		mPublishedEngineTime.store(mStreamTime, std::memory_order_release);
		mPublishedGlobalVolume.store(mGlobalVolume, std::memory_order_release);
#endif
	}

	void Soloud::publishVoiceStateOf_internal(const AudioSourceInstance *aVoice)
	{
#if SOLOUD_PUBLISHED_VOICE_STATE
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (aVoice == NULL)
			return;
		unsigned int i;
		for (i = 0; i < mHighestVoice && i < VOICE_COUNT; i++)
		{
			if (mVoice[i] == aVoice)
			{
				publishVoiceSlot_internal(i);
				return;
			}
		}
#else
		(void)aVoice;
#endif
	}

	bool Soloud::readPublishedSlot_internal(handle aVoiceHandle, PublishedVoiceValues &aValues) const
	{
		// The slot as getVoiceFromHandle_internal() finds it: the low 12 bits
		// are the slot + 1, and the handle must be the one of the voice there.
		const unsigned int slot = (aVoiceHandle & 0xfff) - 1;
		if (aVoiceHandle == 0 || slot >= VOICE_COUNT)
			return false;
		const PublishedVoiceState &p = mPublishedVoice[slot];
		unsigned int h;
		unsigned int paused;
		unsigned int spins = 0;
		for (;;)
		{
			const unsigned int seq = p.mSeq.load(std::memory_order_acquire);
			if ((seq & 1) == 0)
			{
				h = p.mHandle.load(std::memory_order_relaxed);
				aValues.mVolume = p.mVolume.load(std::memory_order_relaxed);
				aValues.mPan = p.mPan.load(std::memory_order_relaxed);
				aValues.mPosition = p.mPosition.load(std::memory_order_relaxed);
				paused = p.mPaused.load(std::memory_order_relaxed);
				aValues.mFadeOutTimeLeft = p.mFadeOutTimeLeft.load(std::memory_order_relaxed);
				std::atomic_thread_fence(std::memory_order_acquire);
				if (p.mSeq.load(std::memory_order_relaxed) == seq)
					break;
			}
			// A write is under way: it is a few stores long, unless its
			// thread was preempted among them.
			if (++spins > 64)
				std::this_thread::yield();
		}
		aValues.mPaused = paused != 0;
		return h != 0 && h == aVoiceHandle;
	}

	bool Soloud::readPublishedVoice_internal(handle aVoiceHandle, PublishedVoiceValues &aValues)
	{
		if ((aVoiceHandle & 0xfffff000) != 0xfffff000)
			return readPublishedSlot_internal(aVoiceHandle, aValues);
		// As getVoiceFromHandle_internal(): a voice group answers for its
		// first voice, and a handle that names no group is taken as a voice
		// handle.
		lockVoiceGroups_internal();
		handle h = aVoiceHandle;
		const handle *group = voiceGroupHandleToArray_internal(aVoiceHandle);
		if (group != NULL)
			h = *group;
		const bool found = readPublishedSlot_internal(h, aValues);
		unlockVoiceGroups_internal();
		return found;
	}
}
