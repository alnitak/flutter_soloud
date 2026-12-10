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
		return mGlobalVolume;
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
		return mMaxActiveVoices;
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

		lockAudioMutex_internal();
		if (getVoiceFromHandle_internal(aVoiceHandle) != -1)
		{
			unlockAudioMutex_internal();
			return 1;
		}
		unlockAudioMutex_internal();
		return 0;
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

	time Soloud::getStreamPosition(handle aVoiceHandle)
	{
		lockAudioMutex_internal();
		int ch = getVoiceFromHandle_internal(aVoiceHandle);
		if (ch == -1)
		{
			unlockAudioMutex_internal();
			return 0;
		}
		double v = mVoice[ch]->mStreamPosition;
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
		float v = mVoice[ch]->mSetRelativePlaySpeed;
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
		if (mVoice[ch]->mDeclickAction == AudioSourceInstance::DECLICK_PAUSE)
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
}
