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
restored, the format changed without allocating, the music mode (Signalsmith
Stretch, see soloud_musicstretch.h) run in place of the speech algorithm.
*/

#include <math.h>
#include <string.h>
#include <new>

#include "soloud_timestretch.h"
#include "soloud_musicstretch.h"

namespace SoLoud
{
	namespace
	{
		// The tag of TimeStretchSnapshot (FilterStateSnapshot::mKind).
		const char gSnapshotKind = 0;

		inline int imin(int a, int b) { return a < b ? a : b; }
		inline int imax(int a, int b) { return a > b ? a : b; }
		inline unsigned int umin(unsigned int a, unsigned int b) { return a < b ? a : b; }

		// lround(aX) kept within [aLo, aHi], for any aX (NaN gives aLo).
		int roundWithin(double aX, int aLo, int aHi)
		{
			if (!(aX > aLo))
				return aLo;
			if (aX >= aHi)
				return aHi;
			const int r = (int)lround(aX);
			return r < aLo ? aLo : r > aHi ? aHi : r;
		}

		// The derived values of a rate: the shortest and the longest period,
		// a pitch from 400 Hz down to 65 Hz.
		int minPeriodOf(int aRate) { return imax(2, aRate / 400); }
		int maxPeriodOf(int aRate) { return imax(minPeriodOf(aRate) + 1, aRate / 65); }
		// The frames before the cut at the end fade out over 5 ms, as the end
		// of the data of a stream does (AudioSourceInstance::GAP_FADE_TIME),
		// and over no more than a block, which the output has room for
		// besides a step.
		int fadeFramesOf(int aRate) { return imax(1, imin(TimeStretch::BLOCK, (int)lround(aRate * 0.005))); }
		// The fewest frames a cut leaves, when the output has them: 1 ms.
		int fadeMinFramesOf(int aRate) { return imax(1, (int)lround(aRate * 0.001)); }

		// Sum of the differences between a period and the next one.
		float amdf(const float *aS, int aP)
		{
			const float *q = aS + aP;
			float a[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
			int i = 0;
			for (; i + 8 <= aP; i += 8)
			{
				int k;
				for (k = 0; k < 8; k++)
					a[k] += fabsf(aS[i + k] - q[i + k]);
			}
			float d = ((a[0] + a[1]) + (a[2] + a[3])) + ((a[4] + a[5]) + (a[6] + a[7]));
			for (; i < aP; i++)
				d += fabsf(aS[i] - q[i]);
			return d;
		}

		// The period with the least difference for each sample. aMin and
		// aMax: that difference, and the one of the worst period.
		int search(const float *aS, int aLo, int aHi, float &aMin, float &aMax)
		{
			int best = aLo, worst = aLo;
			float bd = amdf(aS, aLo), wd = bd;
			int p;
			for (p = aLo + 1; p <= aHi; p++)
			{
				const float d = amdf(aS, p);
				if (d * best < bd * p)
				{
					best = p;
					bd = d;
				}
				if (d * worst > wd * p)
				{
					worst = p;
					wd = d;
				}
			}
			aMin = bd / best;
			aMax = wd / worst;
			return best;
		}

		// The frames written before a change of format get silence in the
		// channels the new format adds.
		// memcpy() wants valid pointers even for no bytes, and a snapshot
		// with no room has none.
		void copyFloats(float *aDst, const float *aSrc, unsigned int aCount)
		{
			if (aCount > 0)
				memcpy(aDst, aSrc, sizeof(float) * aCount);
		}

		void addChannels(float *aDst, unsigned int aStride, unsigned int aDone,
			unsigned int &aWritten, unsigned int aChannels)
		{
			if (aChannels > MAX_CHANNELS)
				aChannels = MAX_CHANNELS;
			unsigned int c;
			for (c = aWritten; c < aChannels && aDone > 0; c++)
				memset(aDst + (size_t)c * aStride, 0, sizeof(float) * aDone);
			aWritten = aChannels;
		}

		double finiteOr0(double a)
		{
			return a > -1e300 && a < 1e300 ? a : 0;
		}
	}

	TimeStretchSnapshot::TimeStretchSnapshot()
	{
		mKind = &gSnapshotKind;
		mCapacity = 0;
		mData = 0;
		mConfigured = false;
		mSamplerate = 0;
		mChannels = 0;
		mNIn = 0;
		mNOut = 0;
		mPad = 0;
		mPrevPeriod = 0;
		mPrevMin = 0;
		mErr = 0;
		mPassFrames = 0;
		mPassChannels = 0;
		mMode = TimeStretch::SPEECH;
		mPendingMode = TimeStretch::SPEECH;
		mFadeInLeft = 0;
		mFadeInWanted = false;
		mPositionShift = 0;
	}

	TimeStretchSnapshot::~TimeStretchSnapshot()
	{
		delete[] mData;
	}

