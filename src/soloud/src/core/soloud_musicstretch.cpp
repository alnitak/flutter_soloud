/*
SoLoud audio engine - time stretch for music

###### flutter_soloud local patch (time stretch) ######
A file of flutter_soloud, not of SoLoud.

The music mode of setPreservePitch: Signalsmith Stretch
(src/filters/signalsmith-stretch, MIT License, Copyright (c) 2022 Geraint
Luff / Signalsmith Audio Ltd.), run by the TimeStretch of a voice in place of
its speech algorithm.
*/

#include <math.h>
#include <string.h>
#include <new>

#include "soloud_musicstretch.h"
#include "../../../filters/signalsmith-stretch/signalsmith-stretch.h"

namespace SoLoud
{
	typedef signalsmith::stretch::SignalsmithStretch<float> Stretcher;

	struct MusicStretchEngine
	{
		explicit MusicStretchEngine(long aSeed) : mStretcher(aSeed) {}
		Stretcher mStretcher;
	};

	struct MusicStretchEngineState
	{
		Stretcher::State mState;
	};

	namespace
	{
		// The tag of MusicStretchSnapshot (FilterStateSnapshot::mKind).
		const char gSnapshotKind = 0;
		// Below half speed the library turns phases at random: with a fixed
		// seed the same source gives the same sound, which a re-mix of the
		// mix checkpoints needs.
		const long SEED = 0x5eed;

		inline long long lmin(long long a, long long b) { return a < b ? a : b; }
		inline unsigned int umin(unsigned int a, unsigned int b) { return a < b ? a : b; }

		unsigned int nextPowerOfTwo(unsigned int a)
		{
			unsigned int p = 1;
			while (p < a)
				p <<= 1;
			return p;
		}

		// The source in the ring, as the library reads it: frame i of a
		// channel is source frame mFrom + i, and silence from mEnd on; the
		// mFade frames before mEnd fade out (see MusicStretch::end()).
		// Before frame 0 the first frames come mirrored (see start()).
		struct RingInput
		{
			struct Channel
			{
				const float *mData;
				long long mMask;
				long long mBase;
				long long mFrom;
				long long mEnd;
				long long mFadeFrom;
				float mFadeStep;
				float operator[](int aIndex) const
				{
					long long p = mFrom + aIndex;
					if (p < 0)
						p = -p - 1;
					if (p >= mEnd)
						return 0.f;
					const float x = mData[(mBase + p) & mMask];
					return p < mFadeFrom ? x : x * (float)(mEnd - p) * mFadeStep;
				}
			};
			const float *mRing;
			unsigned int mCapacity;
			long long mBase;
			long long mFrom;
			long long mEnd;
			int mFade;
			Channel operator[](int aChannel) const
			{
				Channel c = { mRing + (size_t)aChannel * mCapacity, (long long)mCapacity - 1,
					mBase, mFrom, mEnd, mEnd - mFade, 1.f / (float)(mFade + 1) };
				return c;
			}
		};

		// Planar output, from frame mOffset of each channel.
		struct PlanarOutput
		{
			float *mData;
			unsigned int mStride;
			unsigned int mOffset;
			float *operator[](int aChannel) const
			{
				return mData + (size_t)aChannel * mStride + mOffset;
			}
		};

		void copyFloats(float *aDst, const float *aSrc, size_t aCount)
		{
			if (aCount > 0)
				memcpy(aDst, aSrc, sizeof(float) * aCount);
		}

		// The library carries its spectrum from one window to the next: one
		// NaN or infinity would stay in it for good. They, and values no
		// audio has, are read as silence.
		void copyClean(float *aDst, const float *aSrc, size_t aCount)
		{
			size_t i;
			for (i = 0; i < aCount; i++)
			{
				const float x = aSrc[i];
				aDst[i] = x >= -1e9f && x <= 1e9f ? x : 0.f;
			}
		}
	}

	MusicStretchSnapshot::MusicStretchSnapshot()
	{
		mKind = &gSnapshotKind;
		mSamplerate = 0;
		mChannels = 0;
		mMode = 0;
		mPendingMode = 0;
		mFadeInLeft = 0;
		mFadeInWanted = false;
		mPositionShift = 0;
		mRingCapacity = 0;
		mBreakpointCapacity = 0;
		mEngine = 0;
		mRing = 0;
		mOutput = 0;
		mBreakpoints = 0;
		mState = 0;
		mEnded = false;
		mRead = 0;
		mFed = 0;
		mOut = 0;
		mEnd = 0;
		mEndFade = 0;
		mCarry = 0;
		mSpeed = 1;
		mRingFrom = 0;
		mRingFrames = 0;
		mOutputFrames = 0;
		mBreakpointCount = 0;
		mDrainPos = 0;
		mDrainEnd = 0;
		mCrossfade = 0;
		mCrossfadeDone = 0;
		mTailFrom = 0;
		mTailTo = 0;
	}

