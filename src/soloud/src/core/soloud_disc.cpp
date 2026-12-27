/*
SoLoud audio engine - scratch

###### flutter_soloud local patch (scratch) ######
A file of flutter_soloud, not of SoLoud.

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

#include <math.h>
#include <string.h>
#include <new>

#include "soloud_disc.h"
#include "soloud_audiosource.h"

namespace SoLoud
{
	namespace
	{
		// How far past the last point the disc goes on at the speed the
		// finger had, in seconds: points that come late by less are not
		// heard, and all are waited for that much less. More, and a finger
		// that stops or turns is overtaken.
		const double ADVANCE = 0.008;
		// The most the disc waits for the points.
		const double MAX_DELAY = 0.15;
		// Two points further apart than this are a finger that rested on the
		// first, not one that went slowly from it to the second: the screen
		// says nothing of a finger that stays where it is.
		const double REST = 0.06;
		// Points that come from the same screen are not this far off its
		// clock: these are timed by another one.
		const double OTHER_CLOCK = 0.5;
		// Points closer than this are one: a mouse can send 1000 a second.
		const double MIN_STEP = 0.0015;
		// And these are at the same time.
		const double SAME_TIME = 1e-6;
		// How long the longest wait for a point lately takes to be forgotten.
		const double AGE_TIME = 1.5;
		// The spring, in 1/s: how fast the disc follows the finger. A slow
		// finger moves by a few pixels at a time, and what the screen adds to
		// them is a larger part of its speed: the disc follows it more
		// softly.
		const double MIN_RATE = 60;
		const double RATE_FOR_SPEED = 180;
		const double MAX_RATE = 180;
		// How long the speed the rate depends on takes to be forgotten, so
		// that the rate does not change at each turn of the finger.
		const double PEAK_TIME = 0.12;
		// What the clock of the finger can gain or lose on the real one, to
		// come to the delay the points need without a jump.
		const double SLEW = 0.3;
		// Seconds the level takes from silence to full.
		const double LEVEL_TIME = 0.01;
		// The time over which the speed of a finger that leaves is measured.
		const double THROW_TIME = 0.02;
		// How far the disc can be from the place the finger left it at to be
		// let go, in seconds of the sound, for each 1 of its speed.
		const double BEHIND = 0.03;
		// The most a disc that is further away goes on for, in seconds.
		const double LONGEST_WAY = 0.25;
		// The disc stands still below this speed.
		const double STILL = 0.001;
		// Samples moved at once: the speed changes evenly over them.
		const unsigned int SLICE = 64;
		// How far outside of the sound a disc without a finger waits, in
		// frames: where nothing of it is heard.
		const double OUTSIDE = 4;

		double limit(double aValue, double aMin, double aMax)
		{
			return aValue < aMin ? aMin : aValue > aMax ? aMax : aValue;
		}

		// aValue in the region from aStart to aEnd, gone round as often as it
		// takes.
		double around(double aValue, double aStart, double aEnd)
		{
			const double length = aEnd - aStart;
			const double from = aValue - aStart;
			const double inside = from - floor(from / length) * length;
			// Rounded, a value just below 0 comes out as the length.
			return inside < length ? aStart + inside : aStart;
		}

		// Reads aCount frames in the order the voice plays them forwards,
		// from aFirst on: a loop goes on at its other end, which aInLoop
		// says for the frames before the region (a voice that has not
		// reached it yet plays what comes before). Silence where there are
		// none.
		void readWindow(AudioSourceInstance *aVoice, const DiscSound &aSound, bool aInLoop,
			double aFirst, unsigned int aCount, float *aWindow)
		{
			const unsigned int stride = Disc::WINDOW;
			unsigned int done = 0;
			while (done < aCount)
			{
				const double frame = aFirst + done;
				double from = frame;
				double left;
				bool silence = false;
				if (aSound.mLoops)
				{
					if (aInLoop || frame >= aSound.mLoopEnd || frame < 0)
						from = around(frame, aSound.mLoopStart, aSound.mLoopEnd);
					left = aSound.mLoopEnd - from;
					if (!aInLoop && frame < 0 && left > -frame)
						left = -frame;
				}
				else
				{
					silence = frame < 0 || frame >= aSound.mFrames;
					left = frame < 0 ? -frame
						: silence ? (double)aCount : aSound.mFrames - frame;
				}
				unsigned int count = aCount - done;
				if (left < (double)count)
					count = left < 1 ? 1 : (unsigned int)left;
				unsigned int read = 0;
				if (!silence)
					read = aVoice->readFrames((uint64_t)from, aWindow + done, count, stride);
				if (read < count)
				{
					for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
						memset(aWindow + (size_t)ch * stride + done + read, 0,
							sizeof(float) * (count - read));
				}
				done += count;
			}
		}

		// Between b and c, aPart of the way.
		float cubic(float aPart, float a, float b, float c, float d)
		{
			return b + 0.5f * aPart * (c - a + aPart * (2.0f * a - 5.0f * b + 4.0f * c - d +
				aPart * (3.0f * (b - c) + d - a)));
		}
	}

	Disc::Disc()
	{
		memset(&mState, 0, sizeof(mState));
		memset(mPoints, 0, sizeof(mPoints));
		mHeld = false;
		mShift = 0;
		mCount = 0;
		mKept = NULL;
		mKeptRoom = 0;
		mKeptFirst = 0;
		mKeptCount = 0;
	}

	Disc::~Disc()
	{
		delete[] mKept;
	}

	result Disc::init(unsigned int aKept)
	{
		delete[] mKept;
		mKept = aKept > 0 ? new (std::nothrow) State[aKept] : NULL;
		mKeptRoom = mKept != NULL ? aKept : 0;
		mKeptFirst = 0;
		mKeptCount = 0;
		return mKeptRoom == aKept ? SO_NO_ERROR : OUT_OF_MEMORY;
	}

	double Disc::grab(double aAt, double aSpeed)
	{
		if (!isActive())
		{
			// The clock goes on, so that no two states have the same time. So
			// does what is known of how the points come.
			const State before = mState;
			memset(&mState, 0, sizeof(mState));
			mState.mPhase = HELD;
			mState.mClock = before.mClock;
			mState.mAge = before.mAge;
			mState.mStep = before.mStep > 0 ? before.mStep : 1.0 / 60;
			mState.mAt = aAt;
			mState.mSpeed = limit(aSpeed, -MAX_SPEED, MAX_SPEED);
			mState.mLevel = aSpeed != 0 ? 1 : 0;
			mState.mHeard = aSpeed != 0;
			mState.mPeak = fabs(mState.mSpeed);
			mCount = 0;
			mKeptCount = 0;
		}
		// The place at which the spring stops it without a way back.
		const double stop = mState.mAt - mState.mTurns + mState.mSpeed / rate();
		add(GRAB, -HUGE_VAL, stop);
		mHeld = true;
		mShift = 0;
		return stop;
	}

	void Disc::moveTo(double aAt, double aWhen)
	{
		if (!mHeld)
			return;
		add(MOVE, aWhen == aWhen ? aWhen : mState.mClock, aAt + mShift);
	}

	void Disc::letGo(double aInertia)
	{
		if (!mHeld)
			return;
		add(LET_GO, 0, aInertia);
		mHeld = false;
	}

	void Disc::jump(double aAt)
	{
		mState.mTurns = mState.mAt - aAt;
	}

	void Disc::add(int aKind, double aWhen, double aAt)
	{
		// Those the mixer has not seen. They pile up while it does not run.
		const unsigned int waiting = mCount - mState.mNext;
		if (aKind == MOVE && waiting > 0)
		{
			Point &last = mPoints[(mCount - 1) % POINTS];
			if (last.mKind == MOVE &&
				(aWhen - last.mWhen < MIN_STEP || waiting >= POINTS / 2))
			{
				if (aWhen > last.mWhen)
					last.mWhen = aWhen;
				last.mAt = aAt;
				return;
			}
		}
		// Once the queue has gone round, the oldest are lost. Never those of
		// this touch: they have become one before.
		Point &point = mPoints[mCount % POINTS];
		point.mKind = aKind;
		point.mCame = mState.mClock;
		point.mSince = aWhen;
		point.mWhen = aWhen;
		point.mAt = aAt;
		mCount++;
	}

	double Disc::delay() const
	{
		return limit(mState.mAge - ADVANCE, 0, MAX_DELAY);
	}

	double Disc::rate() const
	{
		return limit(MIN_RATE + RATE_FOR_SPEED * mState.mPeak, MIN_RATE, MAX_RATE);
	}

	void Disc::see(const Point &aPoint, unsigned int aNumber)
	{
		State &s = mState;
		if (aPoint.mKind == GRAB)
		{
			s.mPhase = HELD;
			s.mAt -= s.mTurns;
			s.mTurns = 0;
			s.mFirst = aNumber;
			s.mLast = aNumber;
			s.mStill = false;
			return;
		}
		if (s.mPhase != HELD)
			return;
		if (aPoint.mKind == LET_GO)
		{
			s.mPhase = LEFT;
			s.mMotor = fingerSpeed();
			s.mInertia = aPoint.mAt;
			return;
		}

		const double when = aPoint.mWhen;
		const double offset = s.mClock - when;
		const Point &before = point(s.mLast);
		const bool atEnd = s.mStill || !s.mOffsetKnown || s.mFinger >= before.mWhen + ADVANCE;
		const bool otherClock = !s.mOffsetKnown || fabs(offset - s.mOffset) > OTHER_CLOCK;
		if (otherClock || offset < s.mOffset)
			s.mOffset = offset;
		else
			// The clocks may not run alike.
			s.mOffset += (offset - s.mOffset) * 0.005;
		s.mOffsetKnown = true;

		const double gap = when - before.mWhen;
		if (!otherClock && gap > 0 && gap < REST)
		{
			if (gap < 2.5 * s.mStep)
			{
				const double age = s.mClock - s.mOffset - before.mWhen;
				if (age > s.mAge)
					s.mAge = age;
				else
					s.mAge += (age - s.mAge) * (1 - exp(-gap / AGE_TIME));
			}
			s.mStep += (gap - s.mStep) * 0.2;
		}
		// At the end of the line the disc waits: the finger's clock can go to
		// any time. On another clock it has to.
		const double finger = s.mClock - s.mOffset - delay();
		if (otherClock || (atEnd && finger > s.mFinger))
			s.mFinger = finger;
		s.mLast = aNumber;
		s.mStill = false;
	}

	void Disc::seePoints()
	{
		State &s = mState;
		if (mCount - s.mNext > POINTS)
			s.mNext = mCount - POINTS;
		while (s.mNext != mCount && point(s.mNext).mCame <= s.mClock)
		{
			const unsigned int number = s.mNext;
			s.mNext++;
			see(point(number), number);
		}
	}

	// When the finger set off from the point before this one.
	double Disc::lineStart(unsigned int aNumber) const
	{
		const double from = point(aNumber - 1).mWhen;
		const double to = point(aNumber).mSince;
		const double gap = to - from;
		return gap > SAME_TIME && gap < REST ? from : to - mState.mStep;
	}

	// Where the finger was at aFinger on its clock, and how fast it went.
	double Disc::line(double aFinger, double &aSpeed) const
	{
		const State &s = mState;
		const Point &last = point(s.mLast);
		aSpeed = 0;
		// Those older than the queue are not there any more.
		const unsigned int first = s.mLast - s.mFirst < POINTS / 2 ? s.mFirst : s.mLast - POINTS / 2;
		if (s.mLast == first)
			return last.mAt;
		if (aFinger >= last.mWhen)
		{
			const double speed = (last.mAt - point(s.mLast - 1).mAt) / (last.mWhen - lineStart(s.mLast));
			const double past = aFinger - last.mWhen;
			if (past < ADVANCE)
				aSpeed = speed;
			return last.mAt + speed * (past < ADVANCE ? past : ADVANCE);
		}
		unsigned int i;
		for (i = s.mLast; i != first; i--)
		{
			const Point &from = point(i - 1);
			const Point &to = point(i);
			const double start = lineStart(i);
			if (aFinger >= start)
			{
				aSpeed = (to.mAt - from.mAt) / (to.mWhen - start);
				return from.mAt + aSpeed * (aFinger - start);
			}
			if (aFinger >= from.mWhen)
				return from.mAt;
		}
		return point(first).mAt;
	}

	// How fast the finger goes as it leaves the disc.
	double Disc::fingerSpeed() const
	{
		const State &s = mState;
		if (s.mLast == s.mFirst)
			return 0;
		// Nothing came for longer than usual: it rested before it left.
		if (s.mClock - s.mOffset - point(s.mLast).mWhen > s.mAge + s.mStep)
			return 0;
		double time = 0;
		double way = 0;
		unsigned int i;
		for (i = s.mLast; i != s.mFirst && time < THROW_TIME && s.mLast - i < POINTS / 2; i--)
		{
			const double start = lineStart(i);
			time += point(i).mWhen - start;
			way += point(i).mAt - point(i - 1).mAt;
			if (start != point(i - 1).mWhen)
				break;
		}
		return time > 0 ? limit(way / time, -MAX_SPEED, MAX_SPEED) : 0;
	}

	// Whether the disc is where the finger left it, but for what it is always
	// behind. It can be far from there, when the points came all at once: then
	// it gets some time to go there.
	bool Disc::hasArrived() const
	{
		const State &s = mState;
		if (s.mLast == s.mFirst)
			return true;
		const double since = s.mFinger - point(s.mLast).mWhen;
		double speed;
		return since > LONGEST_WAY || (since >= 0 &&
			fabs(line(s.mFinger, speed) - s.mAt) <= BEHIND * (fabs(s.mMotor) + 1));
	}

	// Moves the disc after the finger for aTime seconds. Returns the speed it
	// had before.
	double Disc::follow(double aTime)
	{
		State &s = mState;
		const double before = s.mSpeed;
		const Point &last = point(s.mLast);
		const double wanted = s.mClock + aTime - s.mOffset - delay();
		const bool atEnd = !s.mOffsetKnown || s.mFinger >= last.mWhen + ADVANCE;
		if (atEnd || wanted - s.mFinger > MAX_DELAY)
		{
			if (wanted > s.mFinger)
				s.mFinger = wanted;
		}
		else
		{
			s.mFinger += aTime + limit(wanted - s.mFinger - aTime, -SLEW * aTime, SLEW * aTime);
		}
		if (s.mStill)
			return before;

		double speed;
		const double to = line(s.mFinger, speed);
		s.mPeak *= exp(-aTime / PEAK_TIME);
		if (fabs(speed) > s.mPeak)
			s.mPeak = fabs(speed);

		// A spring with the damping that stops it soonest without going past.
		const double w = rate();
		s.mSpeed = limit((before - w * (before + w * (s.mAt - to)) * aTime) * exp(-w * aTime),
			-MAX_SPEED, MAX_SPEED);
		s.mAt += (before + s.mSpeed) * 0.5 * aTime;

		// It stands still, and nothing of it is heard: it goes where the
		// finger is, if it went on for a moment longer.
		if (atEnd && s.mLevel == 0 && fabs(s.mSpeed) < STILL)
		{
			s.mSpeed = 0;
			s.mAt = last.mAt;
			s.mStill = true;
		}
		return before;
	}

	// Moves the disc without a finger for aTime seconds. Returns the speed it
	// had before, and in aDone whether it has the one of the voice now.
	double Disc::spin(double aTime, double aVoiceSpeed, bool &aDone)
	{
		State &s = mState;
		const double before = s.mSpeed;
		// The motor changes its speed evenly. The disc goes from the speed it
		// had under the finger to the one of the motor in a moment.
		const double most = s.mInertia > 0 ? aTime / s.mInertia : HUGE_VAL;
		if (fabs(aVoiceSpeed - s.mMotor) <= most)
			s.mMotor = aVoiceSpeed;
		else
			s.mMotor += aVoiceSpeed > s.mMotor ? most : -most;
		s.mSpeed += (s.mMotor - s.mSpeed) * (1 - exp(-MAX_RATE * aTime));
		aDone = s.mMotor == aVoiceSpeed && fabs(s.mSpeed - aVoiceSpeed) < STILL;
		if (aDone)
			s.mSpeed = aVoiceSpeed;
		s.mAt += (before + s.mSpeed) * 0.5 * aTime;
		return before;
	}

	double Disc::place(const DiscSound &aSound) const
	{
		return (mState.mAt - mState.mTurns) * aSound.mSamplerate;
	}

	unsigned int Disc::takeWraps()
	{
		const unsigned int wraps = mState.mWraps;
		mState.mWraps = 0;
		return wraps;
	}

	// Of a sound that loops, the place is always in it. The voice goes from
	// what comes before the region into it, and does not leave it again.
	void Disc::wrap(const DiscSound &aSound, bool aWasInLoop)
	{
		const double at = place(aSound);
		if (at >= (aWasInLoop ? aSound.mLoopStart : 0) && at < aSound.mLoopEnd)
		{
			if (at >= aSound.mLoopStart + aSound.mLoopFade && at <= aSound.mLoopEnd - aSound.mLoopFade)
				mState.mFades = true;
			return;
		}
		const double in = around(at, aSound.mLoopStart, aSound.mLoopEnd);
		mState.mTurns += (at - in) / aSound.mSamplerate;
		mState.mWraps++;
	}

	double Disc::wait(double aTime, double aLongest)
	{
		mState.mWaited += aTime;
		if (mState.mWaited <= aLongest)
			return 0;
		const double waited = mState.mWaited;
		mState.mWaited = 0;
		return waited;
	}

	// Nothing is heard of the disc: it is where the finger is, and waits there
	// for the next point.
	void Disc::settle()
	{
		State &s = mState;
		if (s.mPhase != FREE)
		{
			s.mAt = point(s.mLast).mAt;
			s.mFirst = s.mLast;
		}
		// How the points come while nothing is mixed says nothing of how they
		// come after it.
		s.mOffsetKnown = false;
		s.mSpeed = 0;
		s.mPeak = 0;
		s.mLevel = 0;
		s.mStill = false;
	}

	bool Disc::skip(const DiscSound &aSound, double aTime)
	{
		State &s = mState;
		seePoints();
		s.mClock += aTime;
		s.mFades = s.mFades || aSound.mFadesIn;
		s.mHeard = false;
		const bool inLoop = place(aSound) >= aSound.mLoopStart;
		settle();
		if (aSound.mLoops)
			wrap(aSound, inLoop);
		return s.mPhase != HELD;
	}

	bool Disc::render(AudioSourceInstance *aVoice, const DiscSound &aSound, double aVoiceSpeed,
		float *aOutput, unsigned int aSamples, unsigned int aStride, float *aWindow,
		double aSamplerate)
	{
		State &s = mState;
		seePoints();
		// The finger may have moved for long before the first sample.
		if (!s.mHeard)
			settle();
		s.mHeard = true;
		s.mWaited = 0;
		s.mFades = s.mFades || aSound.mFadesIn;
		const double sample = 1 / aSamplerate;
		// Until a point tells, the points come 60 times a second, and wait for
		// the next block to be seen.
		const double most = s.mStep + aSamples * sample;
		if ((!s.mOffsetKnown || s.mAge <= 0) && s.mAge < most)
			s.mAge = most;
		bool done = false;
		bool over = false;
		unsigned int made = 0;
		unsigned int slice = SLICE;
		while (made < aSamples && !over)
		{
			if (s.mPhase == LEFT && hasArrived())
			{
				s.mPhase = FREE;
				// Without inertia it has the speed of the voice at once.
				if (s.mInertia <= 0)
					s.mSpeed = aVoiceSpeed;
			}
			const State before = s;
			const unsigned int count = aSamples - made < slice ? aSamples - made : slice;
			const double time = count * sample;
			const double speed = s.mPhase == FREE ? spin(time, aVoiceSpeed, done) : follow(time);
			s.mClock += time;
			moveLevel(time, s.mPhase == FREE ? fabs(aVoiceSpeed) : 1);

			// The place of the sample k is at + k * (step + k * more).
			const double at = (before.mAt - before.mTurns) * aSound.mSamplerate;
			const double step = speed * aSound.mSamplerate * sample;
			const double more = (s.mSpeed - speed) * aSound.mSamplerate * sample / (2 * count);
			const double to = at + count * (step + count * more);
			const bool inLoop = aSound.mLoops && at >= aSound.mLoopStart;
			// It goes round among these samples.
			if (aSound.mLoops && (to >= aSound.mLoopEnd || (inLoop && to < aSound.mLoopStart)))
				s.mFades = true;

			bool heard = aOutput != NULL && (before.mLevel != 0 || s.mLevel != 0);
			if (heard)
			{
				// From half a sample before the first one (see play()) to the
				// first one of the next slice.
				const double from = at - 0.5 * (step - 0.5 * more);
				double low = from < to ? from : to;
				double high = from < to ? to : from;
				if (step * (step + 2 * count * more) < 0)
				{
					// It turns back among these samples.
					const double turn = at - step * step / (4 * more);
					low = turn < low ? turn : low;
					high = turn > high ? turn : high;
				}
				// Those that the curve through the frames needs around it, and
				// one more on each side for what is rounded.
				const double first = floor(low) - 2;
				const double frames = floor(high) + 4 - first;
				if (frames <= (double)WINDOW)
				{
					readWindow(aVoice, aSound, inLoop, first, (unsigned int)frames, aWindow);
					play(aVoice->mChannels, aSound, inLoop, aVoiceSpeed < 0, at - first, step, more, first,
						before.mLevel, aOutput + made, count, aStride, aWindow, (unsigned int)frames);
				}
				else if (count > 1)
				{
					// Too fast for the window: again, fewer samples at once.
					s = before;
					slice = count / 2;
					continue;
				}
				else
					heard = false;
			}
			if (aOutput != NULL && !heard)
			{
				for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
					memset(aOutput + (size_t)ch * aStride + made, 0, sizeof(float) * count);
			}
			made += count;

			if (aSound.mLoops)
				wrap(aSound, inLoop);
			else if (s.mPhase == FREE)
			{
				// Nothing is heard out there: it waits at the edge to come
				// back in, or the sound is over.
				const double now = place(aSound);
				const double edge = limit(now, -OUTSIDE, aSound.mFrames + OUTSIDE);
				if (now != edge)
				{
					s.mTurns += (now - edge) / aSound.mSamplerate;
					over = now > edge ? aVoiceSpeed > 0 && s.mMotor >= 0
						: aVoiceSpeed < 0 && s.mMotor <= 0;
				}
			}
		}
		if (aOutput != NULL && made < aSamples)
		{
			for (unsigned int ch = 0; ch < aVoice->mChannels; ch++)
				memset(aOutput + (size_t)ch * aStride + made, 0, sizeof(float) * (aSamples - made));
		}
		return over || (s.mPhase == FREE && done && s.mLevel == 1);
	}

	// The sound fades out as the disc stops, and turns back at full level when
	// it does it fast. It is full from the slowest speed a voice plays at on,
	// or from the one of this voice, if it is slower.
	void Disc::moveLevel(double aTime, double aVoiceSpeed)
	{
		const double speed = fabs(mState.mSpeed);
		const double full = aVoiceSpeed < AudioSourceInstance::MIN_PLAY_SPEED
			? aVoiceSpeed : (double)AudioSourceInstance::MIN_PLAY_SPEED;
		const double level = speed >= full ? 1 : speed < STILL ? 0 : speed / full;
		const double most = aTime / LEVEL_TIME;
		if (fabs(level - mState.mLevel) <= most)
			mState.mLevel = level;
		else
			mState.mLevel += level > mState.mLevel ? most : -most;
	}

	// Plays aCount samples, the sample k from aAt + k * (aStep + k * aMore),
	// counted in the aFrames frames of aWindow, whose first one is aFirst. The
	// level goes from aLevel to the one of the disc. aBackwards: the voice is
	// one that plays backwards by itself.
	void Disc::play(unsigned int aChannels, const DiscSound &aSound, bool aInLoop, bool aBackwards,
		double aAt, double aStep, double aMore, double aFirst, double aLevel,
		float *aOutput, unsigned int aCount, unsigned int aStride, const float *aWindow,
		unsigned int aFrames) const
	{
		unsigned int whole[SLICE];
		float part[SLICE];
		float gain[SLICE];
		// From one frame a sample on, a sample is more and more the mean of the
		// frames around it, up to half way to the samples next to it: taken
		// from one place among them, what is above the range of the output
		// would become noise in it.
		float mean[SLICE];
		double width[SLICE];
		unsigned int edge[SLICE + 1];
		double rest[SLICE + 1];
		bool means = false;
		unsigned int k;
		double previous = 0;
		for (k = 0; k <= aCount; k++)
		{
			const double i = k - 0.5;
			const double x = aAt + i * (aStep + i * aMore);
			edge[k] = (unsigned int)x;
			rest[k] = x - edge[k];
			if (k > 0)
			{
				width[k - 1] = x - previous;
				mean[k - 1] = (float)limit(fabs(width[k - 1]) - 1, 0, 1);
				means = means || mean[k - 1] > 0;
			}
			previous = x;
		}
		for (k = 0; k < aCount; k++)
		{
			const double place = aAt + k * (aStep + k * aMore);
			whole[k] = (unsigned int)place;
			part[k] = (float)(place - whole[k]);
			gain[k] = (float)(aLevel + (mState.mLevel - aLevel) * (k + 1) / aCount);
			if (aSound.mLoopFade > 0)
			{
				double x = aFirst + place;
				if (aInLoop || x < 0 || x >= aSound.mLoopEnd)
					x = around(x, aSound.mLoopStart, aSound.mLoopEnd);
				double toEdge = mState.mFades || !aBackwards ? aSound.mLoopEnd - x : HUGE_VAL;
				if ((mState.mFades || aBackwards) && x >= aSound.mLoopStart && x - aSound.mLoopStart + 1 < toEdge)
					toEdge = x - aSound.mLoopStart + 1;
				if (toEdge < aSound.mLoopFade + 1)
					gain[k] *= (float)(toEdge / (aSound.mLoopFade + 1));
			}
		}
		for (unsigned int ch = 0; ch < aChannels; ch++)
		{
			const float *in = aWindow + (size_t)ch * WINDOW;
			float *out = aOutput + (size_t)ch * aStride;
			// The area under the frames, joined by straight lines, up to each
			// of them.
			double area[WINDOW];
			if (means)
			{
				area[0] = 0;
				for (k = 1; k < aFrames; k++)
					area[k] = area[k - 1] + 0.5 * ((double)in[k - 1] + (double)in[k]);
			}
			for (k = 0; k < aCount; k++)
			{
				const float *f = in + whole[k];
				float value = mean[k] < 1 ? cubic(part[k], f[-1], f[0], f[1], f[2]) : 0.0f;
				if (mean[k] > 0)
				{
					const float *e = in + edge[k];
					const float *g = in + edge[k + 1];
					const double p = rest[k];
					const double q = rest[k + 1];
					const double from = area[edge[k]] + p * (e[0] + 0.5 * p * ((double)e[1] - e[0]));
					const double to = area[edge[k + 1]] + q * (g[0] + 0.5 * q * ((double)g[1] - g[0]));
					value += mean[k] * ((float)((to - from) / width[k]) - value);
				}
				out[k] = value * gain[k];
			}
		}
	}

	double Disc::keep()
	{
		const double now = mState.mClock + mState.mWaited;
		if (mKeptRoom == 0)
			return now;
		if (mKeptCount > 0)
		{
			const State &last = mKept[(mKeptFirst + mKeptCount - 1) % mKeptRoom];
			if (last.mClock + last.mWaited == now)
				mKeptCount--;
		}
		if (mKeptCount == mKeptRoom)
		{
			mKeptFirst = (mKeptFirst + 1) % mKeptRoom;
			mKeptCount--;
		}
		mKept[(mKeptFirst + mKeptCount) % mKeptRoom] = mState;
		mKeptCount++;
		return now;
	}

	bool Disc::restore(double aTime)
	{
		unsigned int i;
		for (i = mKeptCount; i > 0; i--)
		{
			const State &kept = mKept[(mKeptFirst + i - 1) % mKeptRoom];
			if (kept.mClock + kept.mWaited == aTime)
			{
				mState = kept;
				mKeptCount = i;
				return true;
			}
		}
		return false;
	}
};
