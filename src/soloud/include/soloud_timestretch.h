/*
SoLoud audio engine - time stretch

###### flutter_soloud local patch (time stretch) ######
A file of flutter_soloud, not of SoLoud.

Derived from Sonic (https://github.com/waywardgeek/sonic, commit b93885d),
Copyright 2010 Bill Cox, licensed under the Apache License, Version 2.0 (the
"License"); you may not use this file except in compliance with the License.
You may obtain a copy of the License at

    http://www.apache.org/licenses/LICENSE-2.0

Unless required by applicable law or agreed to in writing, software
distributed under the License is distributed on an "AS IS" BASIS, WITHOUT
WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied. See the
License for the specific language governing permissions and limitations under
the License.

Changed by flutter_soloud: float and planar samples instead of 16-bit
interleaved ones, buffers allocated once, the source read on demand, the
rounding error of each step carried and corrected instead of dropped, the
channels weighted differently in the pitch analysis, the state saved and
restored, the format changed without allocating.
*/

#ifndef SOLOUD_TIMESTRETCH_H
#define SOLOUD_TIMESTRETCH_H

#include "soloud.h"
#include "soloud_filter.h"

namespace SoLoud
{
	// The state of a TimeStretch, for the mix checkpoints. It derives from
	// FilterStateSnapshot so that the checkpoints keep spare ones together
	// with the filters' snapshots and refill them in place (see
	// SnapshotFreeList).
	struct TimeStretchSnapshot : public FilterStateSnapshot
	{
		TimeStretchSnapshot();
		virtual ~TimeStretchSnapshot();

		// Room in mData, in floats.
		unsigned int mCapacity;
		// With a format: the first mNIn frames of each channel of the input,
		// then the first mNOut frames of each channel of the output. Without
		// one: the mPassFrames frames of each of the mPassChannels channels
		// still to pass on.
		float *mData;

		bool mConfigured;
		float mSamplerate;
		unsigned int mChannels;
		int mNIn;
		int mNOut;
		int mPad;
		int mPrevPeriod;
		float mPrevMin;
		double mErr;
		unsigned int mPassFrames;
		unsigned int mPassChannels;
	};

	// Changes the duration of audio and keeps its pitch: pitch-synchronous
	// overlap-add, the algorithm of Sonic. Made for speech: it looks for one
	// period that repeats, which a voice has and a chord usually has not.
	//
	// The stretch pulls its source: read() asks it for frames only when it
	// needs them, at most BLOCK at a time, so the buffers stay small at any
	// speed. Only init() and captureState() allocate.
	//
	// When the source has no more frames, the stretch puts silence after its
	// last ones to use them, cuts its output at the length of the source
	// divided by the speed, and fades the frames before the cut out over
	// 5 ms, as the end of the data of a stream fades.
	//
	// Without a format (see configure()) the stretch passes its source on as
	// it is, and takes the first format that fits from what it reads.
	class TimeStretch
	{
	public:
		// Reads up to aFrames frames of the source, channel c at aBuffer +
		// c * aStride; aBuffer has room for MAX_CHANNELS channels. Returns
		// the frames read: fewer than aFrames when the source has ended or
		// has no data for now. Sets *aChannels and *aSamplerate to the format
		// of the source after the read.
		typedef unsigned int (*ReadFunction)(void *aUserData, float *aBuffer,
			unsigned int aFrames, unsigned int aStride, unsigned int *aChannels,
			float *aSamplerate);

		// The most source frames read at a time.
		enum { BLOCK = SAMPLE_GRANULARITY };
		// The rates the stretch works at, both included. Under the lowest
		// the period is a few samples and the duration no longer comes out.
		enum { MIN_SAMPLERATE = 8000, MAX_SAMPLERATE = 192000 };

		TimeStretch();
		~TimeStretch();

		// Whether the stretch works at this format.
		static bool supports(float aSamplerate, unsigned int aChannels);

		// Allocates the buffers for the formats up to aMaxSamplerate and
		// aMaxChannels, and leaves the stretch without a format. No exception
		// leaves it. Returns INVALID_PARAMETER for a format supports()
		// refuses, OUT_OF_MEMORY when the allocation fails.
		result init(float aMaxSamplerate, unsigned int aMaxChannels);

		// Whether init() succeeded and the format fits what it allocated.
		bool fits(float aSamplerate, unsigned int aChannels) const;

		// Sets the format and empties the stretch. Returns false, and leaves
		// the stretch without a format, when the format does not fit.
		bool configure(float aSamplerate, unsigned int aChannels);
		bool isConfigured() const { return mConfigured; }
		float getSamplerate() const { return mSamplerate; }
		unsigned int getChannels() const { return mChannels; }

		// Drops what the stretch holds. The format stays.
		void reset();

		// Whether the stretch holds no audio to give.
		bool isEmpty() const { return mNOut == 0 && mNIn <= mPad && mPassFrames == 0; }
		// The output frames that what the stretch holds still gives at this
		// speed, with the error it carries. Once the source has ended, the
		// stretch gives at most mFadeMinFrames more (see cut()), and fewer
		// when what is left of the source runs out first.
		double heldOutputFrames(double aSpeed) const;
		// While read() runs, as from its ReadFunction: the frames it has
		// already written to aDst. The source is read in the middle of a
		// read(), when what the stretch held has run short. 0 otherwise.
		unsigned int givenInRead() const { return mGiven; }