	MusicStretchSnapshot::~MusicStretchSnapshot()
	{
		delete mEngine;
		delete[] mRing;
		delete[] mOutput;
		delete[] mBreakpoints;
	}

	MusicStretch::MusicStretch()
	{
		mEngine = 0;
		mBlank = 0;
		mSamplerate = 0;
		mChannels = 0;
		mInputLatency = 0;
		mOutputLatency = 0;
		mHistory = 0;
		mFadeFrames = 1;
		mRingCapacity = 0;
		mBreakpointCapacity = 0;
		mRing = 0;
		mOutput = 0;
		mBreakpoints = 0;
		reset();
	}

	MusicStretch::~MusicStretch()
	{
		release();
	}

	void MusicStretch::release()
	{
		delete mEngine;
		delete mBlank;
		delete[] mRing;
		delete[] mOutput;
		delete[] mBreakpoints;
		mEngine = 0;
		mBlank = 0;
		mRing = 0;
		mOutput = 0;
		mBreakpoints = 0;
		mSamplerate = 0;
		mChannels = 0;
		mRingCapacity = 0;
		mBreakpointCapacity = 0;
	}

	bool MusicStretch::supports(float aSamplerate, unsigned int aChannels)
	{
		return aChannels >= 1 && aChannels <= MAX_CHANNELS &&
			aSamplerate >= (float)MIN_SAMPLERATE && aSamplerate <= (float)MAX_SAMPLERATE;
	}

	result MusicStretch::init(float aSamplerate, unsigned int aChannels, bool aSnapshots)
	{
		release();
		reset();
		if (!supports(aSamplerate, aChannels))
			return INVALID_PARAMETER;
		try
		{
			// A window of 120 ms, a new one every 30 ms.
			mEngine = new MusicStretchEngine(SEED);
			mEngine->mStretcher.presetDefault((int)aChannels, aSamplerate);
			if (aSnapshots)
			{
				mBlank = new MusicStretchEngineState;
				mEngine->mStretcher.saveState(mBlank->mState);
			}
		}
		catch (...)
		{
			release();
			return OUT_OF_MEMORY;
		}
		const int inputLatency = mEngine->mStretcher.inputLatency();
		const int outputLatency = mEngine->mStretcher.outputLatency();
		// 5 ms, as the end of the data of a stream fades
		// (AudioSourceInstance::GAP_FADE_TIME).
		const long fadeFrames = lround(aSamplerate * 0.005);
		const int fade = fadeFrames < 1 ? 1 : fadeFrames > BLOCK ? (int)BLOCK : (int)fadeFrames;
		// Up to EXACT_SPEED: the source frames the library holds, those not
		// given to it yet (the frames to fade kept back among them), and a
		// read.
		const int history = inputLatency + EXACT_SPEED * (outputLatency + CHUNK_FRAMES) + CHUNK_INPUT + BLOCK + fade;
		const unsigned int ringCapacity = nextPowerOfTwo((unsigned int)history);
		// The breakpoints of the output frames from the next one to give,
		// the output latency back, at the fastest speed.
		const int fewest = CHUNK_INPUT / MAX_SPEED;
		const unsigned int breakpoints = nextPowerOfTwo((unsigned int)((outputLatency + CHUNK_FRAMES) / fewest + 8));
		mRing = new (std::nothrow) float[(size_t)ringCapacity * aChannels]();
		mOutput = new (std::nothrow) float[(size_t)CHUNK_FRAMES * aChannels]();
		mBreakpoints = new (std::nothrow) long long[(size_t)breakpoints * 2]();
		if (mRing == 0 || mOutput == 0 || mBreakpoints == 0)
		{
			release();
			return OUT_OF_MEMORY;
		}
		mSamplerate = aSamplerate;
		mChannels = aChannels;
		mInputLatency = inputLatency;
		mOutputLatency = outputLatency;
		mHistory = history;
		mFadeFrames = fade;
		mRingCapacity = ringCapacity;
		mBreakpointCapacity = breakpoints;
		reset();
		return SO_NO_ERROR;
	}

	bool MusicStretch::fits(float aSamplerate, unsigned int aChannels) const
	{
		return mEngine != 0 && aSamplerate == mSamplerate && aChannels == mChannels;
	}