	TimeStretch::TimeStretch()
	{
		mMaxSamplerate = 0;
		mMaxChannels = 0;
		mInStride = 0;
		mOutStride = 0;
		mIn = 0;
		mOut = 0;
		mDown = 0;
		mRead = 0;
		mConfigured = false;
		mSamplerate = 0;
		mChannels = 0;
		mMinPeriod = 0;
		mMaxPeriod = 0;
		mRequired = 0;
		mSkip = 1;
		mInCapacity = 0;
		mFadeFrames = 0;
		mFadeMinFrames = 0;
		mPassChannels = 0;
		mSourceShort = false;
		mGiven = 0;
		mMode = SPEECH;
		mPendingMode = SPEECH;
		mMusic = 0;
		mMusicActive = false;
		mFadeInLeft = 0;
		mFadeInWanted = false;
		mPositionShift = 0;
		clearState();
	}

	TimeStretch::~TimeStretch()
	{
		delete[] mIn;
		delete[] mOut;
		delete[] mDown;
		delete[] mRead;
		delete mMusic;
	}

	bool TimeStretch::supports(float aSamplerate, unsigned int aChannels)
	{
		return aChannels >= 1 && aChannels <= MAX_CHANNELS &&
			aSamplerate >= (float)MIN_SAMPLERATE && aSamplerate <= (float)MAX_SAMPLERATE;
	}

	result TimeStretch::init(float aMaxSamplerate, unsigned int aMaxChannels)
	{
		delete[] mIn;
		delete[] mOut;
		delete[] mDown;
		delete[] mRead;
		mIn = mOut = mDown = mRead = 0;
		mMaxSamplerate = 0;
		mMaxChannels = 0;
		mConfigured = false;
		mSamplerate = 0;
		mChannels = 0;
		mPassChannels = 0;
		mMusicActive = false;
		if (mMusic != 0)
			mMusic->reset();
		clearState();
		mPositionShift = 0;
		if (!supports(aMaxSamplerate, aMaxChannels))
			return INVALID_PARAMETER;

		// The periods grow with the rate, so the buffers for the highest rate
		// fit every lower one. At a supported rate one frame of the mix at
		// about 4 kHz is at least two.
		const int required = 2 * maxPeriodOf((int)aMaxSamplerate);
		const unsigned int inStride = (unsigned int)(required + BLOCK);
		const unsigned int outStride = (unsigned int)(BLOCK + required);
		mIn = new (std::nothrow) float[(size_t)inStride * (aMaxChannels + 1)]();
		mOut = new (std::nothrow) float[(size_t)outStride * aMaxChannels]();
		mDown = new (std::nothrow) float[(size_t)(required / 2 + 1)]();
		mRead = new (std::nothrow) float[(size_t)BLOCK * MAX_CHANNELS]();
		if (mIn == 0 || mOut == 0 || mDown == 0 || mRead == 0)
		{
			delete[] mIn;
			delete[] mOut;
			delete[] mDown;
			delete[] mRead;
			mIn = mOut = mDown = mRead = 0;
			return OUT_OF_MEMORY;
		}
		mMaxSamplerate = aMaxSamplerate;
		mMaxChannels = aMaxChannels;
		mInStride = inStride;
		mOutStride = outStride;
		return SO_NO_ERROR;
	}

	bool TimeStretch::fits(float aSamplerate, unsigned int aChannels) const
	{
		return mIn != 0 && supports(aSamplerate, aChannels) &&
			aSamplerate <= mMaxSamplerate && aChannels <= mMaxChannels;
	}

	bool TimeStretch::configure(float aSamplerate, unsigned int aChannels)
	{
		// Empty, the stretch takes the algorithm set last.
		mMode = mPendingMode;
		return setFormat(aSamplerate, aChannels, mMode == MUSIC);
	}

	bool TimeStretch::setFormat(float aSamplerate, unsigned int aChannels, bool aMusic)
	{
		clearState();
		mPassChannels = 0;
		if (mMusic != 0)
			mMusic->reset();
		// The MusicStretch reads the source through mRead too.
		mMusicActive = aMusic && mRead != 0 && mMusic != 0 && mMusic->fits(aSamplerate, aChannels);
		if (!mMusicActive && !fits(aSamplerate, aChannels))
		{
			mConfigured = false;
			mSamplerate = 0;
			mChannels = 0;
			return false;
		}
		// Without the MusicStretch the speech algorithm runs, and fits. With
		// it, the values of the speech algorithm stay unused.
		const int rate = (int)aSamplerate;
		mConfigured = true;
		mSamplerate = aSamplerate;
		mChannels = aChannels;
		mMinPeriod = minPeriodOf(rate);
		mMaxPeriod = maxPeriodOf(rate);
		mRequired = 2 * mMaxPeriod;
		mSkip = rate > 4000 ? rate / 4000 : 1;
		mInCapacity = mRequired + BLOCK;
		mFadeFrames = fadeFramesOf(rate);
		mFadeMinFrames = fadeMinFramesOf(rate);
		return true;
	}

	void TimeStretch::clearState()
	{
		mNIn = 0;
		mNOut = 0;
		mPad = 0;
		mPrevPeriod = 0;
		mPrevMin = 0;
		mErr = 0;
		mPassFrames = 0;
		mPassOffset = 0;
		mFadeInLeft = 0;
		mFadeInWanted = false;
	}

