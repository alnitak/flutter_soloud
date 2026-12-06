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

#include "soloud.h"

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
	// takes at most a quarter of the region. Only the frames that follow a
	// wrap at the loop end fade in (mLoopFadeIn).
	static void applyLoopFade(AudioSourceInstance *aVoice, float *aBuffer,
		unsigned int aFrames, unsigned int aBufferSize, uint64_t aFirstFrame,
		uint64_t aLoopStart, uint64_t aLoopEnd)
	{
		uint64_t fadeFrames =
			(uint64_t)(aVoice->mLoopFadeTime * aVoice->mBaseSamplerate + 0.5);
		const uint64_t quarter = (aLoopEnd - aLoopStart) / 4;
		if (fadeFrames > quarter)
			fadeFrames = quarter;
		// Only after a wrap at the loop end, not when playback reaches the
		// loop point from before it, with or without a seek.
		const bool fadesIn = aVoice->mLoopFadeIn && fadeFrames > 0 &&
			aFirstFrame >= aLoopStart;
		// The fade in is over once playback is past it.
		if (!fadesIn || aFirstFrame + aFrames >= aLoopStart + fadeFrames)
			aVoice->mLoopFadeIn = false;
		if (fadeFrames == 0)
			return;
		const float steps = (float)(fadeFrames + 1);
		for (unsigned int i = 0; i < aFrames; i++)
		{
			const uint64_t frame = aFirstFrame + i;
			float gain = 1;
			if (frame < aLoopEnd && aLoopEnd - frame <= fadeFrames)
				gain *= (float)(aLoopEnd - frame) / steps;
			if (fadesIn && frame >= aLoopStart && frame - aLoopStart < fadeFrames)
				gain *= (float)(frame - aLoopStart + 1) / steps;
			if (gain == 1)
				continue;
			for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
				aBuffer[ch * aBufferSize + i] *= gain;
		}
	}

	unsigned int Soloud::readSourceSamples_internal(AudioSourceInstance *aVoice,
		float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize)
	{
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
				aVoice->mLoopFadeIn = true;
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
			if (decoded > 0)
			{
				if (boundedLoop && aVoice->mLoopFadeTime > 0)
				{
					applyLoopFade(aVoice, aBuffer + readCount, decoded, aBufferSize,
						aVoice->mSourceSamplePosition, loopStartFrame, loopEndFrame);
				}
				else
				{
					// Frames read without a fade: none is pending.
					aVoice->mLoopFadeIn = false;
				}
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
			// A wrap at the source's end had no fade out: no fade in either.
			aVoice->mLoopFadeIn = false;
			restartedWithoutProgress = decoded == 0;
		}

		return readCount;
	}
}