	void MusicStretch::reset()
	{
		mState = IDLE;
		mEnded = false;
		mRead = 0;
		mFed = 0;
		mOut = 0;
		mEnd = 0;
		mEndFade = 0;
		mCarry = 0;
		mSpeed = 1;
		mRingBase = 0;
		mOutputPos = 0;
		mOutputFrames = 0;
		mBreakpointFirst = 0;
		mBreakpointCount = 0;
		mDrainPos = 0;
		mDrainEnd = 0;
		mCrossfade = 0;
		mCrossfadeDone = 0;
		mTailFrom = 0;
		mTailTo = 0;
	}

	// A new piece starts with the next frames read. The output frames not
	// given yet stay, and what they play of the source (see tailHeard()).
	void MusicStretch::finishSegment()
	{
		if (mState == DRAIN)
		{
			mTailFrom = (double)mDrainPos;
			mTailTo = mTailFrom;
		}
		else if ((mState == RUN || mState == END) && mBreakpointCount > 0)
		{
			mTailFrom = heardAt(mOut - (long long)(mOutputPos + mOutputFrames));
			mTailTo = heardAt(mOut);
		}
		mState = IDLE;
		mEnded = false;
		mRead = 0;
		mFed = 0;
		mOut = 0;
		mEnd = 0;
		mEndFade = 0;
		mCarry = 0;
		mRingBase = 0;
		mBreakpointFirst = 0;
		mBreakpointCount = 0;
		mDrainPos = 0;
		mDrainEnd = 0;
		mCrossfade = 0;
		mCrossfadeDone = 0;
	}

	double MusicStretch::clampSpeed(double aSpeed)
	{
		// A speed that is not one plays at speed 1.
		if (!(aSpeed > 0) || !(aSpeed < 1e300))
			return 1;
		if (aSpeed > MAX_SPEED)
			return MAX_SPEED;
		if (aSpeed < 1.0 / MAX_SPEED)
			return 1.0 / MAX_SPEED;
		return aSpeed;
	}

	long long MusicStretch::breakpointOut(unsigned int aIndex) const
	{
		return mBreakpoints[2 * ((mBreakpointFirst + aIndex) & (mBreakpointCapacity - 1))];
	}

	long long MusicStretch::breakpointIn(unsigned int aIndex) const
	{
		return mBreakpoints[2 * ((mBreakpointFirst + aIndex) & (mBreakpointCapacity - 1)) + 1];
	}

	void MusicStretch::pushBreakpoint(long long aOut, long long aIn)
	{
		if (mBreakpointCount == mBreakpointCapacity)
		{
			mBreakpointFirst = (mBreakpointFirst + 1) & (mBreakpointCapacity - 1);
			mBreakpointCount--;
		}
		const unsigned int i = (mBreakpointFirst + mBreakpointCount) & (mBreakpointCapacity - 1);
		mBreakpoints[2 * i] = aOut;
		mBreakpoints[2 * i + 1] = aIn;
		mBreakpointCount++;
	}

	void MusicStretch::trimBreakpoints()
	{
		// The earliest output frame asked about is the next one to give, the
		// output latency back.
		const long long earliest = mOut - (long long)mOutputFrames - mOutputLatency;
		while (mBreakpointCount > 2 && breakpointOut(1) <= earliest)
		{
			mBreakpointFirst = (mBreakpointFirst + 1) & (mBreakpointCapacity - 1);
			mBreakpointCount--;
		}
	}

	// The library reads its input at a constant pace within a call: the
	// input frame at an output frame is between the two breakpoints of the
	// calls around it.
	double MusicStretch::inputAt(long long aOut) const
	{
		if (mBreakpointCount == 0)
			return 0;
		if (mBreakpointCount == 1)
			return (double)breakpointIn(0);
		unsigned int i;
		for (i = mBreakpointCount - 1; i > 0; i--)
		{
			const long long a = breakpointOut(i - 1);
			if (aOut >= a || i == 1)
			{
				const long long b = breakpointOut(i);
				const double ia = (double)breakpointIn(i - 1);
				const double ib = (double)breakpointIn(i);
				return ia + (double)(aOut - a) * (ib - ia) / (double)(b - a);
			}
		}
		return (double)breakpointIn(0);
	}