	void TimeStretch::reset()
	{
		clearState();
		mPositionShift = 0;
		if (mMusic != 0)
			mMusic->reset();
		// Empty, the stretch takes the algorithm set last.
		if (mPendingMode != mMode)
		{
			mMode = mPendingMode;
			if (mConfigured)
				setFormat(mSamplerate, mChannels, mMode == MUSIC);
		}
	}

	void TimeStretch::setMode(unsigned int aMode)
	{
		mPendingMode = aMode == MUSIC ? MUSIC : SPEECH;
		if (mPendingMode == mMode)
			return;
		if (!mConfigured)
			mMode = mPendingMode;
		else if (isEmpty())
		{
			mMode = mPendingMode;
			switchAlgorithm(mMode == MUSIC);
		}
	}

	MusicStretch *TimeStretch::setMusic(MusicStretch *aMusic)
	{
		if (mMusicActive && !mMusic->isEmpty())
			return aMusic;
		MusicStretch *old = mMusic;
		mMusic = aMusic;
		if (mMusic != 0)
			mMusic->reset();
		// The old one stretched, and held nothing: the new one takes its
		// place if it fits. Otherwise the speech algorithm may hold audio,
		// and read() changes algorithm once it has been heard.
		if (mMusicActive)
			switchAlgorithm(mMode == MUSIC);
		return old;
	}

	bool TimeStretch::hasMusicFor(float aSamplerate, unsigned int aChannels) const
	{
		return mMusic != 0 && mMusic->fits(aSamplerate, aChannels);
	}

	bool TimeStretch::isEmpty() const
	{
		return mNOut == 0 && mNIn <= mPad && mPassFrames == 0 &&
			(mMusic == 0 || mMusic->isEmpty());
	}

	bool TimeStretch::musicWanted() const
	{
		return mPendingMode == MUSIC && mRead != 0 && mMusic != 0 && mMusic->fits(mSamplerate, mChannels);
	}

	bool TimeStretch::switchWanted() const
	{
		// A new mode, or a MusicStretch given for the format while the
		// speech algorithm stretches it.
		return mConfigured && (mPendingMode != mMode || musicWanted() != mMusicActive);
	}

	bool TimeStretch::activeEmpty() const
	{
		if (mMusicActive)
			return mMusic->isEmpty();
		return mNOut == 0 && mNIn <= mPad;
	}

	void TimeStretch::endMusic()
	{
		// What the MusicStretch holds plays to its end, which fades out: the
		// speech algorithm then fades in.
		if (!mMusic->isIdle())
			mFadeInWanted = true;
		mMusic->end();
	}

	void TimeStretch::switchAlgorithm(bool aMusic)
	{
		const bool faded = mFadeInWanted;
		const unsigned int fadeLeft = mFadeInLeft;
		setFormat(mSamplerate, mChannels, aMusic);
		mFadeInLeft = faded ? (unsigned int)(mFadeFrames > 0 ? mFadeFrames : 1) : fadeLeft;
	}

	void TimeStretch::handOver()
	{
		// setFormat() empties the speech algorithm, but leaves its frames
		// in mIn.
		const unsigned int frames = mNIn > 0 ? (unsigned int)mNIn : 0;
		mMode = mPendingMode;
		switchAlgorithm(true);
		if (frames > 0)
			mMusic->append(mIn, mInStride, frames);
	}

	void TimeStretch::fadeIn(float *aDst, unsigned int aStride, unsigned int aFrom,
		unsigned int aTo, unsigned int aChannels)
	{
		if (mFadeInLeft == 0 || aTo <= aFrom)
			return;
		const unsigned int n = umin(aTo - aFrom, mFadeInLeft);
		const int total = mFadeFrames > 0 ? mFadeFrames : 1;
		const float inv = 1.f / (float)(total + 1);
		const unsigned int done = (unsigned int)total - umin((unsigned int)total, mFadeInLeft);
		unsigned int c;
		for (c = 0; c < aChannels && c < MAX_CHANNELS; c++)
		{
			float *d = aDst + (size_t)c * aStride + aFrom;
			unsigned int t;
			for (t = 0; t < n; t++)
				d[t] *= (float)(done + t + 1) * inv;
		}
		mFadeInLeft -= n;
	}

	double TimeStretch::clampSpeed(double aSpeed) const
	{
		// A speed that is not one plays at speed 1. Beyond these limits a
		// step can no longer give or take enough frames, and the error
		// carried from step to step would grow without end.
		if (!(aSpeed > 0) || !(aSpeed < 1e300))
			return 1;
		const double most = mConfigured ? (double)mMinPeriod : 1.0;
		if (aSpeed > most)
			return most;
		if (aSpeed < 1 / most)
			return 1 / most;
		return aSpeed;
	}

	double TimeStretch::heldOutputFrames(double aSpeed) const
	{
		if (mMusicActive)
			return mMusic->heldOutputFrames(aSpeed);
		if (!mConfigured)
			return (double)mPassFrames;
		const double v = clampSpeed(aSpeed);
		if (fabs(v - 1) < 1e-5)
			return imax(0, mNIn - mPad) + mNOut;
		// The steps still to come give the frames due for what is left of
		// the source, less the frames given beyond what was due so far
		// (mErr, below 0 when fewer were given): at the end of the source
		// the output is cut where it lasts the source divided by the speed.
		const double due = (mNIn - mPad) / v - mErr;
		return (due > 0 ? due : 0) + mNOut;
	}

