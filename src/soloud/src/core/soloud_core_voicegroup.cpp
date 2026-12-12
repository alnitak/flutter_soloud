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

// ###### flutter_soloud local patch (voice group lifetime) ######
#include "../../../device_lifecycle_test_hooks.h"

// ###### flutter_soloud local patch (voice group allocation) ######
#include <new>

// Voice group operations

namespace SoLoud
{
	// Create a voice group. Returns 0 if unable (out of voice groups / out of memory)
	handle Soloud::createVoiceGroup()
	{
		lockAudioMutex_internal();
		// ###### flutter_soloud local patch (published voice state) ######
		// See mVoiceGroup: released before the audio mutex, whose release
		// may run the voice-ended callbacks.
		lockVoiceGroups_internal();

		// ###### flutter_soloud local patch (voice group allocation) ######
		// Every allocation below is nothrow, so the NULL checks after them
		// work: a std::bad_alloc would leave both mutexes locked, and leave
		// the export that called this through FFI, which aborts the app.
		unsigned int i;
		// Check if there's any deleted voice groups and re-use if found
		for (i = 0; i < mVoiceGroupCount; i++)
		{
			if (mVoiceGroup[i] == NULL)
			{
				mVoiceGroup[i] = new (std::nothrow) unsigned int[17];
				if (mVoiceGroup[i] == NULL)
				{
					unlockVoiceGroups_internal();
					unlockAudioMutex_internal();
					return 0;
				}
				mVoiceGroup[i][0] = 16;
				mVoiceGroup[i][1] = 0;
				unlockVoiceGroups_internal();
				unlockAudioMutex_internal();
				return 0xfffff000 | i;
			}		
		}
		if (mVoiceGroupCount == 4096)
		{
			unlockVoiceGroups_internal();
			unlockAudioMutex_internal();
			return 0;
		}
		unsigned int oldcount = mVoiceGroupCount;
		if (mVoiceGroupCount == 0)
		{
			mVoiceGroupCount = 4;
		}
		mVoiceGroupCount *= 2;
		unsigned int **vg = new (std::nothrow) unsigned int * [mVoiceGroupCount];
		if (vg == NULL)
		{
			mVoiceGroupCount = oldcount;
			unlockVoiceGroups_internal();
			unlockAudioMutex_internal();
			return 0;
		}
		for (i = 0; i < oldcount; i++)
		{
			vg[i] = mVoiceGroup[i];
		}

		for (; i < mVoiceGroupCount; i++)
		{
			vg[i] = NULL;
		}

		delete[] mVoiceGroup;
		mVoiceGroup = vg;
		i = oldcount;
		mVoiceGroup[i] = new (std::nothrow) unsigned int[17];
		if (mVoiceGroup[i] == NULL)
		{
			unlockVoiceGroups_internal();
			unlockAudioMutex_internal();
			return 0;
		}
		mVoiceGroup[i][0] = 16;
		mVoiceGroup[i][1] = 0;
		unlockVoiceGroups_internal();
		unlockAudioMutex_internal();
		return 0xfffff000 | i;
	}

	// Destroy a voice group. 
	result Soloud::destroyVoiceGroup(handle aVoiceGroupHandle)
	{
		// ###### flutter_soloud local patch (voice group lifetime) ######
		int c = aVoiceGroupHandle & 0xfff;
		lockAudioMutex_internal();
		if (!voiceGroupHandleToArray_internal(aVoiceGroupHandle))
		{
			unlockAudioMutex_internal();
			return INVALID_PARAMETER;
		}
		lockVoiceGroups_internal();
		delete[] mVoiceGroup[c];
		mVoiceGroup[c] = NULL;
		unlockVoiceGroups_internal();
		unlockAudioMutex_internal();
		return SO_NO_ERROR;
	}