	double MusicStretch::outputAt(double aSource, double aSpeed) const
	{
		const unsigned int n = mBreakpointCount;
		if (n == 0)
		{
			// Not started yet: the start plays the output latency at speed 1.
			if (aSource <= mOutputLatency)
				return aSource;
			return mOutputLatency + (aSource - mOutputLatency) / aSpeed;
		}
		// Source frame aSource is heard at the output frame t where the
		// input, the output latency before t, is aSource plus the input
		// latency.
		const double target = aSource + mInputLatency;
		double s;
		const double lastIn = (double)breakpointIn(n - 1);
		if (target >= lastIn)
		{
			s = (double)breakpointOut(n - 1) + (target - lastIn) / aSpeed;
		}
		else
		{
			s = (double)breakpointOut(0);
			unsigned int i;
			for (i = n - 1; i > 0; i--)
			{
				const double ia = (double)breakpointIn(i - 1);
				if (target >= ia)
				{
					const double ib = (double)breakpointIn(i);
					const double oa = (double)breakpointOut(i - 1);
					const double ob = (double)breakpointOut(i);
					s = ib > ia ? oa + (target - ia) * (ob - oa) / (ib - ia) : ob;
					break;
				}
			}
		}
		return s + mOutputLatency;
	}

	long long MusicStretch::cutFrame(double aSpeed) const
	{
		return (long long)floor(outputAt((double)mEnd, aSpeed) + 0.5);
	}

	int MusicStretch::chunkFor(double aSpeed) const
	{
		if (aSpeed <= (double)CHUNK_INPUT / CHUNK_FRAMES)
			return CHUNK_FRAMES;
		const int k = (int)(CHUNK_INPUT / aSpeed);
		return k > 1 ? k : 1;
	}

	long long MusicStretch::inputFor(double aSpeed, int aChunk) const
	{
		return (long long)floor(aChunk * aSpeed + mCarry);
	}

	int MusicStretch::startLength() const
	{
		return mInputLatency + mOutputLatency + mFadeFrames;
	}

	// The library starts at speed 1, as if the piece had always played:
	// before its first frame it reads its first frames mirrored, and the
	// output it makes of them, twice the output latency, is taken away. At
	// speed 1 the library gives back what it reads, the mirror included,
	// so the first frame out is the first of the piece, at its level and
	// with no fade in; the output latency plays at speed 1, and then the
	// speed asked. (Started at that speed, mirrored or with the library's
	// outputSeek(), the first 120 ms come out up to twice too loud or too
	// soft.)
	void MusicStretch::start()
	{
		const int preroll = 2 * mOutputLatency;
		const long long end = mEnded ? mEnd : mRead;
		const long long from = mInputLatency - mOutputLatency;
		const int seekLength = mEngine->mStretcher.seekLength();
		RingInput before = { mRing, mRingCapacity, mRingBase, from - seekLength, end, mEndFade };
		// Each piece starts from nothing: the snapshots of a voice taken
		// while it used the speech algorithm do not hold this one.
		mEngine->mStretcher.resetAll(SEED);
		mEngine->mStretcher.seek(before, seekLength, 1.0);
		mBreakpointFirst = 0;
		mBreakpointCount = 0;
		mFed = from;
		mOut = -preroll;
		pushBreakpoint(mOut, mFed);
		PlanarOutput output = { mOutput, CHUNK_FRAMES, 0 };
		while (mOut < 0)
		{
			const int k = -mOut < CHUNK_FRAMES ? (int)-mOut : (int)CHUNK_FRAMES;
			RingInput input = { mRing, mRingCapacity, mRingBase, mFed, end, mEndFade };
			// A piece that starts with silence too (see stretch()).
			mEngine->mStretcher.keepProcessingSilence();
			mEngine->mStretcher.process(input, k, output, k);
			mFed += k;
			mOut += k;
		}
		pushBreakpoint(mOut, mFed);
		mOutputPos = 0;
		mOutputFrames = 0;
		mCarry = 0;
		mState = mEnded ? END : RUN;
	}

	void MusicStretch::stretch(long long aInput, int aOutput, unsigned int aOffset)
	{
		RingInput input = { mRing, mRingCapacity, mRingBase, mFed, mEnded ? mEnd : mRead, mEnded ? mEndFade : 0 };
		PlanarOutput output = { mOutput, CHUNK_FRAMES, aOffset };
		// Silent input (in the source, or after its end) is stretched as any
		// other: after two blocks of it the library would give its input as
		// it is, which cuts off at once what it still holds, and gives that
		// when sound comes again.
		mEngine->mStretcher.keepProcessingSilence();
		mEngine->mStretcher.process(input, (int)aInput, output, aOutput);
		mFed += aInput;
		mOut += aOutput;
	}