	unsigned int TimeStretch::read(float *aDst, unsigned int aFrames,
		unsigned int aStride, double aSpeed, ReadFunction aRead,
		void *aUserData)
	{
		if (aDst == 0 || aFrames == 0)
			return 0;
		mSourceShort = false;
		mGiven = 0;
		if (mRead == 0)
		{
			// Never allocated: the source as it is.
			if (aRead == 0)
				return 0;
			unsigned int channels = 0;
			float rate = 0;
			return umin(aRead(aUserData, aDst, aFrames, aStride, &channels, &rate), aFrames);
		}

		// Switched on again while the MusicStretch drains: what it holds
		// plays stretched again.
		if (mMusicActive && aRead != 0)
			mMusic->resume();
		// What the engine counts of the source for each frame given, at the
		// speed the MusicStretch plays: beyond it the position goes on at
		// the speed, without the steps a block of the resampler would make.
		const double count = MusicStretch::clampSpeed(aSpeed);

		unsigned int done = 0;
		unsigned int written = 0;
		unsigned int fadeFrom = 0;
		while (done < aFrames)
		{
			// While it drains (no source) the algorithm stays: what the
			// speech algorithm holds comes out as it is, and the change comes
			// with the next read of the source.
			const bool wanted = switchWanted();
			if (wanted && aRead != 0)
			{
				if (musicWanted() == mMusicActive)
				{
					// The same algorithm goes on.
					mMode = mPendingMode;
					continue;
				}
				if (!mMusicActive && mPad == 0)
				{
					// To the MusicStretch while the source goes on: the
					// output the speech algorithm made goes first (below),
					// then what it holds goes to the MusicStretch.
					if (mNOut == 0)
					{
						handOver();
						continue;
					}
				}
				else if (activeEmpty())
				{
					// To the speech algorithm, once what the MusicStretch
					// held has been heard; or after the end of the source.
					if (mFadeInWanted)
						fadeFrom = done;
					mMode = mPendingMode;
					switchAlgorithm(musicWanted());
					continue;
				}
				else if (mMusicActive)
				{
					endMusic();
				}
			}
			else if (!wanted && mFadeInWanted && activeEmpty())
			{
				// The change was taken back after the MusicStretch had
				// faded out: it starts again with the next frames, faded in.
				mFadeInWanted = false;
				mFadeInLeft = (unsigned int)(mFadeFrames > 0 ? mFadeFrames : 1);
				fadeFrom = done;
			}
			if (mMusicActive)
			{
				addChannels(aDst, aStride, done, written, mChannels);
				const double heard = mMusic->heardFrame();
				const unsigned int k = mMusic->give(aDst, aStride, done, aFrames - done);
				if (k > 0)
				{
					shiftPosition(heard, k, count);
					done += k;
					continue;
				}
				mGiven = done;
				if (produceMusic(aSpeed, aRead, aUserData) == EMPTY &&
					!(switchWanted() && activeEmpty()))
					break;
				continue;
			}
			if (mConfigured)
			{
				// While the end of the source goes through, the last frames
				// of the output wait: the cut at the end can still take them
				// back, and fade them out. At speed 1 there is no cut.
				const double v = clampSpeed(aSpeed);
				const int hold = mPad > 0 && fabs(v - 1) >= 1e-5 ? mFadeFrames : 0;
				if (mNOut <= hold)
				{
					mGiven = done;
					// Nothing more from the source: what is left goes out.
					if (produce(v, aRead, aUserData) == EMPTY && mNOut == 0)
						break;
					continue;
				}
				const unsigned int k = umin(aFrames - done, (unsigned int)(mNOut - hold));
				addChannels(aDst, aStride, done, written, mChannels);
				unsigned int c;
				for (c = 0; c < mChannels; c++)
				{
					float *o = out(c);
					memcpy(aDst + (size_t)c * aStride + done, o, sizeof(float) * k);
					memmove(o, o + k, sizeof(float) * (mNOut - k));
				}
				mNOut -= (int)k;
				done += k;
				continue;
			}

			// Without a format: what is left of the last read, then the
			// source as it is until a format that fits comes.
			if (mPassFrames == 0)
			{
				// The source has nothing more in this read: the format it
				// gave last stays.
				if (mSourceShort)
					break;
				unsigned int channels = 0;
				float rate = 0;
				mGiven = done;
				const unsigned int got = readSource(aRead, aUserData, BLOCK, &channels, &rate);
				if (configure(rate, channels))
				{
					if (mMusicActive)
					{
						mMusic->append(mRead, BLOCK, got);
						continue;
					}
					append(got);
					if (got < BLOCK)
					{
						if (mNIn == 0)
							break;
						if (fabs(clampSpeed(aSpeed) - 1) >= 1e-5)
							pad();
					}
					continue;
				}
				mPassFrames = got;
				mPassOffset = 0;
				mPassChannels = umin(channels, MAX_CHANNELS);
				if (got == 0)
					break;
			}
			const unsigned int k = umin(aFrames - done, mPassFrames);
			addChannels(aDst, aStride, done, written, mPassChannels);
			unsigned int c;
			for (c = 0; c < mPassChannels; c++)
				memcpy(aDst + (size_t)c * aStride + done, readBuffer(c) + mPassOffset, sizeof(float) * k);
			mPassOffset += k;
			mPassFrames -= k;
			done += k;
		}
		// A format that came with no frames adds its channels too.
		addChannels(aDst, aStride, done, written, mConfigured ? mChannels : mPassChannels);
		fadeIn(aDst, aStride, fadeFrom, done, mConfigured ? mChannels : mPassChannels);
		mGiven = 0;
		return done;
	}