		// Writes up to aFrames frames of the source played aSpeed times
		// faster, channel c at aDst + c * aStride; aDst has room for
		// MAX_CHANNELS channels and aStride is at least aFrames. Returns
		// fewer frames when the source has ended or has no data, and the
		// stretch holds nothing more. At speed 1 the audio comes out as it
		// is, after what the stretch holds.
		//
		// The source may change format in any read. The stretch then drops
		// what it holds and goes on with the new format, or passes the source
		// on as it is when the new format does not fit. The frames written
		// before the change get silence in the channels the new format adds.
		unsigned int read(float *aDst, unsigned int aFrames,
			unsigned int aStride, double aSpeed, ReadFunction aRead,
			void *aUserData);

		// Writes what the stretch holds, as it is, without reading the
		// source. Returns fewer than aFrames frames once it is empty.
		unsigned int drain(float *aDst, unsigned int aFrames,
			unsigned int aStride)
		{
			return read(aDst, aFrames, aStride, 1.0, 0, 0);
		}

		// A new snapshot of the state, or NULL when the allocation fails.
		TimeStretchSnapshot *captureState() const;
		// Refills aState, a snapshot that is no longer needed, without
		// allocating. Returns false, and leaves aState as it was, when it is
		// not a TimeStretchSnapshot or it is too small.
		bool captureStateInto(FilterStateSnapshot *aState) const;
		// Whether aState is a TimeStretchSnapshot with room for all this
		// stretch can hold with its format: refilling it then cannot fail
		// until the format changes. captureStateInto() takes a smaller one
		// as long as the stretch holds less.
		bool fitsSnapshot(const FilterStateSnapshot *aState) const;
		// Restores a snapshot of a stretch with buffers as large. Returns
		// false, and resets the stretch, when the snapshot does not fit.
		bool restoreState(const TimeStretchSnapshot *aState);

	private:
		TimeStretch(const TimeStretch &);
		TimeStretch &operator=(const TimeStretch &);

		// What produce() did.
		enum
		{
			PRODUCED,     // frames are in the output
			EMPTY,        // nothing more for now
			UNSUPPORTED   // the format changed and does not fit
		};

		float *in(unsigned int aChannel) const { return mIn + (size_t)aChannel * mInStride; }
		float *out(unsigned int aChannel) const { return mOut + (size_t)aChannel * mOutStride; }
		float *readBuffer(unsigned int aChannel) const { return mRead + (size_t)aChannel * BLOCK; }
		// The speed the stretch can give, near aSpeed.
		double clampSpeed(double aSpeed) const;
		// The floats a snapshot of the state needs now, and at most with
		// this format.
		unsigned int snapshotFloats() const;
		unsigned int snapshotCapacity() const;
		void fill(TimeStretchSnapshot *aState) const;

		void clearState();
		int produce(double aSpeed, ReadFunction aRead, void *aUserData);
		unsigned int readSource(ReadFunction aRead, void *aUserData,
			unsigned int aFrames, unsigned int *aChannels, float *aSamplerate);
		void append(unsigned int aFrames);
		void pad();
		void cut(double aOver);
		void mix(int aFrom, int aFrames);
		void consume(int aFrames);
		void copy(int aFrom, int aFrames);
		void overlap(int aFrames, int aDown, int aUp);
		int period();
		void step(double aSpeed);

		// What init() allocated.
		float mMaxSamplerate;
		unsigned int mMaxChannels;
		unsigned int mInStride;
		unsigned int mOutStride;
		float *mIn;    // mMaxChannels + 1 planes: the last one, after the
		               // channels, is their mix, which the period is
		               // looked for in
		float *mOut;   // mMaxChannels planes
		float *mDown;  // the mix at about 4 kHz
		float *mRead;  // MAX_CHANNELS planes of BLOCK frames

		// The format.
		bool mConfigured;
		float mSamplerate;
		unsigned int mChannels;
		int mMinPeriod;
		int mMaxPeriod;
		int mRequired;    // the input frames a step needs
		int mSkip;        // one frame of the mix at about 4 kHz is mSkip
		int mInCapacity;  // the input frames held at most
		int mFadeFrames;     // the frames before the cut at the end that fade out
		int mFadeMinFrames;  // the fewest frames that cut leaves

		// The state.
		int mNIn;
		int mNOut;
		int mPad;  // silence put after the end of the source
		int mPrevPeriod;
		float mPrevMin;
		double mErr;  // output frames given minus output frames due
		// Without a format: frames of mRead still to pass on as they are.
		unsigned int mPassFrames;
		unsigned int mPassOffset;
		unsigned int mPassChannels;
		// The source gave fewer frames than asked in this read().
		bool mSourceShort;
		// See givenInRead().
		unsigned int mGiven;
	};
}

#endif