	void MusicStretch::run(long long aInput, int aOutput)
	{
		stretch(aInput, aOutput, 0);
		mOutputPos = 0;
		mOutputFrames = (unsigned int)aOutput;
		pushBreakpoint(mOut, mFed);
		trimBreakpoints();
	}

	bool MusicStretch::needsInput(double aSpeed) const
	{
		const double v = clampSpeed(aSpeed);
		switch (mState)
		{
		case IDLE:
			return true;
		case FILL:
			return !mEnded && mRead < startLength();
		case RUN:
			// The frames to fade at the end stay back.
			return mRead - mFed < inputFor(v, chunkFor(v)) + mFadeFrames;
		default:
			return false;
		}
	}

	void MusicStretch::append(const float *aBuffer, unsigned int aStride, unsigned int aFrames)
	{
		if (aFrames == 0 || mEngine == 0 || (mState != IDLE && mState != FILL && mState != RUN))
			return;
		if (mState == IDLE)
		{
			finishSegment();
			mState = FILL;
		}
		const long long mask = (long long)mRingCapacity - 1;
		const unsigned int at = (unsigned int)((mRingBase + mRead) & mask);
		const unsigned int first = umin(aFrames, mRingCapacity - at);
		unsigned int c;
		for (c = 0; c < mChannels; c++)
		{
			const float *s = aBuffer + (size_t)c * aStride;
			copyClean(ringPlane(c) + at, s, first);
			copyClean(ringPlane(c), s + first, aFrames - first);
		}
		mRead += aFrames;
	}

	void MusicStretch::end()
	{
		if (mState != FILL && mState != RUN)
			return;
		mEnded = true;
		mEnd = mRead;
		// The library has not been given these frames yet (see
		// needsInput()), unless the piece is shorter.
		mEndFade = (int)lmin(mFadeFrames, mEnd > mFed ? mEnd - mFed : 0);
		if (mState == RUN)
			mState = END;
	}

	bool MusicStretch::produce(double aSpeed)
	{
		if (mOutputFrames > 0)
			return true;
		if (mEngine == 0)
			return false;
		const double v = clampSpeed(aSpeed);
		mSpeed = v;
		if (mState == DRAIN)
			resume();
		if (mState == FILL)
		{
			if (!mEnded && mRead < startLength())
				return false;
			start();
		}
		if (mState == RUN)
		{
			const int k = chunkFor(v);
			const long long n = inputFor(v, k);
			if (mRead - mFed < n + mFadeFrames)
				return false;
			mCarry = k * v + mCarry - (double)n;
			run(n, k);
			return true;
		}
		if (mState != END)
			return false;

		// What is held plays until the last source frame is heard, and the
		// frames before that fade out.
		const long long cut = cutFrame(v);
		if (cut <= mOut)
		{
			finishSegment();
			return false;
		}
		const int k = (int)lmin(chunkFor(v), cut - mOut);
		const long long n = inputFor(v, k);
		mCarry = k * v + mCarry - (double)n;
		run(n, k);
		const long long first = mOut - k;
		long long g = cut - mFadeFrames;
		if (g < first)
			g = first;
		for (; g < mOut; g++)
		{
			const float gain = (float)(cut - g) / (float)(mFadeFrames + 1);
			const unsigned int j = (unsigned int)(g - first);
			unsigned int c;
			for (c = 0; c < mChannels; c++)
				outputPlane(c)[j] *= gain;
		}
		if (mOut >= cut)
			finishSegment();
		return true;
	}

	unsigned int MusicStretch::give(float *aDst, unsigned int aStride, unsigned int aOffset,
		unsigned int aFrames)
	{
		const unsigned int k = umin(aFrames, mOutputFrames);
		if (k == 0)
			return 0;
		unsigned int c;
		for (c = 0; c < mChannels; c++)
			memcpy(aDst + (size_t)c * aStride + aOffset, outputPlane(c) + mOutputPos, sizeof(float) * k);
		mOutputPos += k;
		mOutputFrames -= k;
		return k;
	}

	double MusicStretch::heldOutputFrames(double aSpeed) const
	{
		const double v = clampSpeed(aSpeed);
		double held = mOutputFrames;
		switch (mState)
		{
		case FILL:
			held += outputAt((double)mRead, v);
			break;
		case RUN:
		{
			// The source frames read and not heard yet: the first ones may
			// still be in the start, at speed 1.
			const double left = outputAt((double)mRead, v) - (double)mOut;
			if (left > 0)
				held += left;
			break;
		}
		case END:
		{
			const long long cut = cutFrame(v);
			if (cut > mOut)
				held += (double)(cut - mOut);
			break;
		}
		case DRAIN:
			held = (double)(mDrainEnd - mDrainPos);
			break;
		default:
			break;
		}
		return held;
	}

