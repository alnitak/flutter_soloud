/*
* SoLoud audio engine
*
* Where the sounds of the clocked plays go on the engine's clock (flutter_soloud:
* playClocked(), play3dClocked() and the clocked pushes of the real-time streams).
*
* The caller gives the time of every sound on a clock of its own. The first sound
* sets an anchor between that clock and the engine's, which counts the samples
* that the output device has taken. The others go as far from the first as their
* times are from its own, so they are as far apart as they were played, to the
* sample, whenever their calls come.
*
* A sound can wait for its place, but not go back to it. So the anchor leaves some
* room: a call that comes later than the first one did, counted from the time of
* its sound, still finds its place ahead, if it is not later than that room. Three
* things take the room away, and the anchor gives it back by moving, as little as
* it can, since the sounds it moves are not where they were played:
*
* - The clock of a device is not the system's: it gains or loses some tens of parts
*   per million on it, a buffer in a quarter of an hour, and stands still when the
*   system does not feed it in time. The anchor follows it, in steps too small to
*   hear. Only as far as the calls bear it out: the clock of the caller may be the
*   engine's, and then there is nothing to follow.
* - The device gets further ahead of the time than it was known to, as at its first
*   start. A sound that comes late although its call does not tells of it, and the
*   anchor moves by what that sound needs. The same for a caller whose clock has
*   stood still, as one that counts the ticks of a timer that has skipped some:
*   from then on all its calls are late, and by at least as much.
* - The caller is more irregular than the room allows, as a game that plays at each
*   frame what has happened since the one before. The room grows up to a buffer.
*
* Without what the backend tells of its device, the anchor stays where the first
* sound put it, and what comes late starts at once.
*/

#ifndef SOLOUD_CLOCKED_ANCHOR_H
#define SOLOUD_CLOCKED_ANCHOR_H

#include <algorithm>
#include <cmath>
#include <limits>

namespace SoLoud
{
	// What a backend knows of the clock of its output device.
	struct DeviceClockState
	{
		// The time, in seconds of a clock that runs evenly, from any moment.
		double mNow = 0;
		// How many samples ahead of the time the device is about to get. One
		// that starts takes at once what fills its own buffers. 0 when it runs
		// already, or when nothing is known of its starts.
		unsigned int mFill = 0;
		// How many samples the device has gained on the time, from any moment:
		// less than before if it has lost some.
		long long mGained = 0;
		// How many samples the device takes in one go: its own period can be
		// longer than the one it was asked for. 0 when it is not known.
		unsigned int mAtOnce = 0;
	};

	class ClockedAnchor
	{
	public:
		// A clocked play.
		struct Call
		{
			// When the sound is played on the clock of the caller, in seconds.
			double mSoundTime;
			// The next sample that the engine mixes: the first that a sound can
			// start on.
			long long mNext;
			// The samples per second and per buffer of the engine.
			unsigned int mRate;
			unsigned int mBuffer;
			// How many times the engine's clock has stood still
			// (Soloud::mClockJumps).
			unsigned int mJumps;
			// Of the output device, or NULL.
			const DeviceClockState *mDevice;
		};

		// The next sound sets the anchor.
		void reset()
		{
			mSet = false;
			mLastTime = 0;
		}