	unsigned int TimeStretch::readSource(ReadFunction aRead, void *aUserData,
		unsigned int aFrames, unsigned int *aChannels, float *aSamplerate)
	{
		// After a short read the source has nothing more for now: it is not
		// asked again in the same read(), as the mixer does not ask a source
		// twice in a block.
		if (aRead == 0 || mSourceShort)
		{
			mSourceShort = true;
			return 0;
		}
		const unsigned int got = umin(aRead(aUserData, mRead, aFrames, BLOCK, aChannels, aSamplerate), aFrames);
		if (got < aFrames)
			mSourceShort = true;
		return got;
	}

	// Moves forward by one read or one step.
	int TimeStretch::produce(double aSpeed, ReadFunction aRead, void *aUserData)
	{
		for (;;)
		{
			const bool plain = fabs(aSpeed - 1) < 1e-5;
			if (plain && mNIn > 0)
			{
				// What is held comes out as it is.
				const int n = imin(imax(0, mNIn - mPad), BLOCK);
				mPad = imax(0, imin(mPad, mNIn - n));
				if (n > 0)
				{
					copy(0, n);
					consume(n);
				}
				else
					mNIn = mPad = 0;
				if (mNIn <= mPad)
				{
					// The error it carried is not taken back any more: the
					// frames given beyond those due stay in the position.
					if (mSamplerate > 0)
						mPositionShift -= mErr / (double)mSamplerate;
					mErr = 0;
				}
				if (n > 0)
					return PRODUCED;
				continue;
			}
			if (!plain && mNIn >= mRequired)
			{
				step(aSpeed);
				// The output frames beyond the length of the source divided
				// by the speed.
				const double over = mErr + (mPad - mNIn) / aSpeed;
				if (mPad > 0 && (mNIn <= mPad || over >= 0))
					cut(over);
				if (mNOut > 0)
					return PRODUCED;
				continue;
			}
			if (mPad > 0)
			{
				pad();
				continue;
			}
			unsigned int channels = mChannels;
			float rate = mSamplerate;
			const unsigned int got = readSource(aRead, aUserData, BLOCK, &channels, &rate);
			if (channels != mChannels || rate != mSamplerate)
			{
				// The source has changed format: what the stretch holds is
				// of the old one.
				if (!configure(rate, channels))
				{
					mPassFrames = got;
					mPassOffset = 0;
					mPassChannels = umin(channels, MAX_CHANNELS);
					return UNSUPPORTED;
				}
				if (mMusicActive)
				{
					mMusic->append(mRead, BLOCK, got);
					return CHANGED;
				}
			}
			append(got);
			if (got < BLOCK)
			{
				if (mNIn == 0)
					return EMPTY;
				if (!plain)
					pad();
			}
		}
	}

	// Moves the MusicStretch forward by one piece of output.
	int TimeStretch::produceMusic(double aSpeed, ReadFunction aRead, void *aUserData)
	{
		for (;;)
		{
			if (!mMusic->needsInput(aSpeed))
			{
				if (mMusic->produce(aSpeed))
					return PRODUCED;
				// A piece that has just started may need more of the source
				// for its first output.
				if (mMusic->isIdle() || !mMusic->needsInput(aSpeed))
					return EMPTY;
				continue;
			}
			if (mSourceShort || aRead == 0)
			{
				// The source has no more for now: what the stretch holds
				// plays to its end.
				if (mMusic->isIdle())
					return EMPTY;
				mMusic->end();
				continue;
			}
			unsigned int channels = mChannels;
			float rate = mSamplerate;
			const unsigned int got = readSource(aRead, aUserData, BLOCK, &channels, &rate);
			if (channels != mChannels || rate != mSamplerate)
			{
				// The source has changed format: what the stretch holds is
				// of the old one.
				if (!configure(rate, channels))
				{
					mPassFrames = got;
					mPassOffset = 0;
					mPassChannels = umin(channels, MAX_CHANNELS);
					return UNSUPPORTED;
				}
				return takeFrames(got, aSpeed);
			}
			mMusic->append(mRead, BLOCK, got);
		}
	}

	int TimeStretch::takeFrames(unsigned int aFrames, double aSpeed)
	{
		if (mMusicActive)
		{
			mMusic->append(mRead, BLOCK, aFrames);
			return CHANGED;
		}
		append(aFrames);
		if (aFrames < BLOCK)
		{
			if (mNIn == 0)
				return EMPTY;
			if (fabs(clampSpeed(aSpeed) - 1) >= 1e-5)
				pad();
		}
		return CHANGED;
	}

