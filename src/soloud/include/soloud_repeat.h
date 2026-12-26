/*
flutter_soloud local addition (repeating voice).

The timeline of a voice that starts its sound again at a fixed period (the
aRepeatEvery argument of Soloud::playClocked, playScheduled and their 3d
versions). The sources that can read their data from several places at once
(Wav, a preserved BufferStream) keep one in each instance.
*/

#ifndef SOLOUD_REPEAT_H
#define SOLOUD_REPEAT_H

#include <math.h>

// The most passes of a repeating voice that may sound at the same time: a
// sound cannot repeat more often than this many times within its length.
#define SOLOUD_REPEAT_MAX_OVERLAP 256

namespace SoLoud
{
	// No list of passes is kept. Pass k starts k periods after the first one
	// and lasts as long as the sound, so the passes that sound in a block
	// follow from the position of the block alone. That makes the position
	// the whole state of the source (one number to snapshot for the
	// render-ahead ring), puts every start on its exact frame however the
	// mixer splits the blocks, and needs no memory per pass.
	class RepeatTimeline
	{
	public:
		// The position a repetition that was not told to stop never reaches.
		static const unsigned long long NEVER = ~0ULL;

		// Source frames from the start of one pass to the start of the next;
		// 0 when the voice does not repeat.
		double mPeriod;
		// Source frames read since the first pass started.
		unsigned long long mPos;
		// No pass starts at or after mStop, and the voice has ended at mEnd,
		// where the last pass ends (see stop()). Both are positions on this
		// timeline, set once (mEnd moves on only with a sound that still
		// grows, see setLength()), and are not part of a source snapshot: a
		// rollback of the render-ahead ring mixes the same passes again.
		unsigned long long mStop;
		unsigned long long mEnd;

		RepeatTimeline() : mPeriod(0), mPos(0), mStop(NEVER), mEnd(NEVER) {}

		// The source frames between two passes of a sound of aFrames frames
		// that repeats every aEvery seconds at speed aSpeed, or 0 when such
		// a repetition cannot be played.
		static double periodFrames(double aEvery, float aBaseSamplerate, float aSpeed, unsigned long long aFrames)
		{
			if (!(aEvery > 0) || !(aSpeed > 0) || !(aBaseSamplerate > 0) || aFrames == 0)
				return 0;
			const double period = aEvery * (double)aBaseSamplerate * (double)aSpeed;
			// A pass starts on a whole source frame, so the next one is at
			// least one frame later. The upper bound keeps the frame
			// arithmetic in range (and rejects a NaN or an infinite period).
			if (!(period >= 1.0) || !(period < 1e15))
				return 0;
			if ((double)aFrames > period * SOLOUD_REPEAT_MAX_OVERLAP)
				return 0;
			return period;
		}

		bool isRepeating() const { return mPeriod > 0; }

		// A repeating voice plays until it is stopped, or, once told to start
		// no further pass, until the last one has played.
		bool hasEnded() const { return mPos >= mEnd; }

		// The frame at which pass aPass starts.
		unsigned long long passStart(unsigned long long aPass) const
		{
			return (unsigned long long)floor((double)aPass * mPeriod + 0.5);
		}

		// Starts no further pass of a sound of aLength frames: what was read
		// so far stays as it is, and the passes that started before this
		// position play to their end.
		void stop(unsigned long long aLength)
		{
			if (!isRepeating() || mStop != NEVER)
				return;
			mStop = mPos;
			setLength(aLength);
		}

		// The sound has grown to aLength frames since stop(), whose last pass
		// ends later then. Nothing before a stop.
		void setLength(unsigned long long aLength)
		{
			if (mStop == NEVER)
				return;
			if (mStop == 0)
			{
				// Not even the first pass has started.
				mEnd = 0;
				return;
			}
			// The last pass that starts before the stop. The division may be
			// one pass off either way, as the starts are rounded to a frame.
			unsigned long long last = (unsigned long long)floor((double)(mStop - 1) / mPeriod);
			while (passStart(last + 1) < mStop)
				last++;
			while (last > 0 && passStart(last) >= mStop)
				last--;
			mEnd = passStart(last) + aLength;
		}

		// Reads the next aFrames frames of a sound of aLength frames: calls
		// aAdd(destination frame, source frame, frames) for the part of
		// every pass that sounds in them, then moves on. The destination
		// must have been cleared: the passes add up.
		template <class Add>
		void read(unsigned int aFrames, unsigned long long aLength, Add aAdd)
		{
			const unsigned long long blockStart = mPos;
			const unsigned long long blockEnd = blockStart + aFrames;

			// The oldest pass still sounding at the start of the block. The
			// division may land one pass early (the starts are rounded to a
			// frame), never late.
			unsigned long long pass = 0;
			if (blockStart >= aLength)
			{
				pass = (unsigned long long)floor((double)(blockStart - aLength) / mPeriod);
				while (passStart(pass) + aLength <= blockStart)
					pass++;
			}

			for (;; pass++)
			{
				const unsigned long long start = passStart(pass);
				if (start >= blockEnd || start >= mStop)
					break;
				const unsigned long long from = start > blockStart ? start : blockStart;
				const unsigned long long to = start + aLength < blockEnd ? start + aLength : blockEnd;
				if (to <= from)
					continue;
				aAdd((unsigned int)(from - blockStart), from - start, (unsigned int)(to - from));
			}

			mPos = blockEnd;
		}
	};
};

#endif