	double MusicStretch::tailHeard() const
	{
		// The library read its input at one pace within the call that made
		// these frames, as inputAt() takes it.
		const unsigned int frames = mOutputPos + mOutputFrames;
		if (mOutputFrames == 0 || frames == 0)
			return mTailTo;
		return mTailFrom + (mTailTo - mTailFrom) * (double)mOutputPos / (double)frames;
	}

	double MusicStretch::heardFrame() const
	{
		switch (mState)
		{
		case RUN:
		case END:
			return heardAt(mOut - (long long)mOutputFrames);
		case DRAIN:
			return (double)mDrainPos;
		case FILL:
			// Nothing of the piece has been heard. The output frames of the
			// one before go first (produce() starts it once they have), and
			// end where it starts: counted from there, they come before 0.
			return mOutputFrames > 0 ? tailHeard() - mTailTo : 0;
		default:
			return tailHeard();
		}
	}

	long long MusicStretch::keptEnd() const
	{
		if (mState == DRAIN)
			return mDrainEnd;
		if (mState == IDLE)
			return 0;
		return mEnded ? mEnd : mRead;
	}

	long long MusicStretch::keptFrom() const
	{
		if (mState == DRAIN)
			return mDrainPos;
		if (mState == IDLE)
			return 0;
		long long from = 0;
		if (mState == RUN || mState == END)
			from = (long long)floor(heardAt(mOut - (long long)mOutputFrames) + 0.5);
		const long long end = keptEnd();
		if (from < end - mHistory)
			from = end - mHistory;
		if (from < 0)
			from = 0;
		if (from > end)
			from = end;
		return from;
	}

	void MusicStretch::resume()
	{
		if (mState != DRAIN)
			return;
		const long long from = mDrainPos;
		const long long frames = mDrainEnd - mDrainPos;
		const bool ended = mEnded;
		const long long base = mRingBase + from;
		finishSegment();
		mOutputPos = 0;
		mOutputFrames = 0;
		if (frames <= 0)
			return;
		// What is left of the source starts a new piece, which ends where the
		// one drained was to.
		mRingBase = base;
		mRead = frames;
		mEnded = ended;
		mEnd = ended ? frames : 0;
		mEndFade = ended ? (int)lmin(mFadeFrames, frames) : 0;
		mState = FILL;
	}

	unsigned int MusicStretch::drain(float *aDst, unsigned int aStride, unsigned int aOffset,
		unsigned int aFrames)
	{
		if (mState == FILL || mState == RUN || mState == END)
		{
			const long long from = keptFrom();
			const long long end = keptEnd();
			unsigned int cross = 0;
			if (mState != FILL)
			{
				// The first frames cross from the stretched sound: the output
				// frames not given yet, then more, at the last speed. The
				// input past the frames read is silence, which so few
				// frames hardly hold: they come from windows of the source
				// the library has already taken. (The library's flush()
				// folds its tail back into them instead.)
				cross = (unsigned int)lmin(mFadeFrames, end - from);
				const unsigned int have = umin(cross, mOutputFrames);
				unsigned int c;
				for (c = 0; c < mChannels && have > 0; c++)
					memmove(outputPlane(c), outputPlane(c) + mOutputPos, sizeof(float) * have);
				if (have < cross)
				{
					const int k = (int)(cross - have);
					stretch((long long)floor(k * mSpeed + mCarry), k, have);
				}
			}
			mOutputPos = 0;
			mOutputFrames = 0;
			mDrainPos = from;
			mDrainEnd = end;
			mCrossfade = cross;
			mCrossfadeDone = 0;
			mState = DRAIN;
		}
		if (mState != DRAIN)
			return give(aDst, aStride, aOffset, aFrames);

		const long long mask = (long long)mRingCapacity - 1;
		unsigned int done = 0;
		while (done < aFrames && mDrainPos < mDrainEnd)
		{
			const unsigned int at = (unsigned int)((mRingBase + mDrainPos) & mask);
			unsigned int k = aFrames - done;
			if ((long long)k > mDrainEnd - mDrainPos)
				k = (unsigned int)(mDrainEnd - mDrainPos);
			if (k > mRingCapacity - at)
				k = mRingCapacity - at;
			unsigned int c;
			for (c = 0; c < mChannels; c++)
				memcpy(aDst + (size_t)c * aStride + aOffset + done, ringPlane(c) + at, sizeof(float) * k);
			if (mCrossfadeDone < mCrossfade)
			{
				const unsigned int n = umin(k, mCrossfade - mCrossfadeDone);
				const float inv = 1.f / (float)(mCrossfade + 1);
				for (c = 0; c < mChannels; c++)
				{
					float *d = aDst + (size_t)c * aStride + aOffset + done;
					const float *s = outputPlane(c) + mCrossfadeDone;
					unsigned int j;
					for (j = 0; j < n; j++)
						d[j] = s[j] + (d[j] - s[j]) * ((float)(mCrossfadeDone + j + 1) * inv);
				}
				mCrossfadeDone += n;
			}
			mDrainPos += k;
			done += k;
		}
		if (mDrainPos >= mDrainEnd)
			finishSegment();
		return done;
	}

