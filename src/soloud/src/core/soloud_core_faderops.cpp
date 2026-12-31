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

	void Soloud::scheduleStop(handle aVoiceHandle, time aTime, time aFadeTime)
	{
		if (aTime <= 0)
		{
			stop(aVoiceHandle);
			return;
		}
		// ###### flutter_soloud local patch (stop fade) ######
		// The scheduler below stops a voice at the end of the mix buffer
		// its time falls in. A fade must end on the stop, so this one is
		// counted in output samples, as scheduleStopAt() does, from what is
		// heard now. Like the scheduler it waits while the voice is paused.
		if (aFadeTime > 0)
		{
			lockAudioMutex_internal();
			const time at = playheadTimeLocked_internal() + aTime;
			unlockAudioMutex_internal();
			FOR_ALL_VOICES_PRE
			// It replaces a stop the scheduler holds, here and in any
			// rollback: the checkpoints still have it.
			if (mVoice[ch]->mStopScheduler.mActive != 0)
			{
				mVoice[ch]->mStopScheduler.mActive = 0;
				voiceStateChanged_internal(ch);
			}
			FOR_ALL_VOICES_POST
			scheduleStopAt(aVoiceHandle, at, aFadeTime);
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

	void Soloud::scheduleStopAt(handle aVoiceHandle, time aEngineTime, time aFadeTime)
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
		// ###### flutter_soloud local patch (stop fade) ######
		// More samples than a long long counts are a stop that never
		// comes, and a fade longer than the counter of its samples is one
		// of that length.
		long long samples = 0;
		if (rel > 0)
			samples = rel * mSamplerate >= 4.0e18 ? 4000000000000000000LL : (long long)floor(rel * mSamplerate + 0.5);
		long long fadeSamples = 0;
		if (aFadeTime > 0)
		{
			const time fade = floor(aFadeTime * mSamplerate + 0.5);
			fadeSamples = fade >= 4294967295.0 ? 4294967295LL : (long long)fade;
		}
		FOR_ALL_VOICES_PRE
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// An in-window scheduled stop re-mixes the window so the voice goes
		// silent at exactly aEngineTime (clamped to the playhead when that is
		// already in the past) rather than surviving until the write head
		// catches up. Declines when the gate refuses, and for times beyond
		// the write head (ordinary future scheduling).
		// ###### flutter_soloud local patch (stop fade) ######
		// The fade of the stop this one replaces has reached the write head:
		// a re-mix would start the window again at full level, a step for
		// what is being heard. A stop past the write head goes forward from
		// there instead (see setStopCountdown_internal()).
		const bool fadeRunning = rel > 0 && mVoice[ch]->mStopFadeSamples > 0 &&
			mVoice[ch]->mStopSamplesLeft >= 0 &&
			mVoice[ch]->mStopSamplesLeft < (long long)mVoice[ch]->mStopFadeSamples;
		if (fadeRunning || !retroactiveStopVoiceAt_internal(ch, aEngineTime, aFadeTime))
		{
			if (rel <= 0)
			{
				// ###### flutter_soloud local patch (stop fade) ######
				// With the render-ahead ring a time behind the write head
				// may be ahead of what is heard. When the window cannot be
				// mixed again the stop comes late, at the write head, and
				// its fade with it: as long as it would have been heard.
				long long lateFade = 0;
				if (fadeSamples > 0 && mSamplerate > 0 &&
					!(mVoice[ch]->mFlags & AudioSourceInstance::PAUSED))
				{
					const time ahead = aEngineTime - playheadTimeLocked_internal();
					if (ahead > 0)
						lateFade = (long long)floor(ahead * mSamplerate + 0.5);
					if (lateFade > fadeSamples)
						lateFade = fadeSamples;
				}
				if (lateFade > 0)
				{
					setStopCountdown_internal(ch, lateFade, mStreamTime + (time)lateFade / (time)mSamplerate, lateFade);
				}
				else
				{
					// The scheduled time is already in the past: stop immediately.
					stopVoice_internal(ch);
				}
			}
			else
			{
				// ###### flutter_soloud local patch (stop fade) ######
				// With the render-ahead ring this is a stop past the write
				// head, or one whose re-mix was refused: the fade starts at
				// the write head at the earliest.
				setStopCountdown_internal(ch, samples, aEngineTime, fadeSamples);
			}
		}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (stop fade) ######
	void Soloud::setStopCountdown_internal(unsigned int aVoice, long long aSamples, time aEngineTime, long long aFadeSamples)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		// The fade of the stop this one replaces may be running. The new
		// one starts from a gain of 1: what the old one had reached goes to
		// the declick gain, which comes back to 1 by itself, so the sound
		// does not step up.
		if (voice->mStopFadeSamples > 0 && voice->mStopSamplesLeft >= 0 &&
			voice->mStopSamplesLeft < (long long)voice->mStopFadeSamples)
		{
			voice->mDeclickGain *= (float)voice->mStopSamplesLeft / (float)voice->mStopFadeSamples;
			if (voice->mDeclickSamplesLeft == 0 &&
				voice->mDeclickAction == AudioSourceInstance::DECLICK_NONE)
			{
				time samples = declickSamples_internal(aVoice, 1.0f, AudioSourceInstance::DECLICK_RELEASE_TIME);
				if (!(samples >= 1))
					samples = 1;
				// Not journaled: the gain is not at rest, so this pins the
				// voice (see declickRamp_internal()).
				declickRamp_internal(aVoice, 1.0f, samples, AudioSourceInstance::DECLICK_NONE);
			}
			else
			{
				// A ramp is moving the gain: it goes on from here.
				voiceStateChanged_internal(aVoice);
			}
		}
		voice->mStopSamplesLeft = aSamples;
		// ###### flutter_soloud local patch (retired voices) ######
		voice->mStopEngineTime = aEngineTime;
		// The fade takes the samples there are before the stop.
		if (aFadeSamples > aSamples)
			aFadeSamples = aSamples;
		voice->mStopFadeSamples = aFadeSamples > 0 ? (unsigned int)aFadeSamples : 0;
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
			stopVoiceWithFade_internal(ch, aFadeTime);
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (declick) ######
	void Soloud::stopVoiceWithFade_internal(unsigned int aVoice, time aFadeTime)
	{
		const unsigned int ch = aVoice;
		AudioSourceInstance *voice = mVoice[ch];
		// The length of the ramp in output samples, cut to the time
		// left before a stop that is already scheduled. A voice that a
		// seek or a pause is already fading has less of it left to do.
		time samples = isVoiceHeard_internal(ch) ? declickSamples_internal(ch, 0.0f, aFadeTime) : 0;
		if (voice->mStopSamplesLeft >= 0 && (time)voice->mStopSamplesLeft < samples)
			samples = (time)voice->mStopSamplesLeft;
		if (voice->mStopScheduler.mActive > 0)
		{
			const time left = floor((voice->mStopScheduler.mEndTime - voice->mStreamTime) * (time)mSamplerate + 0.5);
			if (left < samples)
				samples = left;
		}
		if (!(samples >= 1))
		{
			// As stop().
			if (!retroactiveStopVoiceAt_internal(ch, playheadTimeLocked_internal()))
				stopVoice_internal(ch);
		}
		else if (voice->mDeclickAction != AudioSourceInstance::DECLICK_STOP ||
			(time)voice->mDeclickDelaySamples + (time)voice->mDeclickSamplesLeft > samples)
		{
			declickRamp_internal(ch, 0.0f, samples, AudioSourceInstance::DECLICK_STOP);
		}
	}

	// ###### flutter_soloud local patch (declick) ######
	void Soloud::stopAllWithFade(time aFadeTime)
	{
		if (!(aFadeTime > 0))
		{
			stopAll();
			return;
		}
		int i;
		lockAudioMutex_internal();
		for (i = 0; i < (signed)mHighestVoice; i++)
		{
			if (mVoice[i])
				stopVoiceWithFade_internal(i, aFadeTime);
		}
		unlockAudioMutex_internal();
	}

	// ###### flutter_soloud local patch (declick) ######
	// The voices of the sound that are heard fade and end; the source
	// itself is left as it is, with the instances the engine keeps of it
	// (unlike stopAudioSource(), which a caller uses before destroying it).
	void Soloud::stopAudioSourceWithFade(AudioSource &aSound, time aFadeTime)
	{
		if (!(aFadeTime > 0))
		{
			stopAudioSource(aSound);
			return;
		}
		if (!aSound.mAudioSourceID)
			return;
		int i;
		lockAudioMutex_internal();
		for (i = 0; i < (signed)mHighestVoice; i++)
		{
			if (mVoice[i] && mVoice[i]->mAudioSourceID == aSound.mAudioSourceID)
			{
				stopVoiceWithFade_internal(i, aFadeTime);
			}
			else if (mVoice[i])
			{
				// An instance waiting in a Queue has no gain of its own
				// to fade: it is taken out, as stopAudioSource() does.
				mVoice[i]->stopChildAudioSource_internal(aSound.mAudioSourceID);
			}
		}
		unlockAudioMutex_internal();
	}

	// ###### flutter_soloud local patch (declick) ######
	bool Soloud::isVoiceHeard_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		if (voice == NULL)
			return false;
		// Not paused (also to buffer) nor under a paused bus, started (a
		// scheduled start is still to come, or it was just played and never
		// mixed) and not silent.
		if ((voice->mFlags & (AudioSourceInstance::PAUSED | AudioSourceInstance::INAUDIBLE)) ||
			voice->mDelaySamples != 0 ||
			!(voice->mStreamTime > 0) ||
			isHeldByBus_internal(aVoice))
			return false;
		// Only the channels the voice is mixed into: the mixer moves these
		// to the volume that was set, and leaves the others as they were
		// when the voice started.
		unsigned int channels = mChannels;
		if (voice->mBusHandle != 0)
		{
			const int bus = getVoiceFromHandle_internal(voice->mBusHandle);
			if (bus >= 0 && mVoice[bus] != NULL)
				channels = mVoice[bus]->mChannels;
		}
		if (channels > MAX_CHANNELS)
			channels = MAX_CHANNELS;
		unsigned int c;
		for (c = 0; c < channels; c++)
		{
			if (voice->mCurrentChannelVolume[c] > 1e-5f || voice->mCurrentChannelVolume[c] < -1e-5f)
				return true;
		}
		return false;
	}

	// ###### flutter_soloud local patch (declick) ######
	// The slope is that of a whole ramp (from 1 to 0, or back) of aFadeTime,
	// so a ramp that starts half way, as when a fade is turned back, takes
	// half the time.
	time Soloud::declickSamples_internal(unsigned int aVoice, float aTarget, time aFadeTime)
	{
		float distance = aTarget - mVoice[aVoice]->mDeclickGain;
		if (distance < 0)
			distance = -distance;
		if (distance > 1)
			distance = 1;
		const time samples = floor(aFadeTime * (time)mSamplerate * (time)distance + 0.5);
		if (!(samples > 0))
			return 0;
		return samples > 4294967295.0 ? 4294967295.0 : samples;
	}

	// ###### flutter_soloud local patch (declick) ######
	// With the render-ahead ring a ramp starts at the write head, after the
	// audio that is already mixed: nothing is re-mixed for it. A rollback
	// made for something else must still mix the same ramp again:
	// - a ramp on a voice whose gain is at rest is journaled, and replay
	//   puts it back at its time;
	// - the journal keeps one ramp for each voice, so a ramp that replaces
	//   another (a fade turned back, a fade in after a hold) pins the voice
	//   instead: no rollback goes back past this point, as after a seek.
	void Soloud::declickRamp_internal(unsigned int aVoice, float aTarget, time aSamples, int aAction)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		const bool atRest = voice->mDeclickGain == 1.0f &&
			voice->mDeclickSamplesLeft == 0 &&
			voice->mDeclickAction == AudioSourceInstance::DECLICK_NONE;
		if (!(aSamples >= 1))
			aSamples = 0;
		if (aSamples > 4294967295.0)
			aSamples = 4294967295.0;
		voice->mDeclickTarget = aTarget;
		voice->mDeclickSamplesLeft = (unsigned int)aSamples;
		voice->mDeclickDelaySamples = 0;
		voice->mDeclickAction = aAction;
		if (voice->mDeclickSamplesLeft == 0)
			voice->mDeclickGain = aTarget;
		if (atRest)
			journalParam_internal(aVoice, voice->mPlayIndex, RetroJournalEntry::PARAM_DECLICK, aTarget, mStreamTime,
				aSamples / (time)mSamplerate, aAction);
		else
			voiceStateChanged_internal(aVoice);
	}

	// ###### flutter_soloud local patch (declick) ######
	void Soloud::declickHold_internal(unsigned int aVoice)
	{
		AudioSourceInstance *voice = mVoice[aVoice];
		voice->mDeclickGain = 0.0f;
		voice->mDeclickAction = AudioSourceInstance::DECLICK_NONE;
		voice->mDeclickTarget = 1.0f;
		voice->mDeclickDelaySamples = (unsigned int)(AudioSourceInstance::DECLICK_HOLD_TIME * (double)mSamplerate);
		voice->mDeclickSamplesLeft = (unsigned int)(AudioSourceInstance::DECLICK_RELEASE_TIME * (double)mSamplerate);
		if (voice->mDeclickSamplesLeft == 0)
			voice->mDeclickSamplesLeft = 1;
	}

	// ###### flutter_soloud local patch (starved voice) ######
	// The gap fade (Soloud::readSourceSamples_internal()) has brought the
	// source to silence, so a voice without filters is silent: it is paused at
	// once. Filters may still hold audio that they play late, with that fade
	// behind it, or ring (an echo, a reverb). Paused now, the voice would be
	// cut there with a click, and the rest of it would come with the data. It
	// plays on for as long as its filters are late, and then fades whatever
	// rings.
	//
	// Nothing is journaled for the render-ahead ring: it is the mix itself
	// that starts this, so a re-mix starts it again.
	bool Soloud::pauseStarvedVoice_internal(AudioSourceInstance *aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		// One that fades out to be stopped is ending: paused, it would leave
		// the mix and be stopped at once. It plays silence to its end.
		if ((aVoice->mFlags & AudioSourceInstance::PAUSED) ||
			aVoice->mDeclickAction == AudioSourceInstance::DECLICK_STARVED ||
			aVoice->mDeclickAction == AudioSourceInstance::DECLICK_STOP)
			return false;
		// A pause scheduled for later would only add a second one while the
		// voice waits. Who resumes it with the data sets it again
		// (Player::applyPauseState()).
		aVoice->mPauseScheduler.mActive = 0;

		time held = 0;
		bool filtered = aVoice->hasFilters(held);
		// ###### flutter_soloud local patch (time stretch) ######
		// The time stretch, before the filters, still gives what it holds,
		// in frames of the voice's rate as the filters' are. It reads the
		// source in the middle of a block, after the frames it has given to
		// the block from what it held, and so does the mixer after the
		// frames the stretch gave once switched off: those play after the
		// start of the block as well.
		TimeStretch *stretch = aVoice->mTimeStretch;
		if (stretch != NULL)
		{
			time ahead = aVoice->mPreservePitch ? (time)stretch->givenInRead()
				: (time)aVoice->mStretchDrained;
			if (!stretch->isEmpty())
				ahead += (time)stretch->heldOutputFrames(
					aVoice->mPreservePitch ? aVoice->mSetRelativePlaySpeed : 1.0);
			if (ahead > 0)
			{
				held += ahead;
				filtered = true;
			}
		}
		unsigned int slot = 0;
		while (slot < mHighestVoice && mVoice[slot] != aVoice)
			slot++;
		if (filtered && slot < mHighestVoice && aVoice->mDeclickGain > 0 && isVoiceHeard_internal(slot))
		{
			// A fade out under way (a pause of the user, the first half of a
			// seek) ends when it would have.
			if (aVoice->mDeclickTarget != 0 || aVoice->mDeclickSamplesLeft == 0)
			{
				// Counted from the first sample of the pass being mixed, and
				// the source may be read at any point of it.
				time pass = floor(mStreamTime * (time)mSamplerate + 0.5) - (time)mMixBlockFrame;
				if (!(pass >= SAMPLE_GRANULARITY))
					pass = SAMPLE_GRANULARITY;
				time delay = pass;
				if (aVoice->mSamplerate > 0)
					delay += ceil(held * (time)mSamplerate / (time)aVoice->mSamplerate);
				if (!(delay < 4294967295.0))
					delay = 4294967295.0;
				const time ramp = declickSamples_internal(slot, 0.0f, AudioSourceInstance::GAP_FADE_TIME);
				aVoice->mDeclickTarget = 0.0f;
				aVoice->mDeclickSamplesLeft = ramp >= 1 ? (unsigned int)ramp : 1;
				aVoice->mDeclickDelaySamples = (unsigned int)delay;
			}
			aVoice->mDeclickAction = AudioSourceInstance::DECLICK_STARVED;
		}
		else
		{
			aVoice->mFlags |= AudioSourceInstance::PAUSED;
			mActiveVoiceDirty = true;
			mVoiceInactiveCallbackPending = true;
		}
		// getPause() reads the voice as it was when the audio mutex was last
		// released, before this block: publish the pause now, before the
		// source tells anyone about it.
		publishVoiceStateOf_internal(aVoice);
		return true;
	}

	// ###### flutter_soloud local patch (filter tail) ######
	// Stopped at once, a voice would lose what its filters still hold, the last
	// 120 ms of it with a pitch shift, and be cut there with a click. As a
	// starved voice, it plays on for as long as its filters are late, and then
	// fades whatever rings (an echo, a reverb). Its position stays at the end.
	void Soloud::endVoice_internal(unsigned int aVoice, bool aPlayed)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		time held = 0;
		if (!voice->hasFilters(held) || !(voice->mDeclickGain > 0))
		{
			if (aPlayed)
				stopVoice_internal(aVoice);
			return;
		}
		if (voice->mBaseSamplerate > 0)
		{
			const time end = (time)voice->mSourceSamplePosition / (time)voice->mBaseSamplerate;
			// ###### flutter_soloud local patch (reverse) ######
			// Backwards, the position comes down to it.
			if (voice->mReverse ? voice->mStreamPosition < end : voice->mStreamPosition > end)
				voice->mStreamPosition = end;
		}
		// The last block given to the filters may not have been output yet.
		if (!aPlayed)
			return;
		if (held > 0 && (time)voice->mSilentFrames < held + SAMPLE_GRANULARITY)
			return;
		// The mixer stops the voice at the end of the ramp. A longer fade to
		// a stop has nothing left to fade.
		const time ramp = declickSamples_internal(aVoice, 0.0f, AudioSourceInstance::GAP_FADE_TIME);
		if (voice->mDeclickAction != AudioSourceInstance::DECLICK_STOP ||
			(time)voice->mDeclickDelaySamples + (time)voice->mDeclickSamplesLeft > ramp)
		{
			voice->mDeclickTarget = 0.0f;
			voice->mDeclickSamplesLeft = ramp >= 1 ? (unsigned int)ramp : 1;
			voice->mDeclickDelaySamples = 0;
			voice->mDeclickAction = AudioSourceInstance::DECLICK_STOP;
		}
	}

	// ###### flutter_soloud local patch (declick) ######
	// Pause: a voice that is being heard fades to silence and the mixer
	// pauses it when the fade is over (DECLICK_PAUSE); getPause() is true
	// from now on. A voice that is not heard is paused at once, as
	// setPause() does. A pause that is already fading keeps the nearest end.
	//
	// Resume: a paused voice starts from silence and fades in when it is
	// mixed again, and a voice still fading to its pause turns back from
	// where it is. Any other voice plays on: it is not paused.
	//
	// Both take back a pause scheduled for later, as setPause() does.
	//
	// A voice that is fading out to be stopped is left to end.
	void Soloud::setPauseWithFade(handle aVoiceHandle, bool aPause, time aFadeTime)
	{
		if (!(aFadeTime > 0))
		{
			setPause(aVoiceHandle, aPause);
			return;
		}
		FOR_ALL_VOICES_PRE
			AudioSourceInstance *voice = mVoice[ch];
			const bool paused = (voice->mFlags & AudioSourceInstance::PAUSED) != 0;
			const bool ending = voice->mDeclickAction == AudioSourceInstance::DECLICK_STOP;
			// Now, not when a fade ends and pauses the voice: a resume can
			// come before.
			if (!ending && voice->mPauseScheduler.mActive != 0)
			{
				voice->mPauseScheduler.mActive = 0;
				voiceStateChanged_internal(ch);
			}
			if (ending)
			{
				// Left alone.
			}
			else if (aPause && !paused)
			{
				const time samples = isVoiceHeard_internal(ch) ? declickSamples_internal(ch, 0.0f, aFadeTime) : 0;
				if (!(samples >= 1))
				{
					// As setPause().
					if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_PAUSE, 1.0f, 0, playheadTimeLocked_internal()))
					{
						setVoicePause_internal(ch, 1);
						journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_PAUSE, 1.0f, mStreamTime, 0);
					}
				}
				else if (!voice->goesToPause() ||
					(time)voice->mDeclickDelaySamples + (time)voice->mDeclickSamplesLeft > samples)
				{
					// A starved voice keeps its position there.
					declickRamp_internal(ch, 0.0f, samples, voice->goesToPause() ?
						voice->mDeclickAction : AudioSourceInstance::DECLICK_PAUSE);
				}
			}
			else if (!aPause && paused)
			{
				setVoicePause_internal(ch, 0);
				voice->mDeclickGain = 0.0f;
				declickRamp_internal(ch, 1.0f, declickSamples_internal(ch, 1.0f, aFadeTime), AudioSourceInstance::DECLICK_NONE);
			}
			else if (!aPause && voice->goesToPause())
			{
				declickRamp_internal(ch, 1.0f, declickSamples_internal(ch, 1.0f, aFadeTime), AudioSourceInstance::DECLICK_NONE);
			}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (declick) ######
	// The first half of a seek with a fade: the voices that are being heard
	// fade to silence and play on there (DECLICK_HOLD), so the seek that
	// follows cuts nothing that is heard. fadeIn() is the second half.
	//
	// A voice that is not heard is left alone, and so is one that is fading
	// out to be stopped. One fading to a pause keeps the nearest end: the
	// seek waits for its pause (see getFadeOutTimeLeft()).
	void Soloud::fadeOutAndHold(handle aVoiceHandle, time aFadeTime)
	{
		if (!(aFadeTime > 0))
			return;
		FOR_ALL_VOICES_PRE
			AudioSourceInstance *voice = mVoice[ch];
			if (voice->mDeclickAction != AudioSourceInstance::DECLICK_STOP && isVoiceHeard_internal(ch))
			{
				const time samples = declickSamples_internal(ch, 0.0f, aFadeTime);
				const time left = (time)voice->mDeclickDelaySamples + (time)voice->mDeclickSamplesLeft;
				if (voice->goesToPause())
				{
					if (samples >= 1 && left > samples)
						declickRamp_internal(ch, 0.0f, samples, voice->mDeclickAction);
				}
				else if (!(samples >= 1))
				{
					// Silent already, held by an earlier seek: it waits
					// again from now.
					if (voice->mDeclickGain == 0.0f)
						declickHold_internal(ch);
				}
				else if (voice->mDeclickAction != AudioSourceInstance::DECLICK_HOLD || left > samples)
				{
					declickRamp_internal(ch, 0.0f, samples, AudioSourceInstance::DECLICK_HOLD);
				}
			}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (declick) ######
	// The ramps advance in the mixer, so this is time of mixed audio: the
	// caller waits for it and asks again.
	time Soloud::getFadeOutTimeLeft(handle aVoiceHandle)
	{
		time left = 0;
		// ###### flutter_soloud local patch (published voice state) ######
		// What the loop below finds, from the states published when the
		// audio mutex was last released (see PublishedVoiceState): the voice
		// of a voice handle, or every voice of a group.
#if SOLOUD_PUBLISHED_VOICE_STATE
		PublishedVoiceValues v;
		if ((aVoiceHandle & 0xfffff000) != 0xfffff000)
		{
			if (readPublishedSlot_internal(aVoiceHandle, v))
				left = v.mFadeOutTimeLeft;
			return left;
		}
		lockVoiceGroups_internal();
		handle single[2] = { aVoiceHandle, 0 };
		const handle *h = voiceGroupHandleToArray_internal(aVoiceHandle);
		if (h == NULL)
			h = single;
		for (; *h; h++)
		{
			// Each one as getVoiceFromHandle_internal() resolves it.
			handle voice = *h;
			const handle *group = voiceGroupHandleToArray_internal(voice);
			if (group != NULL)
				voice = *group;
			if (readPublishedSlot_internal(voice, v) && v.mFadeOutTimeLeft > left)
				left = v.mFadeOutTimeLeft;
		}
		unlockVoiceGroups_internal();
		return left;
#else
		FOR_ALL_VOICES_PRE
			const AudioSourceInstance *voice = mVoice[ch];
			const time samples = voice->fadeOutSamplesLeft();
			if (mSamplerate > 0 && samples / (time)mSamplerate > left)
				left = samples / (time)mSamplerate;
		FOR_ALL_VOICES_POST
		return left;
#endif
	}

	// ###### flutter_soloud local patch (declick) ######
	// The second half of a seek with a fade. A voice that plays goes back
	// to full gain from where its gain is. A paused one (by the user, or to
	// buffer after the seek) is set to start from silence: the ramp waits
	// for the voice to be mixed again, so the resume does not click either.
	// A voice fading out to be stopped or paused is left to it, unless a
	// pause without a fade has cut its fade: it is paused already.
	void Soloud::fadeIn(handle aVoiceHandle, time aFadeTime)
	{
		FOR_ALL_VOICES_PRE
			AudioSourceInstance *voice = mVoice[ch];
			const bool paused = (voice->mFlags & AudioSourceInstance::PAUSED) != 0;
			if (voice->mDeclickAction == AudioSourceInstance::DECLICK_STOP ||
				(voice->goesToPause() && !paused))
			{
				// Ending, or pausing: resuming takes care of the gain.
			}
			else if (paused)
			{
				if (aFadeTime > 0)
				{
					voice->mDeclickGain = 0.0f;
					declickRamp_internal(ch, 1.0f, declickSamples_internal(ch, 1.0f, aFadeTime), AudioSourceInstance::DECLICK_NONE);
				}
			}
			else if (voice->mDeclickGain != 1.0f || voice->mDeclickSamplesLeft != 0 ||
				voice->mDeclickAction != AudioSourceInstance::DECLICK_NONE)
			{
				declickRamp_internal(ch, 1.0f, declickSamples_internal(ch, 1.0f, aFadeTime), AudioSourceInstance::DECLICK_NONE);
			}
		FOR_ALL_VOICES_POST
	}

	// ###### flutter_soloud local patch (fade in) ######
	void Soloud::armFadeIn_internal(unsigned int aVoice, time aFadeTime)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		if (!(aFadeTime > 0) || aVoice >= VOICE_COUNT || mVoice[aVoice] == NULL)
			return;
		time samples = floor(aFadeTime * (time)mSamplerate + 0.5);
		if (!(samples >= 1))
			return;
		if (samples > 4294967295.0)
			samples = 4294967295.0;
		AudioSourceInstance *voice = mVoice[aVoice];
		voice->mDeclickGain = 0.0f;
		voice->mDeclickTarget = 1.0f;
		voice->mDeclickSamplesLeft = (unsigned int)samples;
		voice->mDeclickDelaySamples = 0;
		voice->mDeclickAction = AudioSourceInstance::DECLICK_NONE;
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

	result Soloud::fadeRelativePlaySpeed(handle aVoiceHandle, float aTo, time aTime)
	{
		if (aTime <= 0)
			return setRelativePlaySpeed(aVoiceHandle, aTo);
		// ###### flutter_soloud local patch (reverse) ######
		result retVal = SO_NO_ERROR;
		FOR_ALL_VOICES_PRE
		float to = aTo;
		const result checked = checkSpeed_internal(ch, to, lastSetSpeed_internal(ch) < 0);
		if (checked != SO_NO_ERROR)
		{
			retVal = checked;
		}
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// As in fadeVolume().
		else if (!retroactiveParam_internal(ch, RetroJournalEntry::PARAM_SPEED, to, aTime, playheadTimeLocked_internal()))
		{
			const float from = mVoice[ch]->signedPlaySpeed();
			if (to == from)
			{
				mVoice[ch]->mRelativePlaySpeedFader.mActive = 0;
				if (setVoiceRelativePlaySpeed_internal(ch, to) == SO_NO_ERROR)
					journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_SPEED, to, mStreamTime, 0);
			}
			else
			{
				mVoice[ch]->mRelativePlaySpeedFader.set(from, to, aTime, mVoice[ch]->mStreamTime);
				journalParam_internal(ch, mVoice[ch]->mPlayIndex, RetroJournalEntry::PARAM_SPEED, to, mStreamTime, aTime);
			}
		}
		FOR_ALL_VOICES_POST
		return retVal;
	}

	void Soloud::fadeGlobalVolume(float aTo, time aTime)
	{
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// ###### flutter_soloud local patch (published voice state) ######
		// The fade starts from the volume the mixer has reached, read under
		// the audio mutex: the mixer writes it while another fade runs.
		lockAudioMutex_internal();
		const float from = mGlobalVolume;
		if (aTime <= 0 || aTo == from)
		{
			// As setGlobalVolume().
			mGlobalVolumeFader.mActive = 0;
			// ###### flutter_soloud local patch (worklet global volume) ######
			storeGlobalVolume_internal(aTo);
		}
		else
		{
			mGlobalVolumeFader.set(from, aTo, aTime, mStreamTime);
		}
		// ###### flutter_soloud local patch (global volume rollback) ######
		globalVolumeChanged_internal();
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

	result Soloud::oscillateRelativePlaySpeed(handle aVoiceHandle, float aFrom, float aTo, time aTime)
	{
		// ###### flutter_soloud local patch (reverse) ######
		// An end at 0 is the slowest speed in the direction of the other.
		const float slowest = aFrom < 0 || aTo < 0
			? -AudioSourceInstance::MIN_PLAY_SPEED : AudioSourceInstance::MIN_PLAY_SPEED;
		if (aFrom == 0 && aTo != 0)
			aFrom = slowest;
		else if (aTo == 0 && aFrom != 0)
			aTo = slowest;
		if (aTime <= 0 || aTo == aFrom)
			return setRelativePlaySpeed(aVoiceHandle, aTo);

		result retVal = SO_NO_ERROR;
		FOR_ALL_VOICES_PRE
		float from = aFrom;
		float to = aTo;
		result checked = checkSpeed_internal(ch, from, false);
		if (checked == SO_NO_ERROR)
			checked = checkSpeed_internal(ch, to, false);
		if (checked != SO_NO_ERROR)
		{
			retVal = checked;
		}
		else
		{
			mVoice[ch]->mRelativePlaySpeedFader.setLFO(from, to, aTime, mVoice[ch]->mStreamTime);
			// ###### flutter_soloud local patch (retroactive re-mix) ######
			voiceStateChanged_internal(ch);
		}
		FOR_ALL_VOICES_POST
		return retVal;
	}

	void Soloud::oscillateGlobalVolume(float aFrom, float aTo, time aTime)
	{
		if (aTime <= 0 || aTo == aFrom)
		{
			setGlobalVolume(aTo);
			return;
		}
		lockAudioMutex_internal();
		mGlobalVolumeFader.setLFO(aFrom, aTo, aTime, mStreamTime);
		// ###### flutter_soloud local patch (global volume rollback) ######
		globalVolumeChanged_internal();
		unlockAudioMutex_internal();
	}
}