		// How many samples the sound of aCall waits, from aCall.mNext on.
		long long delay(const Call &aCall)
		{
			const bool restarted = aCall.mSoundTime < mLastTime - 0.001;
			const bool jumped = aCall.mJumps != mJumps;
			mLastTime = aCall.mSoundTime;
			mJumps = aCall.mJumps;
			if (!mSet || restarted || jumped)
				return set(aCall);

			// An offset out of the range of long long (or a NaN) is a jump like
			// any other; converting it is undefined.
			const double offset = floor((aCall.mSoundTime - mTime) * aCall.mRate + 0.5);
			if (!(offset > -1e15 && offset < 1e15))
				return set(aCall);
			long long wait = mSample + (long long)offset - aCall.mNext;
			// The clock of the caller has jumped (the app was paused): anchor it
			// again, instead of delaying the sound by an absurd amount.
			if (wait < -2 * (long long)aCall.mRate || wait > 2 * (long long)aCall.mRate)
				return set(aCall);

			if (aCall.mDevice != NULL && mMeasured)
			{
				// How much later than the one that set the anchor this call
				// comes, in samples, counted from the time of its sound.
				const double late = (aCall.mDevice->mNow - mCalled) * aCall.mRate - offset;
				wait += follow(aCall, late);
				learnHabit(aCall, late);
				if (wait < 0)
					wait += makeRoom(aCall, late, -wait);
			}
			// Its place is in the past: as soon as possible.
			return std::max(wait, 0LL);
		}

	private:
		long long set(const Call &aCall)
		{
			// Two buffers: what the engine has mixed gets ahead of the time by a
			// buffer at once, so at the end of the present one there may be only
			// one left, which is the room.
			long long lead = 2 * (long long)aCall.mBuffer;
			mRoom = aCall.mBuffer;
			mTime = aCall.mSoundTime;
			mMeasured = aCall.mDevice != NULL;
			if (mMeasured)
			{
				const DeviceClockState &device = *aCall.mDevice;
				if (device.mFill > 0)
				{
					// The device starts, and the engine gets ahead by all that.
					// Here the room is what the caller has needed so far, as
					// there is nothing else that the first sound can do without.
					if (mNeeded == 0)
						mNeeded = aCall.mRate / 100;
					mNeeded = std::min(mNeeded, (long long)aCall.mBuffer);
					lead = std::max(lead, (long long)device.mFill + mNeeded);
					mRoom = std::min(mRoom, lead - (long long)device.mFill);
				}
				mCalled = mLastCall = mHabitSince = device.mNow;
				mFollowed = device.mGained;
				mAdvanced = 0;
				mHabit = mLeast = 0;
				mCalls = 0;
			}
			mSample = aCall.mNext + lead;
			mSet = true;
			return lead;
		}

		// Moves the anchor with the clock of the device. Returns by how much.
		long long follow(const Call &aCall, double aLate)
		{
			const DeviceClockState &device = *aCall.mDevice;
			const double most = (device.mNow - mLastCall) * aCall.mRate * FOLLOW_RATIO;
			mLastCall = device.mNow;

			const double behind = (double)(device.mGained - mFollowed);
			const double slack = aCall.mRate * MARGIN;
			double step = 0;
			if (behind > slack)
				step = std::min(behind - slack, most);
			else if (behind < -slack)
				step = std::max(behind + slack, -most);
			// This call has as much less room than the one that set the anchor.
			const double less = behind + aLate;
			step = step > 0 ? std::min(step, std::max(less, 0.0))
							: std::max(step, std::min(less, 0.0));
			long long move = (long long)step;
			mFollowed += move;
			// The sounds that came late have moved the anchor for that already.
			if (device.mNow - mAdvancedAt > ADVANCE_SECONDS)
				mAdvanced = 0;
			if (move > 0 && mAdvanced > 0)
			{
				const long long done = std::min(move, mAdvanced);
				mAdvanced -= done;
				move -= done;
			}
			mSample += move;
			return move;
		}

		// Keeps how late the calls are at the least: the last ones, and the ones
		// before them.
		void learnHabit(const Call &aCall, double aLate)
		{
			mLeast = mCalls == 0 ? aLate : std::min(mLeast, aLate);
			if (++mCalls >= HABIT_CALLS && aCall.mDevice->mNow - mHabitSince >= HABIT_SECONDS)
			{
				mHabit = mLeast;
				mHabitSince = aCall.mDevice->mNow;
				mCalls = 0;
			}
		}