	bool MusicStretch::isSnapshot(const FilterStateSnapshot *aState)
	{
		return aState != 0 && aState->mKind == &gSnapshotKind;
	}

	MusicStretchSnapshot *MusicStretch::allocateSnapshot() const
	{
		if (mEngine == 0)
			return 0;
		MusicStretchSnapshot *s = new (std::nothrow) MusicStretchSnapshot;
		if (s == 0)
			return 0;
		s->mRing = new (std::nothrow) float[(size_t)mHistory * mChannels];
		s->mOutput = new (std::nothrow) float[(size_t)CHUNK_FRAMES * mChannels];
		s->mBreakpoints = new (std::nothrow) long long[(size_t)mBreakpointCapacity * 2];
		if (s->mRing == 0 || s->mOutput == 0 || s->mBreakpoints == 0)
		{
			delete s;
			return 0;
		}
		s->mSamplerate = mSamplerate;
		s->mChannels = mChannels;
		s->mRingCapacity = (unsigned int)mHistory;
		s->mBreakpointCapacity = mBreakpointCapacity;
		return s;
	}

	MusicStretchSnapshot *MusicStretch::captureState() const
	{
		MusicStretchSnapshot *s = allocateSnapshot();
		if (s == 0)
			return 0;
		try
		{
			// The first save sizes the state.
			s->mEngine = new MusicStretchEngineState;
			fill(s);
		}
		catch (...)
		{
			delete s;
			return 0;
		}
		return s;
	}

	MusicStretchSnapshot *MusicStretch::newSnapshot() const
	{
		if (mBlank == 0)
			return 0;
		MusicStretchSnapshot *s = allocateSnapshot();
		if (s == 0)
			return 0;
		try
		{
			s->mEngine = new MusicStretchEngineState;
			s->mEngine->mState = mBlank->mState;
		}
		catch (...)
		{
			delete s;
			return 0;
		}
		// An empty stretch, until it is refilled.
		s->mState = IDLE;
		return s;
	}

	bool MusicStretch::fitsSnapshot(const FilterStateSnapshot *aState) const
	{
		if (mEngine == 0 || !isSnapshot(aState))
			return false;
		const MusicStretchSnapshot *s = static_cast<const MusicStretchSnapshot *>(aState);
		// One of this format holds a state of the library sized for it.
		return s->mEngine != 0 && s->mSamplerate == mSamplerate && s->mChannels == mChannels &&
			s->mRingCapacity >= (unsigned int)mHistory && s->mBreakpointCapacity >= mBreakpointCapacity &&
			s->mRing != 0 && s->mOutput != 0 && s->mBreakpoints != 0;
	}

	bool MusicStretch::captureStateInto(FilterStateSnapshot *aState) const
	{
		if (!fitsSnapshot(aState))
			return false;
		fill(static_cast<MusicStretchSnapshot *>(aState));
		return true;
	}