	// Add a voice handle to a voice group
	result Soloud::addVoiceToGroup(handle aVoiceGroupHandle, handle aVoiceHandle)
	{
		// ###### flutter_soloud local patch (voice group lifetime) ######
		// Keep the audio mutex from lookup through trim and insertion.
		// A concurrent destroy could otherwise free the group in between.
		SOLOUD_TEST_BARRIER(voiceGroupBeforeLock);
		lockAudioMutex_internal();
		if (!voiceGroupHandleToArray_internal(aVoiceGroupHandle))
		{
			unlockAudioMutex_internal();
			return INVALID_PARAMETER;
		}
		// As before, silently ignore a voice that has already ended.
		if ((aVoiceHandle & 0xfffff000) == 0xfffff000 || getVoiceFromHandle_internal(aVoiceHandle) < 0)
		{
			unlockAudioMutex_internal();
			return SO_NO_ERROR;
		}
		int c = aVoiceGroupHandle & 0xfff;
		unsigned int i;
		lockVoiceGroups_internal();
		trimVoiceGroup_internal(aVoiceGroupHandle);

		for (i = 1; i < mVoiceGroup[c][0]; i++)
		{
			if (mVoiceGroup[c][i] == aVoiceHandle)
			{
				unlockVoiceGroups_internal();
				unlockAudioMutex_internal();
				return SO_NO_ERROR; // already there
			}

			if (mVoiceGroup[c][i] == 0)
			{
				mVoiceGroup[c][i] = aVoiceHandle;
				mVoiceGroup[c][i + 1] = 0;
				
				unlockVoiceGroups_internal();
				unlockAudioMutex_internal();
				return SO_NO_ERROR;
			}
		}
		
		// Full group, allocate more memory
		// ###### flutter_soloud local patch (voice group allocation) ######
		// Nothrow, see createVoiceGroup().
		unsigned int * n = new (std::nothrow) unsigned int[mVoiceGroup[c][0] * 2 + 1];
		if (n == NULL)
		{
			unlockVoiceGroups_internal();
			unlockAudioMutex_internal();
			return OUT_OF_MEMORY;
		}
		for (i = 0; i < mVoiceGroup[c][0]; i++)
			n[i] = mVoiceGroup[c][i];
		n[n[0]] = aVoiceHandle;
		n[n[0]+1] = 0;
		n[0] *= 2;
		delete[] mVoiceGroup[c];
		mVoiceGroup[c] = n;
		unlockVoiceGroups_internal();
		unlockAudioMutex_internal();
		return SO_NO_ERROR;
	}

	// Is this handle a valid voice group?
	bool Soloud::isVoiceGroup(handle aVoiceGroupHandle)
	{
		if ((aVoiceGroupHandle & 0xfffff000) != 0xfffff000)
			return 0;
		unsigned int c = aVoiceGroupHandle & 0xfff;
		// ###### flutter_soloud local patch (published voice state) ######
		// Under the voice groups' own mutex, not the audio mutex (see
		// mVoiceGroup).
#if SOLOUD_PUBLISHED_VOICE_STATE
		std::lock_guard<std::mutex> groupLock(mVoiceGroupMutex);
		return c < mVoiceGroupCount && mVoiceGroup[c] != NULL;
#else
		// ###### flutter_soloud local patch (voice group lifetime) ######
		lockAudioMutex_internal();
		bool res = c < mVoiceGroupCount && mVoiceGroup[c] != NULL;
		unlockAudioMutex_internal();

		return res;
#endif
	}

	// Is this voice group empty?
	bool Soloud::isVoiceGroupEmpty(handle aVoiceGroupHandle)
	{
		// ###### flutter_soloud local patch (voice group lifetime) ######
		SOLOUD_TEST_BARRIER(voiceGroupBeforeLock);
		lockAudioMutex_internal();
		handle *members = voiceGroupHandleToArray_internal(aVoiceGroupHandle);
		if (members)
		{
			lockVoiceGroups_internal();
			trimVoiceGroup_internal(aVoiceGroupHandle);
			unlockVoiceGroups_internal();
		}
		bool res = !members || members[0] == 0;
		unlockAudioMutex_internal();
		return res;
	}

	// ###### flutter_soloud local patch (voice group lifetime) ######
	// Both locks held, group validated. Use the live slots directly so
	// checking a member never drops the lock protecting the group array.
	void Soloud::trimVoiceGroup_internal(handle aVoiceGroupHandle)
	{
		handle *members = voiceGroupHandleToArray_internal(aVoiceGroupHandle);
		unsigned int live = 0;
		for (unsigned int i = 0; members[i] != 0; i++)
		{
			if (getVoiceFromHandle_internal(members[i]) >= 0)
				members[live++] = members[i];
		}
		members[live] = 0;
	}

	// ###### flutter_soloud local patch (published voice state) ######
	void Soloud::lockVoiceGroups_internal()
	{
#if SOLOUD_PUBLISHED_VOICE_STATE
		mVoiceGroupMutex.lock();
#endif
	}

	void Soloud::unlockVoiceGroups_internal()
	{
#if SOLOUD_PUBLISHED_VOICE_STATE
		mVoiceGroupMutex.unlock();
#endif
	}

	handle *Soloud::voiceGroupHandleToArray_internal(handle aVoiceGroupHandle) const
	{
		if ((aVoiceGroupHandle & 0xfffff000) != 0xfffff000)
			return NULL;
		unsigned int c = aVoiceGroupHandle & 0xfff;
		if (c >= mVoiceGroupCount)
			return NULL;
		if (mVoiceGroup[c] == NULL)
			return NULL;
		return mVoiceGroup[c] + 1;
	}

}