		// The sound of aCall is aMissing samples late. Moves the anchor, if that is
		// not for the lateness of this call alone. Returns by how much.
		long long makeRoom(const Call &aCall, double aLate, long long aMissing)
		{
			// By how much all the calls of late have been later than the first.
			const double usual = std::max(mCalls == 0 ? mHabit : std::min(mHabit, mLeast), 0.0);
			if (usual > (double)(mRoom + aCall.mBuffer))
			{
				// Not a call has been in time since: the clock of the caller has
				// stood still for that long.
				const long long stood = (long long)usual;
				mSample += stood;
				forgive(aCall, stood);
				if (stood >= aMissing)
					return stood;
				return stood + makeRoom(aCall, aLate - (double)stood, aMissing - stood);
			}

			// The room should have been enough for a call as late as this one is on
			// top of that: at least the difference has been taken by the device, or
			// lost by the clock of the caller.
			const long long missing = aMissing + (long long)(aCall.mRate * MARGIN);
			const double lost = (double)(mRoom + aMissing) - (aLate - usual);
			long long move = std::min(missing, (long long)std::max(lost, 0.0));
			if (move > 0)
			{
				const long long callers = std::min(move, (long long)usual);
				forgive(aCall, callers);
				mAdvanced += move - callers;
				mAdvancedAt = aCall.mDevice->mNow;
			}
			if (move < missing && mRoom < (long long)aCall.mBuffer)
			{
				const long long more = std::min(std::min(missing - move, (long long)(aCall.mRate * GROWTH)),
												(long long)aCall.mBuffer - mRoom);
				mRoom += more;
				mNeeded = std::max(mNeeded, mRoom);
				move += more;
			}
			mSample += move;
			return move;
		}

		// The anchor has moved by the aSamples that the clock of the caller has
		// lost: the calls are not late by them any more.
		void forgive(const Call &aCall, long long aSamples)
		{
			mCalled += (double)aSamples / aCall.mRate;
			mHabit -= (double)aSamples;
			mLeast -= (double)aSamples;
		}

		// What a measure can be off by, in seconds: the anchor does not follow
		// less than that, and leaves as much to a sound that was late.
		static constexpr double MARGIN = 0.001;
		// The anchor follows the device by at the most this much of the time
		// between two calls: the change of a rhythm that is not heard.
		static constexpr double FOLLOW_RATIO = 0.02;
		// How much the room grows for a call that is later than it allows, in
		// seconds: a caller that was held up once does not need more for good.
		static constexpr double GROWTH = 0.005;
		// How long the backend takes to measure what a late sound has told of, and
		// the anchor to follow it, in seconds.
		static constexpr double ADVANCE_SECONDS = 15;
		// How many calls, and in how long, tell what is usual.
		static constexpr int HABIT_CALLS = 4;
		static constexpr double HABIT_SECONDS = 1;

		bool mSet = false;
		// The anchor: a time of the caller's clock, and its sample.
		double mTime = 0;
		long long mSample = 0;
		// The time of the last sound, and how many times the engine's clock had
		// stood still by then.
		double mLastTime = 0;
		unsigned int mJumps = 0;
		// Whether the device was known then. If so:
		bool mMeasured = false;
		// When the sound that set the anchor was played, and the last one.
		double mCalled = 0;
		double mLastCall = 0;
		// What the device had gained when the anchor followed it last.
		long long mFollowed = 0;
		// By how much late sounds have moved the anchor of late, and when the last
		// of them did.
		long long mAdvanced = 0;
		double mAdvancedAt = 0;
		// How late, in samples, a call can be with this anchor, and how late the
		// calls have been so far, with any.
		long long mRoom = 0;
		long long mNeeded = 0;
		// How late the calls were at the least in the last while, and in the
		// present one, which began then and has had so many calls.
		double mHabit = 0;
		double mLeast = 0;
		double mHabitSince = 0;
		int mCalls = 0;
	};
};

#endif