	void MusicStretch::fill(MusicStretchSnapshot *aState) const
	{
		aState->mComplete = true;
		mEngine->mStretcher.saveState(aState->mEngine->mState);
		aState->mState = mState;
		aState->mEnded = mEnded;
		aState->mRead = mRead;
		aState->mFed = mFed;
		aState->mOut = mOut;
		aState->mEnd = mEnd;
		aState->mEndFade = mEndFade;
		aState->mCarry = mCarry;
		aState->mSpeed = mSpeed;
		aState->mDrainPos = mDrainPos;
		aState->mDrainEnd = mDrainEnd;
		aState->mCrossfade = mCrossfade;
		aState->mCrossfadeDone = mCrossfadeDone;
		// From the first output frame not given yet, which a restore puts
		// first.
		aState->mTailFrom = tailHeard();
		aState->mTailTo = mTailTo;

		// The source frames still to be read: by the library, and by a
		// drain from the frame heard next.
		const long long from = keptFrom();
		const long long end = keptEnd();
		const unsigned int frames = end > from ? (unsigned int)(end - from) : 0;
		aState->mRingFrom = from;
		aState->mRingFrames = frames;
		const long long mask = (long long)mRingCapacity - 1;
		const unsigned int at = (unsigned int)((mRingBase + from) & mask);
		const unsigned int first = umin(frames, mRingCapacity - at);
		unsigned int c;
		for (c = 0; c < mChannels; c++)
		{
			float *d = aState->mRing + (size_t)c * aState->mRingCapacity;
			copyFloats(d, ringPlane(c) + at, first);
			copyFloats(d + first, ringPlane(c), frames - first);
		}

		// While it drains, the frames to cross from; otherwise the output
		// not given yet.
		const unsigned int outputFrames = mState == DRAIN ? mCrossfade : mOutputFrames;
		const unsigned int outputFrom = mState == DRAIN ? 0 : mOutputPos;
		aState->mOutputFrames = outputFrames;
		for (c = 0; c < mChannels; c++)
			copyFloats(aState->mOutput + (size_t)c * CHUNK_FRAMES, outputPlane(c) + outputFrom, outputFrames);

		aState->mBreakpointCount = mBreakpointCount;
		unsigned int i;
		for (i = 0; i < mBreakpointCount; i++)
		{
			aState->mBreakpoints[2 * i] = breakpointOut(i);
			aState->mBreakpoints[2 * i + 1] = breakpointIn(i);
		}
	}

	bool MusicStretch::restoreState(const FilterStateSnapshot *aState)
	{
		if (!fitsSnapshot(aState))
		{
			reset();
			return false;
		}
		const MusicStretchSnapshot *s = static_cast<const MusicStretchSnapshot *>(aState);
		const bool running = s->mState == RUN || s->mState == END;
		if (s->mState < IDLE || s->mState > DRAIN ||
			s->mRingFrames > (unsigned int)mHistory || s->mRingFrom < 0 ||
			s->mOutputFrames > CHUNK_FRAMES || s->mBreakpointCount > mBreakpointCapacity ||
			(running && s->mBreakpointCount < 2) ||
			s->mCrossfade > CHUNK_FRAMES || s->mCrossfadeDone > s->mCrossfade ||
			(s->mState == DRAIN && s->mOutputFrames != s->mCrossfade) ||
			!(s->mCarry >= -1e-9 && s->mCarry < 1 + 1e-9) ||
			!(s->mSpeed >= 1.0 / MAX_SPEED && s->mSpeed <= MAX_SPEED) ||
			s->mEndFade < 0 || s->mEndFade > mFadeFrames ||
			!(s->mTailFrom > -1e300 && s->mTailFrom < 1e300) ||
			!(s->mTailTo > -1e300 && s->mTailTo < 1e300) ||
			!mEngine->mStretcher.loadState(s->mEngine->mState))
		{
			reset();
			return false;
		}
		reset();
		mState = s->mState;
		mEnded = s->mEnded;
		mRead = s->mRead;
		mFed = s->mFed;
		mOut = s->mOut;
		mEnd = s->mEnd;
		mEndFade = s->mEndFade;
		mCarry = s->mCarry;
		mSpeed = s->mSpeed;
		mDrainPos = s->mDrainPos;
		mDrainEnd = s->mDrainEnd;
		mCrossfade = s->mCrossfade;
		mCrossfadeDone = s->mCrossfadeDone;
		mTailFrom = s->mTailFrom;
		mTailTo = s->mTailTo;

		const long long mask = (long long)mRingCapacity - 1;
		const unsigned int at = (unsigned int)(s->mRingFrom & mask);
		const unsigned int first = umin(s->mRingFrames, mRingCapacity - at);
		unsigned int c;
		for (c = 0; c < mChannels; c++)
		{
			const float *d = s->mRing + (size_t)c * s->mRingCapacity;
			copyFloats(ringPlane(c) + at, d, first);
			copyFloats(ringPlane(c), d + first, s->mRingFrames - first);
		}

		for (c = 0; c < mChannels; c++)
			copyFloats(outputPlane(c), s->mOutput + (size_t)c * CHUNK_FRAMES, s->mOutputFrames);
		mOutputPos = 0;
		mOutputFrames = mState == DRAIN ? 0 : s->mOutputFrames;

		unsigned int i;
		for (i = 0; i < s->mBreakpointCount; i++)
			pushBreakpoint(s->mBreakpoints[2 * i], s->mBreakpoints[2 * i + 1]);
		return true;
	}
}
