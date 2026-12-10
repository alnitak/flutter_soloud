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

// Core operations related to faders (not including filters)

namespace SoLoud
{
	void Soloud::schedulePause(handle aVoiceHandle, time aTime)
	{
		if (aTime <= 0)
		{
			setPause(aVoiceHandle, 1);
			return;
		}
		FOR_ALL_VOICES_PRE
		if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_PAUSE, 1.0f, aTime, playheadTimeLocked_internal()))
		{
			mVoice[ch]->mPauseScheduler.set(1, 0, aTime, mVoice[ch]->mStreamTime);
			journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_PAUSE, 1.0f, mStreamTime, aTime);
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::scheduleStop(handle aVoiceHandle, time aTime)
	{
		if (aTime <= 0)
		{
			stop(aVoiceHandle);
			return;
		}
		FOR_ALL_VOICES_PRE
		if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_STOP, 1.0f, aTime, playheadTimeLocked_internal()))
		{
			mVoice[ch]->mStopScheduler.set(1, 0, aTime, mVoice[ch]->mStreamTime);
			journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_STOP, 1.0f, mStreamTime, aTime);
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::scheduleStopAt(handle aVoiceHandle, time aEngineTime)
	{
		lockAudioMutex_internal();
		const time halfSample = mSamplerate > 0 ? (0.5 / (time)mSamplerate) : 0;
		time rel = aEngineTime - mStreamTime;
		if (rel < 0 && rel >= -halfSample)
		{
			aEngineTime = mStreamTime;
			rel = 0;
		}
		unlockAudioMutex_internal();
		// The countdown is in output samples and, like the delay countdown
		// used by playScheduled, starts from the first sample of the next
		// output buffer (whose position is exactly mStreamTime), so the
		// voice is stopped with sample accuracy.
		long long samples = rel > 0 ? (long long)floor(rel * mSamplerate + 0.5) : 0;
		FOR_ALL_VOICES_PRE
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// An in-window scheduled stop re-mixes the window so the voice goes
		// silent at exactly aEngineTime (clamped to the playhead when that is
		// already in the past) rather than surviving until the write head
		// catches up. Declines when the gate refuses, and for times beyond
		// the write head (ordinary future scheduling).
		if (!retroactiveStopVoiceAt_internal(ch, aEngineTime))
		{
			if (rel <= 0)
			{
				// The scheduled time is already in the past: stop immediately.
				stopVoice_internal(ch);
			}
			else
			{
				mVoice[ch]->mStopSamplesLeft = samples;
				// ###### flutter_soloud local patch (retired voices) ######
				mVoice[ch]->mStopEngineTime = aEngineTime;
			}
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (group fades) ######
	// The fades below start each voice from its own volume, pan or speed,
	// read under the audio mutex. A voice-group handle has none of its own:
	// the getters read the group's first voice, and every voice used to fade
	// from that value (or was set to aTo at once when it was equal to it).
	void Soloud::scheduleFadeAt(handle aVoiceHandle, time aEngineTime, float aTo, time aFadeTime, bool aThenStop)
	{
		lockAudioMutex_internal();
		const time playhead = playheadTimeLocked_internal();
		if (aEngineTime < playhead)
			aEngineTime = playhead;
		const time halfSample = mSamplerate > 0 ? (0.5 / (time)mSamplerate) : 0;
		time rel = aEngineTime - mStreamTime;
		if (rel < 0 && rel >= -halfSample)
		{
			aEngineTime = mStreamTime;
			rel = 0;
		}
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// A fade starting inside the rendered-but-unplayed window can start
		// at exactly aEngineTime instead of at the write head.
		// Note-off release fades (aThenStop with aFadeTime >= 8ms) do not need
		// retroactive re-mixing; fading from mStreamTime avoids costly ring rewrites
		// and prevents audio thread starvation during polyphonic releases.
		bool tryRetro = mRenderRing.isInited() && rel < 0 && (!aThenStop || aFadeTime < 0.008);
		unlockAudioMutex_internal();
		if (rel < 0 && !tryRetro)
		{
			// The scheduled time is already in the past: fade from write head.
			FOR_ALL_VOICES_PRE
			const float from = mVoice[ch]->mSetVolume;
			if (aFadeTime <= 0 || aTo == from)
			{
				mVoice[ch]->mVolumeFader.mActive = 0;
				setVoiceVolume_internal(ch, aTo);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime, 0);
			}
			else
			{
				mVoice[ch]->mVolumeFader.set(from, aTo, aFadeTime, mVoice[ch]->mStreamTime);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime, aFadeTime);
			}
			FOR_ALL_VOICES_POST
			if (aThenStop)
			{
				scheduleStopAt(aVoiceHandle, mStreamTime + aFadeTime);
			}
			return;
		}
		else if (tryRetro)
		{
			// ###### flutter_soloud local patch (fade then stop, refused re-mix) ######
			// The write head when a voice took the fallback below, -1 if
			// none did.
			time refusedAt = -1;
			FOR_ALL_VOICES_PRE
			if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_VOLUME, aTo, aFadeTime, aEngineTime))
			{
				// Gate declined: keep the legacy "fade from now" fallback.
				refusedAt = mStreamTime;
				const float from = mVoice[ch]->mSetVolume;
				if (aFadeTime <= 0 || aTo == from)
				{
					mVoice[ch]->mVolumeFader.mActive = 0;
					setVoiceVolume_internal(ch, aTo);
					journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime, 0);
				}
				else
				{
					mVoice[ch]->mVolumeFader.set(from, aTo, aFadeTime, mVoice[ch]->mStreamTime);
					journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime, aFadeTime);
				}
			}
			FOR_ALL_VOICES_POST
			// ###### flutter_soloud local patch (fade then stop, refused re-mix) ######
			// That fade runs from the write head, so the stop comes at its
			// end there. aEngineTime + aFadeTime, below, is behind the
			// write head for a fade this short: the stop was applied at
			// once and cut the voice at full level. With a voice group, the
			// voices that were re-mixed are silent from their own, earlier,
			// end of the fade until this stop.
			if (aThenStop && refusedAt >= 0)
			{
				scheduleStopAt(aVoiceHandle, refusedAt + aFadeTime);
				return;
			}
		}
		else
		{
			FOR_ALL_VOICES_PRE
			mVoice[ch]->mVolumeFader.setScheduled(mVoice[ch]->mSetVolume, aTo, aFadeTime, mVoice[ch]->mStreamTime + rel);
			journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime + rel, aFadeTime);
			FOR_ALL_VOICES_POST
		}
		if (aThenStop)
		{
			scheduleStopAt(aVoiceHandle, aEngineTime + aFadeTime);
		}
	}

	// ###### flutter_soloud local patch (stop with fade out) ######
	// stop() cuts the voice where it is, and a waveform cut away from zero
	// is a click. Here the voice fades to silence over aFadeTime and the
	// mixer ends it when the fade is over. The fade is a ramp of the
	// voice's declick gain (see AudioSourceInstance::mDeclickGain), not of
	// its volume: a volume change during the fade does not undo it, and the
	// voice keeps its rank among the active voices while it fades.
	//
	// The choice is made for each voice, since a voice group holds voices in
	// different states. A voice that is not being heard is stopped at once,
	// as stop() does: a fade would only keep it alive (a paused voice, or
	// one under a paused bus, is not mixed, and the ramp advances with the
	// mix) or let it be heard (one whose scheduled start is still to come,
	// or one that was just played and never mixed, would play for the
	// length of the fade). A voice that already has a stop scheduled, or a
	// shorter fade out running, keeps the nearest end, so a second call
	// never makes a voice last longer.
	//
	// With the render-ahead ring the fade starts at the write head, after
	// the audio that is already mixed, like the fades of scheduleFadeAt
	// that end with a stop: nothing is re-mixed.
	void Soloud::stopWithFade(handle aVoiceHandle, time aFadeTime)
	{
		if (!(aFadeTime > 0))
		{
			stop(aVoiceHandle);
			return;
		}
		FOR_ALL_VOICES_PRE
			AudioSourceInstance *voice = mVoice[ch];
			bool heard = !(voice->mFlags & (AudioSourceInstance::PAUSED | AudioSourceInstance::INAUDIBLE)) &&
				voice->mDelaySamples == 0 &&
				voice->mStreamTime > 0 &&
				!isHeldByBus_internal(ch);
			if (heard)
			{
				heard = false;
				unsigned int c;
				for (c = 0; c < MAX_CHANNELS; c++)
				{
					if (voice->mCurrentChannelVolume[c] > 1e-5f || voice->mCurrentChannelVolume[c] < -1e-5f)
					{
						heard = true;
						break;
					}
				}
			}
			// The length of the ramp in output samples, cut to the time
			// left before a stop that is already scheduled.
			time samples = heard ? floor(aFadeTime * (time)mSamplerate + 0.5) : 0;
			if (voice->mStopSamplesLeft >= 0 && (time)voice->mStopSamplesLeft < samples)
				samples = (time)voice->mStopSamplesLeft;
			if (voice->mStopScheduler.mActive > 0)
			{
				const time left = floor((voice->mStopScheduler.mEndTime - voice->mStreamTime) * (time)mSamplerate + 0.5);
				if (left < samples)
					samples = left;
			}
			if (samples > 4294967295.0)
				samples = 4294967295.0;
			if (!(samples >= 1))
			{
				// As stop().
				if (!retroactiveStopVoiceAt_internal(ch, playheadTimeLocked_internal()))
					stopVoice_internal(ch);
			}
			else if (voice->mDeclickAction != AudioSourceInstance::DECLICK_STOP ||
				(time)voice->mDeclickDelaySamples + (time)voice->mDeclickSamplesLeft > samples)
			{
				voice->mDeclickTarget = 0;
				voice->mDeclickSamplesLeft = (unsigned int)samples;
				voice->mDeclickDelaySamples = 0;
				voice->mDeclickAction = AudioSourceInstance::DECLICK_STOP;
				journalParam_internal(ch, voice->mPlayIndex, RetroJournalEntry::PARAM_DECLICK, 0.0f, mStreamTime,
					samples / (time)mSamplerate, AudioSourceInstance::DECLICK_STOP);
			}
		FOR_ALL_VOICES_POST
	}

	void Soloud::fadeVolume(handle aVoiceHandle, float aTo, time aTime)
	{
		if (aTime <= 0)
		{
			setVolume(aVoiceHandle, aTo);
			return;
		}

		FOR_ALL_VOICES_PRE
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// Start the fade at the playhead when the ring allows it. It fades
		// from the voice's value there, which the write head may already
		// have left: only the going-forward fade, from the write head, sets
		// a voice that is already at aTo there, as setVolume() would.
		if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_VOLUME, aTo, aTime, playheadTimeLocked_internal()))
		{
			const float from = mVoice[ch]->mSetVolume;
			if (aTo == from)
			{
				mVoice[ch]->mVolumeFader.mActive = 0;
				setVoiceVolume_internal(ch, aTo);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime, 0);
			}
			else
			{
				mVoice[ch]->mVolumeFader.set(from, aTo, aTime, mVoice[ch]->mStreamTime);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_VOLUME, aTo, mStreamTime, aTime);
			}
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::fadePan(handle aVoiceHandle, float aTo, time aTime)
	{
		if (aTime <= 0)
		{
			setPan(aVoiceHandle, aTo);
			return;
		}

		FOR_ALL_VOICES_PRE
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// As in fadeVolume().
		if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_PAN, aTo, aTime, playheadTimeLocked_internal()))
		{
			const float from = mVoice[ch]->mPan;
			if (aTo == from)
			{
				mVoice[ch]->mPanFader.mActive = 0;
				setVoicePan_internal(ch, aTo);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_PAN, aTo, mStreamTime, 0);
			}
			else
			{
				mVoice[ch]->mPanFader.set(from, aTo, aTime, mVoice[ch]->mStreamTime);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_PAN, aTo, mStreamTime, aTime);
			}
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::fadeRelativePlaySpeed(handle aVoiceHandle, float aTo, time aTime)
	{
		if (aTime <= 0)
		{
			setRelativePlaySpeed(aVoiceHandle, aTo);
			return;
		}
		FOR_ALL_VOICES_PRE
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// As in fadeVolume().
		if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_SPEED, aTo, aTime, playheadTimeLocked_internal()))
		{
			const float from = mVoice[ch]->mSetRelativePlaySpeed;
			if (aTo == from)
			{
				mVoice[ch]->mRelativePlaySpeedFader.mActive = 0;
				if (setVoiceRelativePlaySpeed_internal(ch, aTo) == SO_NO_ERROR)
					journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_SPEED, aTo, mStreamTime, 0);
			}
			else
			{
				mVoice[ch]->mRelativePlaySpeedFader.set(from, aTo, aTime, mVoice[ch]->mStreamTime);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_SPEED, aTo, mStreamTime, aTime);
			}
		}
		FOR_ALL_VOICES_POST
	}

	void Soloud::fadeGlobalVolume(float aTo, time aTime)
	{
		float from = getGlobalVolume();
		if (aTime <= 0 || aTo == from)
		{
			setGlobalVolume(aTo);
			return;
		}
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		lockAudioMutex_internal();
		mGlobalVolumeFader.set(from, aTo, aTime, mStreamTime);
		engineStateChanged_internal();
		unlockAudioMutex_internal();
	}


	void Soloud::oscillateVolume(handle aVoiceHandle, float aFrom, float aTo, time aTime)
	{
		if (aTime <= 0 || aTo == aFrom)
		{
			setVolume(aVoiceHandle, aTo);
			return;
		}

		FOR_ALL_VOICES_PRE
		mVoice[ch]->mVolumeFader.setLFO(aFrom, aTo, aTime, mVoice[ch]->mStreamTime);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::oscillatePan(handle aVoiceHandle, float aFrom, float aTo, time aTime)
	{
		if (aTime <= 0 || aTo == aFrom)
		{
			setPan(aVoiceHandle, aTo);
			return;
		}

		FOR_ALL_VOICES_PRE
		mVoice[ch]->mPanFader.setLFO(aFrom, aTo, aTime, mVoice[ch]->mStreamTime);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::oscillateRelativePlaySpeed(handle aVoiceHandle, float aFrom, float aTo, time aTime)
	{
		if (aTime <= 0 || aTo == aFrom)
		{
			setRelativePlaySpeed(aVoiceHandle, aTo);
			return;
		}
		
		FOR_ALL_VOICES_PRE
		mVoice[ch]->mRelativePlaySpeedFader.setLFO(aFrom, aTo, aTime, mVoice[ch]->mStreamTime);
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		voiceStateChanged_internal(ch);
		FOR_ALL_VOICES_POST
	}

	void Soloud::oscillateGlobalVolume(float aFrom, float aTo, time aTime)
	{
		if (aTime <= 0 || aTo == aFrom)
		{
			setGlobalVolume(aTo);
			return;
		}
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		lockAudioMutex_internal();
		mGlobalVolumeFader.setLFO(aFrom, aTo, aTime, mStreamTime);
		engineStateChanged_internal();
		unlockAudioMutex_internal();
	}
}
