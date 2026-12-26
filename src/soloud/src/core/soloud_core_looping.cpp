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
// ###### flutter_soloud local patch (scratch) ######
#include "soloud_disc.h"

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
	// The frames that each loop fade of [aVoice] takes in the region from
	// [aLoopStart] to [aLoopEnd]: its loop fade time, but at most a quarter of
	// the region.
	static uint64_t loopFadeFrames(const AudioSourceInstance *aVoice,
		uint64_t aLoopStart, uint64_t aLoopEnd)
	{
		const uint64_t frames =
			(uint64_t)(aVoice->mLoopFadeTime * aVoice->mBaseSamplerate + 0.5);
		const uint64_t quarter = (aLoopEnd - aLoopStart) / 4;
		return frames < quarter ? frames : quarter;
	}

	// Scales the [aFrames] frames of [aVoice] in [aBuffer], the first at
	// source frame [aFirstFrame], down to silence towards the end of the loop
	// region and up from silence after it wrapped to its start, linearly over
	// the voice's loop fade time, so that the wrap joins two quiet points
	// instead of jumping between two arbitrary ones, which clicks.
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
			const uint64_t fadeFrames = loopFadeFrames(aVoice, aLoopStart, aLoopEnd);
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

	// ###### flutter_soloud local patch (position in a loop) ######
	result Soloud::wrapSource_internal(AudioSourceInstance *aVoice, time aTo, uint64_t aToFrame)
	{
		const time heard = aVoice->mStreamPosition;
		const uint64_t from = aVoice->mSourceSamplePosition;
		const result moved = aVoice->seek(aTo, mScratch.mData, mScratchSize);
		if (moved != SO_NO_ERROR)
			return moved;
		aVoice->mSourceSamplePosition = aToFrame;
		// The streams whose data can run out set the position themselves, to
		// the place they are read at, but backwards.
		if ((aVoice->mFadesGaps && !aVoice->mReverse) || !(aVoice->mBaseSamplerate > 0))
			return moved;
		aVoice->mStreamPosition = heard;
		// The region has changed since the last wrap: those before are done
		// with, a few milliseconds early.
		if (aVoice->mWraps > 0 && (aVoice->mWrapFrom != from || aVoice->mWrapTo != aToFrame))
		{
			aVoice->mStreamPosition += (double)aVoice->mWraps *
				((double)aVoice->mWrapTo - (double)aVoice->mWrapFrom) / aVoice->mBaseSamplerate;
			aVoice->mWraps = 0;
		}
		aVoice->mWrapFrom = from;
		aVoice->mWrapTo = aToFrame;
		aVoice->mWraps++;
		return moved;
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

		// ###### flutter_soloud local patch (reverse) ######
		if (aVoice->mReverse)
			return readReversedSamples_internal(aVoice, aBuffer, aSamplesToRead, aBufferSize);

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
				if (wrapSource_internal(aVoice, seekTime, loopStartFrame) != SO_NO_ERROR)
				{
					break;
				}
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
			if (wrapSource_internal(aVoice, seekTime, loopStartFrame) != SO_NO_ERROR)
			{
				break;
			}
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

	// ###### flutter_soloud local patch (reverse) ######
	namespace
	{
		// The loop region of a voice as it is set, in frames of its source:
		// from NO_FRAME when it does not loop, to NO_FRAME when it loops to
		// the end of the source.
		void loopRegion(const AudioSourceInstance *aVoice, uint64_t &aStart, uint64_t &aEnd)
		{
			aStart = AudioSourceInstance::NO_FRAME;
			aEnd = AudioSourceInstance::NO_FRAME;
			if (!(aVoice->mFlags & AudioSourceInstance::LOOPING))
				return;
			aStart = aVoice->mLoopStartFrame >= 0
				? (uint64_t)aVoice->mLoopStartFrame
				: sourceFrameAt(aVoice->mLoopPoint, aVoice->mBaseSamplerate, false);
			const uint64_t end = aVoice->mLoopEndFrame >= 0
				? (uint64_t)aVoice->mLoopEndFrame
				: sourceFrameAt(aVoice->mLoopEndPoint, aVoice->mBaseSamplerate, true);
			if (end > aStart)
				aEnd = end;
		}

		// The same in a source that holds [aFrames] frames.
		struct LoopRegion
		{
			LoopRegion(const AudioSourceInstance *aVoice, uint64_t aFrames)
			{
				loopRegion(aVoice, mStart, mEnd);
				fit(aFrames);
			}

			// The one of the block in the resampler.
			static LoopRegion ofBlock(const AudioSourceInstance *aVoice, uint64_t aFrames)
			{
				LoopRegion region;
				region.mStart = aVoice->mBlockLoopStart;
				region.mEnd = aVoice->mBlockLoopEnd;
				region.fit(aFrames);
				return region;
			}

			// The voice has something to loop: at one end of the region it
			// goes on from the other.
			bool mLoops;
			// The region has an end point of its own, and is not the rest of
			// the source from the loop point: its wraps can fade.
			bool mBounded;
			uint64_t mStart;
			uint64_t mEnd;

		private:
			LoopRegion() {}

			void fit(uint64_t aFrames)
			{
				mBounded = mEnd != AudioSourceInstance::NO_FRAME;
				if (mEnd > aFrames)
					mEnd = aFrames;
				mLoops = mStart < mEnd;
			}
		};

		// The loop fade counts frames upwards. A voice that plays backwards
		// counts them from here down: the place at frame x is at
		// MIRROR - x, which grows as the voice goes on, and the region from
		// mStart to mEnd is the one from MIRROR - mEnd to MIRROR - mStart.
		const uint64_t MIRROR = (uint64_t)1 << 62;

		// Where a voice is once it has read [aCount] frames from the place
		// [aFrom], as readSourceSamples_internal() and
		// readReversedSamples_internal() move it. At the end of a region it
		// is still there: it wraps with the next frame.
		uint64_t placeAfter(const LoopRegion &aLoop, uint64_t aFrames, bool aReverse,
			uint64_t aFrom, uint64_t aCount)
		{
			if (aFrom > aFrames)
				aFrom = aFrames;
			if (!aLoop.mLoops)
			{
				if (aReverse)
					return aFrom > aCount ? aFrom - aCount : 0;
				return aFrames - aFrom > aCount ? aFrom + aCount : aFrames;
			}
			const uint64_t length = aLoop.mEnd - aLoop.mStart;
			if (!aReverse)
			{
				if (aFrom >= aLoop.mEnd)
					aFrom = aLoop.mStart;
				const uint64_t left = aLoop.mEnd - aFrom;
				return aCount <= left ? aFrom + aCount
					: aLoop.mStart + (aCount - left - 1) % length + 1;
			}
			if (aFrom == aLoop.mStart || aFrom == 0)
				aFrom = aLoop.mEnd;
			const uint64_t left = aFrom > aLoop.mStart ? aFrom - aLoop.mStart : aFrom;
			return aCount <= left ? aFrom - aCount
				: aLoop.mEnd - (aCount - left - 1) % length - 1;
		}
	}

	// readSourceSamples_internal() for a voice that plays backwards. It is the
	// mirror of it: the voice goes down to the start of its loop region and on
	// from its end, with the loop fade around the wrap. What comes before the
	// region is played down to the start of the source, and the loop goes on
	// from there too: a voice that turns before it has reached the region does
	// not jump.
	unsigned int Soloud::readReversedSamples_internal(AudioSourceInstance *aVoice,
		float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize)
	{
		unsigned int readCount = 0;
		bool wrappedWithoutProgress = false;

		while (readCount < aSamplesToRead)
		{
			const uint64_t frames = aVoice->sourceFrames();
			const LoopRegion loop(aVoice, frames);
			// A seek past the end of the source leaves it at its end.
			if (aVoice->mSourceSamplePosition > frames)
				aVoice->mSourceSamplePosition = frames;
			const uint64_t place = aVoice->mSourceSamplePosition;
			const uint64_t stop = loop.mLoops && place >= loop.mStart ? loop.mStart : 0;

			if (place <= stop)
			{
				if (!loop.mLoops || wrappedWithoutProgress)
					break;
				if (wrapSource_internal(aVoice, (double)loop.mEnd / aVoice->mBaseSamplerate,
					loop.mEnd) != SO_NO_ERROR)
					break;
				aVoice->mLoopCount++;
				// The fade out that ran up to this wrap goes on as a fade in
				// from the end of the region.
				aVoice->mLoopFadeInStart = MIRROR - loop.mEnd;
				aVoice->mLoopFadeInFrames = aVoice->mLoopFadeOutFrames;
				aVoice->mLoopFadeOutFrames = 0;
				wrappedWithoutProgress = true;
				continue;
			}

			unsigned int requested = aSamplesToRead - readCount;
			if (place - stop < requested)
				requested = (unsigned int)(place - stop);
			unsigned int decoded = aVoice->getAudio(
				aBuffer + readCount, requested, aBufferSize);
			if (decoded > requested)
				decoded = requested;
			if (decoded == 0)
				break;
			wrappedWithoutProgress = false;

			const bool loopFades = loop.mLoops && loop.mBounded && aVoice->mLoopFadeTime > 0;
			if (loopFades || aVoice->mLoopFadeOutFrames > 0 || aVoice->mLoopFadeInFrames > 0)
			{
				applyLoopFade(aVoice, aBuffer + readCount, decoded, aBufferSize,
					MIRROR - place, loopFades, MIRROR - loop.mEnd, MIRROR - loop.mStart);
			}
			aVoice->mSourceSamplePosition = place - decoded;
			readCount += decoded;
		}

		if (aVoice->mFadesGaps)
			applyGapFade(aVoice, aBuffer, readCount, aSamplesToRead, aBufferSize);

		return readCount;
	}

	void Soloud::markBlock_internal(AudioSourceInstance *aVoice)
	{
		aVoice->mBlockFrame = aVoice->mSourceSamplePosition;
		loopRegion(aVoice, aVoice->mBlockLoopStart, aVoice->mBlockLoopEnd);
	}

	// Whether the time stretch of the voice, turned off a moment ago, still
	// holds what it read ahead, or what it gave is played.
	static bool playsStretch(const AudioSourceInstance *aVoice)
	{
		return aVoice->mTimeStretch != NULL && (!aVoice->mTimeStretch->isEmpty() ||
			(aVoice->mLeftoverSamples != 0 && aVoice->mBlockFrame == AudioSourceInstance::NO_FRAME));
	}

	// ###### flutter_soloud local patch (position in a loop) ######
	void Soloud::wrapPosition_internal(AudioSourceInstance *aVoice)
	{
		const double rate = aVoice->mBaseSamplerate;
		const double from = (double)aVoice->mWrapFrom;
		const double step = (double)aVoice->mWrapTo - from;
		const double way = aVoice->mReverse ? -1 : 1;
		// The place that is heard, on a source that goes on past the end of
		// the region instead of wrapping there: where the source is, without
		// the wraps, less what it has given that is not heard yet. The time
		// stretch reads further ahead and counts what it has played: there it
		// is where the position says.
		double at = aVoice->mPreservePitch || playsStretch(aVoice)
			? aVoice->mStreamPosition * rate
			: (double)aVoice->mSourceSamplePosition - way * unplayedFrames_internal(aVoice, true) -
				(double)aVoice->mWraps * step;
		if (!(way * step < 0))
		{
			aVoice->mWraps = 0;
			return;
		}
		// How far past the end of the region: a wrap there, and another for
		// each length of the region.
		const double past = way * (at - from) + 1e-6;
		if (past >= 0)
		{
			double wraps = floor(past / -(way * step)) + 1;
			if (wraps > (double)aVoice->mWraps)
				wraps = (double)aVoice->mWraps;
			at += wraps * step;
			aVoice->mWraps -= (unsigned int)wraps;
		}
		aVoice->mStreamPosition = at / rate;
	}

	double Soloud::leaveBlock_internal(AudioSourceInstance *aVoice, uint64_t &aPlace)
	{
		const uint64_t frames = aVoice->sourceFrames();
		if (playsStretch(aVoice))
		{
			// What is heard is where the position says.
			const double at = floor(aVoice->mStreamPosition * aVoice->mBaseSamplerate + 0.5);
			aPlace = !(at > 0) ? 0 : at < (double)frames ? (uint64_t)at : frames;
			aVoice->mTimeStretch->reset();
			dropResampleBlock_internal(aVoice);
			return (double)aPlace;
		}
		const bool inBlock = aVoice->mLeftoverSamples != 0;
		const LoopRegion loop(aVoice, frames);
		uint64_t from = 0;
		unsigned int count = 0;
		double rest = 0;
		turnResampleBlock_internal(aVoice, from, count, rest);
		aPlace = placeAfter(inBlock ? LoopRegion::ofBlock(aVoice, frames) : loop,
			frames, aVoice->mReverse, from, count);
		// The end of a block that a source without more data did not fill is
		// silence.
		if (inBlock && !aVoice->mReverse && !loop.mLoops &&
			aPlace > aVoice->mSourceSamplePosition)
			aPlace = aVoice->mSourceSamplePosition;
		return aVoice->mReverse ? (double)aPlace + rest : (double)aPlace - rest;
	}

	// The voice in slot aVoice goes on in the other direction from what is
	// heard. The mixer calls it too, when the speed of a voice fades through
	// zero, and a re-mix of the render-ahead ring does it again: it depends on
	// nothing but the state of the voice.
	result Soloud::turnVoice_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(aVoice < VOICE_COUNT);
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		if (!canReverse_internal(aVoice))
			return NOT_IMPLEMENTED;
		// In the fade that ends it once its source has, a voice has ended (as
		// for a seek): turned, it would start again and stop at once.
		if (voice->mDeclickAction == AudioSourceInstance::DECLICK_STOP &&
			(time)voice->mDeclickSamplesLeft <= floor(AudioSourceInstance::GAP_FADE_TIME * (time)mSamplerate + 0.5) &&
			voice->hasEnded())
			return SO_NO_ERROR;
		// ###### flutter_soloud local patch (scratch) ######
		// The disc moves the voice: the direction is the one it plays in once
		// the disc has let it go.
		if (voice->isScratched())
		{
			voice->mReverse = !voice->mReverse;
			return SO_NO_ERROR;
		}

		const uint64_t frames = voice->sourceFrames();
		const LoopRegion loop(voice, frames);
		const bool wasReversed = voice->mReverse;
		// The place the source goes on from, and the one that is heard.
		uint64_t place = voice->mSourceSamplePosition < frames ? voice->mSourceSamplePosition : frames;
		double heard = (double)place;

		time held = 0;
		if (!playsStretch(voice) && voice->hasFilters(held))
		{
			// The filters have been given the whole block already, and what
			// they get must have no jump, or it comes out as a click, late
			// for those that hold audio. The voice turns at the end of the
			// block: it plays the rest of it, and then goes back over it.
			// The position counts back from now on, and is right from the
			// end of the block: until then it may be outside the source.
			const double left = unplayedFrames_internal(voice, false);
			heard = wasReversed ? heard - left : heard + left;
		}
		else
			heard = leaveBlock_internal(voice, place);

		// The same gains on the way back: a fade out that runs is a fade in
		// now, and the other way round. When the mixer has read past a wrap
		// that is not heard yet, the fade out that ends there has become the
		// fade in that follows it: the one that is heard comes from the
		// region. The loop fade leaves aside one that the voice is not in.
		uint64_t outFrames = voice->mLoopFadeOutFrames;
		uint64_t outEnd = voice->mLoopFadeOutEnd;
		if (outFrames == 0 && loop.mLoops && loop.mBounded && voice->mLoopFadeTime > 0)
		{
			outFrames = loopFadeFrames(voice, loop.mStart, loop.mEnd);
			outEnd = wasReversed ? MIRROR - loop.mStart : loop.mEnd;
		}
		voice->mLoopFadeOutFrames = voice->mLoopFadeInFrames;
		voice->mLoopFadeOutEnd = MIRROR - voice->mLoopFadeInStart;
		voice->mLoopFadeInFrames = outFrames;
		voice->mLoopFadeInStart = MIRROR - outEnd;

		const result moved = voice->seek((double)place / voice->mBaseSamplerate,
			mScratch.mData, mScratchSize);
		if (moved != SO_NO_ERROR)
			return moved;
		voice->mSourceSamplePosition = place;
		voice->mStreamPosition = heard / voice->mBaseSamplerate;
		voice->mHeardShift = 0;
		voice->mHeardCarry = 0;
		voice->mWraps = 0;
		voice->mReverse = !wasReversed;
		voice->mSourceDrained = false;
		return SO_NO_ERROR;
	}

	// Whether the voice in slot aVoice can play backwards, or does already. A
	// voice that keeps its pitch cannot: the time stretch counts the position
	// forwards.
	bool Soloud::canReverse_internal(unsigned int aVoice) const
	{
		AudioSourceInstance *voice = mVoice[aVoice];
		return voice->mReverse ||
			(voice->canReverse() && !voice->mPreservePitch && voice->mBaseSamplerate > 0);
	}

	result Soloud::startReversed_internal(unsigned int aVoice)
	{
		SOLOUD_ASSERT(mInsideAudioThreadMutex);
		AudioSourceInstance *voice = mVoice[aVoice];
		if (!canReverse_internal(aVoice))
			return NOT_IMPLEMENTED;
		const LoopRegion loop(voice, voice->sourceFrames());
		const result moved = voice->seek((double)loop.mEnd / voice->mBaseSamplerate,
			mScratch.mData, mScratchSize);
		if (moved != SO_NO_ERROR)
			return moved;
		voice->mSourceSamplePosition = loop.mEnd;
		voice->mStreamPosition = (double)loop.mEnd / voice->mBaseSamplerate;
		voice->mReverse = true;
		return SO_NO_ERROR;
	}

	// ###### flutter_soloud local patch (scratch) ######
	void Soloud::discSound_internal(AudioSourceInstance *aVoice, DiscSound &aSound) const
	{
		const uint64_t frames = aVoice->sourceFrames();
		const LoopRegion loop(aVoice, frames);
		aSound.mFrames = (double)frames;
		aSound.mSamplerate = aVoice->mBaseSamplerate;
		aSound.mLoops = loop.mLoops;
		aSound.mLoopStart = loop.mLoops ? (double)loop.mStart : 0;
		aSound.mLoopEnd = loop.mLoops ? (double)loop.mEnd : 0;
		aSound.mLoopFade = loop.mLoops && loop.mBounded && aVoice->mLoopFadeTime > 0
			? (double)loopFadeFrames(aVoice, loop.mStart, loop.mEnd) : 0;
		aSound.mFadesIn = aVoice->mLoopCount > 0 || aVoice->mLoopFadeInFrames > 0;
	}

	// ###### flutter_soloud local patch (scratch) ######
	void Soloud::joinLoopFade_internal(AudioSourceInstance *aVoice, const DiscSound &aSound, bool aFadesIn)
	{
		aVoice->mLoopFadeOutFrames = 0;
		aVoice->mLoopFadeInFrames = 0;
		if (aSound.mLoopFade > 0 && aFadesIn)
		{
			// The loop fade leaves aside one that the voice is not in.
			aVoice->mLoopFadeInFrames = (uint64_t)aSound.mLoopFade;
			aVoice->mLoopFadeInStart = aVoice->mReverse
				? MIRROR - (uint64_t)aSound.mLoopEnd : (uint64_t)aSound.mLoopStart;
		}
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

		// ###### flutter_soloud local patch (reverse) ######
		voice->mBlockFrame = AudioSourceInstance::NO_FRAME;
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