	unsigned int TimeStretch::drain(float *aDst, unsigned int aFrames, unsigned int aStride)
	{
		if (!mMusicActive)
			return read(aDst, aFrames, aStride, 1.0, 0, 0);
		if (aDst == 0 || aFrames == 0)
			return 0;
		mGiven = 0;
		const double heard = mMusic->heardFrame();
		const unsigned int done = mMusic->drain(aDst, aStride, 0, aFrames);
		// The resampler applies the speed to what the stretch gives now: the
		// engine counts each frame as one of the source, and the stretched
		// frames still to give hold more.
		shiftPosition(heard, done, 1.0);
		fadeIn(aDst, aStride, 0, done, mChannels);
		return done;
	}

	double TimeStretch::recountShift(double aOld, double aNew, double aFrames) const
	{
		if (!(mSamplerate > 0))
			return 0;
		if (!mMusicActive)
		{
			// The speech algorithm: the output it still holds was made at the
			// old speed too, and it carries an error in output frames (mErr),
			// which the next steps take back at the new one.
			if (!mConfigured)
				return 0;
			return -(clampSpeed(aNew) - clampSpeed(aOld)) * (aFrames + (double)mNOut - mErr) /
				(double)mSamplerate;
		}
		if (!(aFrames > 0))
			return 0;
		return -(MusicStretch::clampSpeed(aNew) - MusicStretch::clampSpeed(aOld)) * aFrames /
			(double)mSamplerate;
	}

	double TimeStretch::takePositionShift()
	{
		const double shift = mPositionShift;
		mPositionShift = 0;
		return shift;
	}

	void TimeStretch::shiftPosition(double aHeard, unsigned int aFrames, double aCount)
	{
		if (mSamplerate > 0)
			mPositionShift += (mMusic->heardFrame() - aHeard - (double)aFrames * aCount) / (double)mSamplerate;
	}

	void TimeStretch::append(unsigned int aFrames)
	{
		unsigned int c;
		for (c = 0; c < mChannels; c++)
			memcpy(in(c) + mNIn, readBuffer(c), sizeof(float) * aFrames);
		mix(mNIn, (int)aFrames);
		mNIn += (int)aFrames;
	}

	// The end, once only silence is left after the source, or the output
	// already lasts as long as the source divided by the speed: what is left
	// of the source has gone into the periods given. The frames beyond that
	// length go, at most the ones the output holds and leaving it
	// mFadeMinFrames, and the last ones fade to silence: they come from
	// inside the last period, not from the end of the source, which may have
	// faded out already. The output keeps mFadeFrames while the end goes
	// through (read()), and the cut comes in the step that reaches that
	// length: the frames to fade are still there, unless the end comes in
	// the first steps after the source has ended.
	void TimeStretch::cut(double aOver)
	{
		const int over = roundWithin(aOver, 0, mNOut - imin(mNOut, mFadeMinFrames));
		mNOut -= over;
		const int n = imin(mFadeFrames, mNOut);
		if (n > 0)
		{
			const float inv = 1.f / (n + 1);
			unsigned int c;
			for (c = 0; c < mChannels; c++)
			{
				float *o = out(c) + (mNOut - n);
				int t;
				for (t = 0; t < n; t++)
					o[t] *= (n - t) * inv;
			}
		}
		mNIn = mPad = mPrevPeriod = 0;
		mErr = 0;
	}

	// Silence after the last frames, so that they can be used.
	void TimeStretch::pad()
	{
		const int n = mInCapacity - mNIn;
		unsigned int c;
		for (c = 0; c <= mChannels; c++)
			memset(in(c) + mNIn, 0, sizeof(float) * n);
		mNIn += n;
		mPad += n;
	}

	// The channels weighted 1, 1/2, 1/4...: two in opposite phase do not
	// cancel out.
	void TimeStretch::mix(int aFrom, int aFrames)
	{
		float *m = in(mChannels) + aFrom;
		float w = 1;
		memset(m, 0, sizeof(float) * aFrames);
		unsigned int c;
		for (c = 0; c < mChannels; c++, w *= 0.5f)
		{
			const float *s = in(c) + aFrom;
			int i;
			for (i = 0; i < aFrames; i++)
				m[i] += s[i] * w;
		}
	}

	void TimeStretch::consume(int aFrames)
	{
		unsigned int c;
		for (c = 0; c <= mChannels; c++)
			memmove(in(c), in(c) + aFrames, sizeof(float) * (mNIn - aFrames));
		mNIn -= aFrames;
	}

	void TimeStretch::copy(int aFrom, int aFrames)
	{
		unsigned int c;
		for (c = 0; c < mChannels; c++)
			memcpy(out(c) + mNOut, in(c) + aFrom, sizeof(float) * aFrames);
		mNOut += aFrames;
	}

	// A linear crossfade from the frames at aDown to the ones at aUp.
	void TimeStretch::overlap(int aFrames, int aDown, int aUp)
	{
		const float inv = 1.f / aFrames;
		unsigned int c;
		for (c = 0; c < mChannels; c++)
		{
			const float *d = in(c) + aDown;
			const float *u = in(c) + aUp;
			float *o = out(c) + mNOut;
			int t;
			for (t = 0; t < aFrames; t++)
				o[t] = d[t] + (u[t] - d[t]) * (t * inv);
		}
		mNOut += aFrames;
	}

