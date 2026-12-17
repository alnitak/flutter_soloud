/*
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

#include <string.h>
#include "soloud.h"
// ###### flutter_soloud local patch (time stretch) ######
#include "soloud_timestretch.h"

namespace SoLoud
{
	static uint64_t sourceFrameAt(time aPosition, float aSamplerate, bool aRoundUp)
	{
		if (aPosition <= 0 || aSamplerate <= 0)
			return 0;
		double frame = aPosition * aSamplerate;
		return (uint64_t)(aRoundUp ? ceil(frame - 1e-6) : floor(frame + 1e-6));
	}

	// ###### flutter_soloud local patch (loop fade) ######
	// Scales the [aFrames] frames of [aVoice] in [aBuffer], the first at
	// source frame [aFirstFrame], down to silence towards the end of the loop
	// region and up from silence after it wrapped to its start, linearly over
	// the voice's loop fade time, so that the wrap joins two quiet points
	// instead of jumping between two arbitrary ones, which clicks. Each fade
	// takes at most a quarter of the region.
	//
	// [aFades] tells whether the voice loops a region with a fade time, from
	// [aLoopStart] to [aLoopEnd]: a fade out begins only then. One that began
	// runs to its end with the values it began with, whatever changed since
	// (looping turned off, another region or fade time), and a fade in of the
	// same length follows it: at the loop point when the voice wrapped (set
	// by the caller), or right after the fade out when it played on.
	static void applyLoopFade(AudioSourceInstance *aVoice, float *aBuffer,
		unsigned int aFrames, unsigned int aBufferSize, uint64_t aFirstFrame,
		bool aFades, uint64_t aLoopStart, uint64_t aLoopEnd)
	{
		const uint64_t blockEnd = aFirstFrame + aFrames;
		// A seek to before a fade leaves it.
		if (aVoice->mLoopFadeOutFrames > 0 &&
			aFirstFrame + aVoice->mLoopFadeOutFrames < aVoice->mLoopFadeOutEnd)
			aVoice->mLoopFadeOutFrames = 0;
		if (aVoice->mLoopFadeInFrames > 0 && aFirstFrame < aVoice->mLoopFadeInStart)
			aVoice->mLoopFadeInFrames = 0;

		if (aFades && aVoice->mLoopFadeOutFrames == 0 && aFirstFrame < aLoopEnd)
		{
			uint64_t fadeFrames =
				(uint64_t)(aVoice->mLoopFadeTime * aVoice->mBaseSamplerate + 0.5);
			const uint64_t quarter = (aLoopEnd - aLoopStart) / 4;
			if (fadeFrames > quarter)
				fadeFrames = quarter;
			// The fade out begins when these frames reach it.
			if (fadeFrames > 0 && blockEnd + fadeFrames > aLoopEnd)
			{
				aVoice->mLoopFadeOutEnd = aLoopEnd;
				aVoice->mLoopFadeOutFrames = fadeFrames;
			}
		}
		if (aVoice->mLoopFadeOutFrames == 0 && aVoice->mLoopFadeInFrames == 0)
			return;

		for (unsigned int i = 0; i < aFrames; i++)
		{
			const uint64_t frame = aFirstFrame + i;
			float gain = 1;
			if (aVoice->mLoopFadeOutFrames > 0)
			{
				const uint64_t end = aVoice->mLoopFadeOutEnd;
				const uint64_t frames = aVoice->mLoopFadeOutFrames;
				if (frame >= end)
				{
					// The voice played on past the fade out instead of
					// wrapping: it fades back in from there.
					aVoice->mLoopFadeInStart = end;
					aVoice->mLoopFadeInFrames = frames;
					aVoice->mLoopFadeOutFrames = 0;
				}
				else if (end - frame <= frames)
				{
					gain *= (float)(end - frame) / (float)(frames + 1);
				}
			}
			if (aVoice->mLoopFadeInFrames > 0 &&
				frame >= aVoice->mLoopFadeInStart &&
				frame - aVoice->mLoopFadeInStart < aVoice->mLoopFadeInFrames)
			{
				gain *= (float)(frame - aVoice->mLoopFadeInStart + 1) /
					(float)(aVoice->mLoopFadeInFrames + 1);
			}
			if (gain == 1)
				continue;
			for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
				aBuffer[ch * aBufferSize + i] *= gain;
		}
		// The fade in is over once playback is past it.
		if (aVoice->mLoopFadeInFrames > 0 &&
			blockEnd >= aVoice->mLoopFadeInStart + aVoice->mLoopFadeInFrames)
			aVoice->mLoopFadeInFrames = 0;
	}

	// ###### flutter_soloud local patch (gap fade) ######
	// [aBuffer] holds the [aRead] frames that [aVoice], which fades its gaps
	// (AudioSourceInstance::mFadesGaps), gave of the [aAsked] it was asked.
	//
	// When it gave less and has not ended, silence follows these frames in
	// the output: the last of them fade to it, and the fade in of the first
	// frames after the gap is set. A fade in that an earlier gap set goes on
	// over the frames of this read first; another gap before its end makes
	// it start again from silence, so data that arrives a little at a time
	// goes up and down without a step.
	//
	// A source that gives silence and counts it as read says so with
	// mGapSilence: what follows fades in as well.
	static void applyGapFade(AudioSourceInstance *aVoice, float *aBuffer,
		unsigned int aRead, unsigned int aAsked, unsigned int aBufferSize)
	{
		// Silence that the source counted as read is no audio: a gap as
		// long as the read.
		if (aVoice->mGapSilence)
		{
			aVoice->mGapSilence = false;
			aRead = 0;
			if (aAsked == 0)
				aAsked = 1;
		}
		if (aVoice->mGapFadeInLeft > 0 && aRead > 0)
		{
			const unsigned int total = aVoice->mGapFadeInFrames;
			const unsigned int done = total - aVoice->mGapFadeInLeft;
			const unsigned int count =
				aRead < aVoice->mGapFadeInLeft ? aRead : aVoice->mGapFadeInLeft;
			for (unsigned int i = 0; i < count; i++)
			{
				const float gain = (float)(done + i + 1) / (float)(total + 1);
				for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
					aBuffer[ch * aBufferSize + i] *= gain;
			}
			aVoice->mGapFadeInLeft -= count;
		}

		if (aRead < aAsked && !aVoice->hasEnded() &&
			(aRead > 0 || aVoice->mGapHadAudio))
		{
			unsigned int frames = (unsigned int)(
				AudioSourceInstance::GAP_FADE_TIME * aVoice->mBaseSamplerate + 0.5);
			if (frames < 1)
				frames = 1;
			const unsigned int count = aRead < frames ? aRead : frames;
			const unsigned int first = aRead - count;
			for (unsigned int i = 0; i < count; i++)
			{
				const float gain = (float)(count - i) / (float)(count + 1);
				for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
					aBuffer[ch * aBufferSize + first + i] *= gain;
			}
			aVoice->mGapFadeInFrames = frames;
			aVoice->mGapFadeInLeft = frames;
		}
		if (aRead > 0)
			aVoice->mGapHadAudio = true;
	}

	unsigned int Soloud::readSourceSamples_internal(AudioSourceInstance *aVoice,
		float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize)
	{
		// ###### flutter_soloud local patch (starved voice) ######
		// A voice that plays what its filters hold on the way to its pause
		// does not read, as once it is paused: data that arrives meanwhile
		// waits for the voice to be resumed.
		if (aVoice->mDeclickAction == AudioSourceInstance::DECLICK_STARVED)
			return 0;

		unsigned int readCount = 0;
		bool restartedWithoutProgress = false;

		while (readCount < aSamplesToRead)
		{
			const bool looping =
				(aVoice->mFlags & AudioSourceInstance::LOOPING) != 0;
			const uint64_t loopStartFrame = (aVoice->mLoopStartFrame >= 0)
				? (uint64_t)aVoice->mLoopStartFrame
				: sourceFrameAt(aVoice->mLoopPoint, aVoice->mBaseSamplerate, false);
			const uint64_t loopEndFrame = (aVoice->mLoopEndFrame >= 0)
				? (uint64_t)aVoice->mLoopEndFrame
				: sourceFrameAt(aVoice->mLoopEndPoint, aVoice->mBaseSamplerate, true);
			const bool boundedLoop = looping &&
				(aVoice->mLoopEndFrame >= 0 ? aVoice->mLoopEndFrame > 0 : aVoice->mLoopEndPoint > 0) &&
				loopEndFrame > loopStartFrame;

			if (boundedLoop && aVoice->mSourceSamplePosition >= loopEndFrame)
			{
				const double seekTime = (aVoice->mLoopStartFrame >= 0 && aVoice->mBaseSamplerate > 0)
					? ((double)aVoice->mLoopStartFrame / aVoice->mBaseSamplerate)
					: aVoice->mLoopPoint;
				if (aVoice->seek(seekTime, mScratch.mData,
					mScratchSize) != SO_NO_ERROR)
				{
					break;
				}
				aVoice->mSourceSamplePosition = loopStartFrame;
				if (aVoice->mSourceSamplePosition >= loopEndFrame)
				{
					break;
				}
				aVoice->mLoopCount++;
				// ###### flutter_soloud local patch (loop fade) ######
				// The fade out that ran up to this wrap goes on as a fade in
				// from the loop point.
				aVoice->mLoopFadeInStart = loopStartFrame;
				aVoice->mLoopFadeInFrames = aVoice->mLoopFadeOutFrames;
				aVoice->mLoopFadeOutFrames = 0;
				restartedWithoutProgress = true;
				continue;
			}

			if (aVoice->hasEnded() && !looping)
				break;

			unsigned int requested = aSamplesToRead - readCount;
			if (boundedLoop)
			{
				const uint64_t framesToEnd =
					loopEndFrame - aVoice->mSourceSamplePosition;
				if (framesToEnd < requested)
					requested = (unsigned int)framesToEnd;
			}

			unsigned int decoded = aVoice->getAudio(
				aBuffer + readCount, requested, aBufferSize);
			if (decoded > requested)
				decoded = requested;
			// ###### flutter_soloud local patch (loop fade) ######
			// A fade that began is finished also when the voice no longer
			// loops a region with a fade time.
			const bool loopFades = boundedLoop && aVoice->mLoopFadeTime > 0;
			if (decoded > 0 && (loopFades || aVoice->mLoopFadeOutFrames > 0 ||
				aVoice->mLoopFadeInFrames > 0))
			{
				applyLoopFade(aVoice, aBuffer + readCount, decoded, aBufferSize,
					aVoice->mSourceSamplePosition, loopFades, loopStartFrame,
					loopEndFrame);
			}
			aVoice->mSourceSamplePosition += decoded;
			readCount += decoded;

			if (decoded == requested)
			{
				restartedWithoutProgress = false;
				continue;
			}

			if (!looping || (decoded == 0 && restartedWithoutProgress))
				break;

			// ###### flutter_soloud local patch (looping streams wait) ######
			// The data ran out before the end of the source: wrapping here
			// would lose the place, or the seek the data is awaited for.
			if (aVoice->mWaitsForData && !aVoice->hasEnded())
				break;

			const double seekTime = (aVoice->mLoopStartFrame >= 0 && aVoice->mBaseSamplerate > 0)
				? ((double)aVoice->mLoopStartFrame / aVoice->mBaseSamplerate)
				: aVoice->mLoopPoint;
			if (aVoice->seek(seekTime, mScratch.mData,
				mScratchSize) != SO_NO_ERROR)
			{
				break;
			}
			aVoice->mSourceSamplePosition = loopStartFrame;
			aVoice->mLoopCount++;
			// ###### flutter_soloud local patch (loop fade) ######
			// A wrap at the source's end is not one of the region: no fade
			// in after it.
			aVoice->mLoopFadeOutFrames = 0;
			aVoice->mLoopFadeInFrames = 0;
			restartedWithoutProgress = decoded == 0;
		}

		// ###### flutter_soloud local patch (gap fade) ######
		if (aVoice->mFadesGaps)
			applyGapFade(aVoice, aBuffer, readCount, aSamplesToRead, aBufferSize);

		return readCount;
	}

	// ###### flutter_soloud local patch (time stretch) ######
	namespace
	{
		struct StretchSource
		{
			Soloud *mSoloud;
			AudioSourceInstance *mVoice;
		};

		// TimeStretch::ReadFunction: the source of the voice, with its loops
		// and fades, as the mixer reads it without a time stretch.
		unsigned int readStretchSource(void *aUserData, float *aBuffer,
			unsigned int aFrames, unsigned int aStride, unsigned int *aChannels,
			float *aSamplerate)
		{
			StretchSource *source = static_cast<StretchSource *>(aUserData);
			AudioSourceInstance *voice = source->mVoice;
			unsigned int read = 0;
			if (!voice->hasEnded() || (voice->mFlags & AudioSourceInstance::LOOPING))
				read = source->mSoloud->readSourceSamples_internal(voice, aBuffer,
					aFrames, aStride);
			// The source may have found its format in the read.
			*aChannels = voice->mChannels;
			*aSamplerate = voice->mBaseSamplerate;
			return read;
		}

		// The position, which the mixer moves on by the speed, follows what
		// is heard (see TimeStretch::takePositionShift()): by what the
		// stretch moves it for the block just read, which the mixer adds as
		// the resampler plays the block (AudioSourceInstance::mHeardShift).
		// Not while the voice is starved: the mixer holds it then, at the
		// end of the audio of the source. Nor when the source has set the
		// position as it read the block (a buffer stream, a seek at a loop's
		// wrap): it says where it is then, and the mixer has already moved
		// the position on for this pass before the read. Nor after that in
		// the same pass: nothing moves the position between two reads of a
		// pass, so a source that sets it again to the same value leaves no
		// trace (AudioSourceInstance::mPositionSet).
		void followHeard(AudioSourceInstance *aVoice, TimeStretch *aStretch,
			time aPositionBefore)
		{
			const double shift = aStretch->takePositionShift();
			if (aVoice->mStreamPosition != aPositionBefore || aVoice->mPositionSet)
			{
				aVoice->mPositionSet = true;
				aVoice->mHeardShift = 0;
				aVoice->mHeardCarry = 0;
			}
			else if (aVoice->mDeclickAction != AudioSourceInstance::DECLICK_STARVED)
				aVoice->mHeardShift += shift;
		}
	}

	bool Soloud::voiceHasSamples_internal(unsigned int aVoice) const
	{
		AudioSourceInstance *voice = mVoice[aVoice];
		return !voice->hasEnded() ||
			(voice->mFlags & AudioSourceInstance::LOOPING) ||
			(voice->mTimeStretch != NULL && !voice->mTimeStretch->isEmpty());
	}

	unsigned int Soloud::readVoiceSamples_internal(unsigned int aVoice,
		float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize)
	{
		AudioSourceInstance *voice = mVoice[aVoice];
		TimeStretch *stretch = voice->mTimeStretch;
		const bool sourceLeft = !voice->hasEnded() ||
			(voice->mFlags & AudioSourceInstance::LOOPING);
		if (stretch == NULL)
		{
			return sourceLeft
				? readSourceSamples_internal(voice, aBuffer, aSamplesToRead, aBufferSize)
				: 0;
		}
		const time position = voice->mStreamPosition;
		if (!voice->mPreservePitch && stretch->isEmpty())
		{
			// Switched off while it held nothing: what it moves the position
			// by is still to be added.
			const unsigned int read = sourceLeft
				? readSourceSamples_internal(voice, aBuffer, aSamplesToRead, aBufferSize)
				: 0;
			followHeard(voice, stretch, position);
			return read;
		}

		StretchSource source = { this, voice };
		if (voice->mPreservePitch)
		{
			const unsigned int read = stretch->read(aBuffer, aSamplesToRead,
				aBufferSize, voice->mSetRelativePlaySpeed, readStretchSource,
				&source);
			followHeard(voice, stretch, position);
			// The source may have given its format, or a new one, which the
			// stretch may not support: the resampler then applies the speed.
			const bool stretches = stretch->isConfigured();
			if (stretches || read > 0)
				voice->mStretchFormatPending = false;
			if (stretches != voice->mStretches)
			{
				voice->mStretches = stretches;
				updateVoiceRelativePlaySpeed_internal(aVoice);
			}
			return read;
		}

		// Switched off: what the stretch holds comes out as it is, and then
		// the source, read directly. Read through the stretch, a remainder
		// of a block would stay in it for good.
		const unsigned int drained = stretch->drain(aBuffer, aSamplesToRead, aBufferSize);
		if (drained == aSamplesToRead || !sourceLeft)
		{
			followHeard(voice, stretch, position);
			return drained;
		}
		const unsigned int channels = voice->mChannels;
		voice->mStretchDrained = drained;
		const unsigned int read = readSourceSamples_internal(voice,
			aBuffer + drained, aSamplesToRead - drained, aBufferSize);
		voice->mStretchDrained = 0;
		followHeard(voice, stretch, position);
		// A source that has found more channels in the read: the drained
		// frames have none of them.
		for (unsigned int c = channels; c < voice->mChannels && c < MAX_CHANNELS; c++)
			memset(aBuffer + (size_t)c * aBufferSize, 0, sizeof(float) * drained);
		return drained + read;
	}
}