	int TimeStretch::period()
	{
		const float *s = in(mChannels);
		float mn, mx;
		int p;
		if (mSkip == 1)
		{
			p = search(s, mMinPeriod, mMaxPeriod, mn, mx);
		}
		else
		{
			// At about 4 kHz, then around the result at the full rate.
			const int frames = mRequired / mSkip;
			int i;
			for (i = 0; i < frames; i++)
			{
				float v = 0;
				int j;
				for (j = 0; j < mSkip; j++)
					v += s[i * mSkip + j];
				mDown[i] = v;
			}
			p = search(mDown, imax(1, mMinPeriod / mSkip), mMaxPeriod / mSkip, mn, mx) * mSkip;
			p = search(s, imax(mMinPeriod, p - 4 * mSkip), imin(mMaxPeriod, p + 4 * mSkip), mn, mx);
		}
		// The previous period is used again when the new one is a poor
		// match: it does not stand out (the worst is within 3 times the
		// best), and it is over 1.5 times worse than the previous one was.
		int r = p;
		if (mn > 0 && mPrevPeriod != 0 && !(mx > mn * 3) && !(mn * 2 <= mPrevMin * 3))
			r = mPrevPeriod;
		mPrevMin = mn;
		mPrevPeriod = p;
		return imax(mMinPeriod, imin(r, mMaxPeriod));
	}

	void TimeStretch::step(double aSpeed)
	{
		const double v = aSpeed;
		if ((v > 1 && v < 2 && mErr < 0) || (v < 1 && v > 0.5 && mErr > 0))
		{
			// Frames copied as they are bring the error back.
			const int most = imin(mNIn, BLOCK);
			const double want = -mErr * v / (v - 1);
			const int n = !(want > 0) ? 1 : want >= most ? most : (int)want + 1;
			copy(0, n);
			consume(n);
			mErr += n - n / v;
			return;
		}
		const int p = period();
		int n = p;
		if (v > 1)
		{
			// One period dropped, faded into the next one.
			if (v >= 2)
				n = roundWithin((p - mErr * v) / (v - 1), 1, p);
			overlap(n, 0, p);
			consume(p + n);
			mErr += n - (p + n) / v;
		}
		else
		{
			// One period repeated, faded into the frames after it.
			if (v <= 0.5)
				n = roundWithin((p + mErr) * v / (1 - v), 1, p);
			copy(0, p);
			overlap(n, p, 0);
			consume(n);
			mErr += (p + n) - n / v;
		}
	}

	unsigned int TimeStretch::snapshotFloats() const
	{
		if (!mConfigured)
			return mPassFrames * mPassChannels;
		return (unsigned int)(mNIn + mNOut) * mChannels;
	}

	unsigned int TimeStretch::snapshotCapacity() const
	{
		// Between two reads the output holds at most what one step or one
		// copy gives, and the frames kept while the end goes through.
		if (!mConfigured)
			return (unsigned int)BLOCK * mPassChannels;
		return (unsigned int)(mInCapacity + imax(BLOCK, mRequired) + mFadeFrames) * mChannels;
	}

	void TimeStretch::fill(TimeStretchSnapshot *aState) const
	{
		aState->mComplete = true;
		aState->mConfigured = mConfigured;
		aState->mSamplerate = mSamplerate;
		aState->mChannels = mChannels;
		aState->mNIn = mNIn;
		aState->mNOut = mNOut;
		aState->mPad = mPad;
		aState->mPrevPeriod = mPrevPeriod;
		aState->mPrevMin = mPrevMin;
		aState->mErr = mErr;
		aState->mPassFrames = mPassFrames;
		aState->mPassChannels = mPassChannels;
		aState->mMode = mMode;
		aState->mPendingMode = mPendingMode;
		aState->mFadeInLeft = mFadeInLeft;
		aState->mFadeInWanted = mFadeInWanted;
		aState->mPositionShift = mPositionShift;
		float *d = aState->mData;
		unsigned int c;
		if (mConfigured)
		{
			for (c = 0; c < mChannels; c++, d += mNIn)
				copyFloats(d, in(c), (unsigned int)mNIn);
			for (c = 0; c < mChannels; c++, d += mNOut)
				copyFloats(d, out(c), (unsigned int)mNOut);
		}
		else
		{
			for (c = 0; c < mPassChannels; c++, d += mPassFrames)
				copyFloats(d, readBuffer(c) + mPassOffset, mPassFrames);
		}
	}

	FilterStateSnapshot *TimeStretch::captureState() const
	{
		if (mMusicActive)
		{
			MusicStretchSnapshot *m = mMusic->captureState();
			if (m != 0)
			{
				m->mMode = mMode;
				m->mPendingMode = mPendingMode;
				m->mFadeInLeft = mFadeInLeft;
				m->mFadeInWanted = mFadeInWanted;
				m->mPositionShift = mPositionShift;
			}
			return m;
		}
		TimeStretchSnapshot *s = new (std::nothrow) TimeStretchSnapshot;
		if (s == 0)
			return 0;
		unsigned int capacity = snapshotCapacity();
		if (capacity < snapshotFloats())
			capacity = snapshotFloats();
		if (capacity > 0)
		{
			s->mData = new (std::nothrow) float[capacity];
			if (s->mData == 0)
			{
				delete s;
				return 0;
			}
		}
		s->mCapacity = capacity;
		fill(s);
		return s;
	}

	bool TimeStretch::captureStateInto(FilterStateSnapshot *aState) const
	{
		if (mMusicActive)
		{
			if (!mMusic->captureStateInto(aState))
				return false;
			MusicStretchSnapshot *m = static_cast<MusicStretchSnapshot *>(aState);
			m->mMode = mMode;
			m->mPendingMode = mPendingMode;
			m->mFadeInLeft = mFadeInLeft;
			m->mFadeInWanted = mFadeInWanted;
			m->mPositionShift = mPositionShift;
			return true;
		}
		if (aState == 0 || aState->mKind != &gSnapshotKind)
			return false;
		TimeStretchSnapshot *s = static_cast<TimeStretchSnapshot *>(aState);
		if (s->mCapacity < snapshotFloats())
			return false;
		fill(s);
		return true;
	}

	bool TimeStretch::fitsSnapshot(const FilterStateSnapshot *aState) const
	{
		if (mMusicActive)
			return mMusic->fitsSnapshot(aState);
		return aState != 0 && aState->mKind == &gSnapshotKind &&
			static_cast<const TimeStretchSnapshot *>(aState)->mCapacity >= snapshotCapacity();
	}

	bool TimeStretch::restoreState(const FilterStateSnapshot *aSnapshot)
	{
		if (MusicStretch::isSnapshot(aSnapshot))
		{
			const MusicStretchSnapshot *m = static_cast<const MusicStretchSnapshot *>(aSnapshot);
			if (mRead == 0 || mMusic == 0 || !mMusic->fits(m->mSamplerate, m->mChannels))
			{
				reset();
				return false;
			}
			mMode = MUSIC;
			mPendingMode = m->mPendingMode == MUSIC ? MUSIC : SPEECH;
			setFormat(m->mSamplerate, m->mChannels, true);
			if (!mMusic->restoreState(m))
			{
				reset();
				return false;
			}
			mFadeInLeft = umin(m->mFadeInLeft, (unsigned int)BLOCK);
			mFadeInWanted = m->mFadeInWanted;
			mPositionShift = finiteOr0(m->mPositionShift);
			return true;
		}
		if (aSnapshot == 0 || aSnapshot->mKind != &gSnapshotKind || mIn == 0)
		{
			reset();
			return false;
		}
		const TimeStretchSnapshot *aState = static_cast<const TimeStretchSnapshot *>(aSnapshot);
		mMode = aState->mMode == MUSIC ? MUSIC : SPEECH;
		mPendingMode = aState->mPendingMode == MUSIC ? MUSIC : SPEECH;
		const float *d = aState->mData;
		unsigned int c;
		if (!aState->mConfigured)
		{
			if (aState->mPassFrames > BLOCK || aState->mPassChannels > MAX_CHANNELS ||
				(size_t)aState->mPassFrames * aState->mPassChannels > aState->mCapacity)
			{
				reset();
				return false;
			}
			setFormat(0, 0, false);
			for (c = 0; c < aState->mPassChannels; c++, d += aState->mPassFrames)
				copyFloats(readBuffer(c), d, aState->mPassFrames);
			mPassFrames = aState->mPassFrames;
			mPassOffset = 0;
			mPassChannels = aState->mPassChannels;
			mFadeInLeft = umin(aState->mFadeInLeft, (unsigned int)BLOCK);
			mFadeInWanted = aState->mFadeInWanted;
			mPositionShift = finiteOr0(aState->mPositionShift);
			return true;
		}
		if (!setFormat(aState->mSamplerate, aState->mChannels, false) ||
			aState->mNIn < 0 || aState->mNIn > mInCapacity ||
			aState->mNOut < 0 || aState->mNOut > (int)mOutStride ||
			aState->mPad < 0 || aState->mPad > mInCapacity ||
			(size_t)(aState->mNIn + aState->mNOut) * mChannels > aState->mCapacity)
		{
			reset();
			return false;
		}
		mNIn = aState->mNIn;
		mNOut = aState->mNOut;
		mPad = aState->mPad;
		mPrevPeriod = aState->mPrevPeriod;
		mPrevMin = aState->mPrevMin;
		mErr = aState->mErr == aState->mErr ? aState->mErr : 0;
		mFadeInLeft = umin(aState->mFadeInLeft, (unsigned int)BLOCK);
		mFadeInWanted = aState->mFadeInWanted;
		mPositionShift = finiteOr0(aState->mPositionShift);
		for (c = 0; c < mChannels; c++, d += mNIn)
			copyFloats(in(c), d, (unsigned int)mNIn);
		for (c = 0; c < mChannels; c++, d += mNOut)
			copyFloats(out(c), d, (unsigned int)mNOut);
		// The mix of the channels is made again: the same sums in the same
		// order give the same samples.
		mix(0, mNIn);
		return true;
	}
}
