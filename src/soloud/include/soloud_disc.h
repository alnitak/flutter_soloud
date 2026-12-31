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

#ifndef SOLOUD_DISC_H
#define SOLOUD_DISC_H

#include <stdint.h>

#include "soloud.h"

namespace SoLoud
{
	class AudioSourceInstance;

	// The frames a scratched voice plays from: all those of its source, and
	// the region it loops, if it does.
	struct DiscSound
	{
		// Frames of the source, and how many it plays in a second at speed 1.
		double mFrames;
		double mSamplerate;
		// The loop region, in frames of the source.
		bool mLoops;
		double mLoopStart;
		double mLoopEnd;
		// Frames of the fade on each side of the wrap, 0 for none, and whether
		// the voice fades in after it: not when it comes to the region for the
		// first time.
		double mLoopFade;
		bool mFadesIn;
	};

	// A record under a finger: it moves a voice through its source while the
	// app scratches it, and until the voice plays at its own speed again.
	//
	// The app says where the finger is some 60 or 120 times a second. Played
	// as they come, these points would be heard: the speed is the pitch, and
	// the points come unevenly, in steps, and with the noise of the touch
	// screen. So the disc goes along the line through the points, at the times
	// the finger was there, as late as the points need to come (see
	// delay()), and follows it as a mass on a damped spring does. It never
	// guesses more than a few milliseconds ahead: a finger that stops or
	// turns back is not overtaken.
	//
	// Positions are in seconds of the sound, as the app counts them: of a
	// sound that loops they go on past the end of the region, and below its
	// start.
	//
	// The points are kept in a queue that only grows, each with the time it
	// came at on the clock of the disc. What the mixer moves is in State, so
	// that a rollback of the render-ahead ring puts it back (see keep()) and
	// sees the same points at the same samples again. Everything is called
	// under the audio mutex; nothing here allocates but init().
	class Disc
	{
	public:
		// The fastest it goes, in either direction.
		static constexpr double MAX_SPEED = 16;
		// The frames of the window render() reads the source through.
		enum { WINDOW = SAMPLE_GRANULARITY };

		Disc();
		~Disc();

		// Makes room for the last aKept states of keep(). No exception leaves
		// it. Returns OUT_OF_MEMORY when the allocation fails.
		result init(unsigned int aKept);

		// Whether the disc moves the voice: from grab() until the voice plays
		// at its own speed again.
		bool isActive() const { return mState.mPhase != IDLE; }

		// The finger lands on the disc, which is at aAt and turns at aSpeed.
		// Returns where it stops the disc: the finger counts from there. A
		// disc that is active already goes on from where it is instead.
		double grab(double aAt, double aSpeed);
		// What the finger counts from is aShift seconds before the place that
		// grab() returned: the finger is on more than one disc, and each goes
		// as far as the others.
		void setShift(double aShift) { mShift = aShift; }
		// The finger is at aAt since aWhen, in seconds of any clock that all
		// the points share: NaN when it is not known.
		void moveTo(double aAt, double aWhen);
		// The finger leaves the disc, which takes aInertia seconds to change
		// its speed by 1 on its way to the one of the voice.
		void letGo(double aInertia);
		// The sound is moved to aAt, in seconds of the source, and with it
		// what is under the finger.
		void jump(double aAt);

		// Renders aSamples samples of the voice at aSamplerate to aOutput (a
		// channel every aStride floats), reading the frames of its source
		// through aWindow (WINDOW floats for each channel), and moves the disc
		// on by them. aVoiceSpeed is the speed of the voice, below 0
		// backwards. With no aOutput the disc moves and nothing is read.
		// Returns true once the voice has its own speed again: the disc has
		// let it go, at place().
		bool render(AudioSourceInstance *aVoice, const DiscSound &aSound, double aVoiceSpeed,
			float *aOutput, unsigned int aSamples, unsigned int aStride, float *aWindow,
			double aSamplerate);
		// aTime seconds are to be mixed. Returns how many have passed without
		// a render(), once they are more than aLongest, and 0 until then.
		double wait(double aTime, double aLongest);
		// These seconds have passed while the voice was not mixed: the disc
		// is where the finger is now, and goes on from there when the voice
		// is mixed again. Without a finger it has nothing to do any more:
		// returns true, as render().
		bool skip(const DiscSound &aSound, double aTime);
		// The voice plays by itself, at once.
		void stop() { mState.mPhase = IDLE; mHeld = false; }

		// Where the disc is, in frames of the source, fractions included. Of
		// a sound that does not loop it may be outside.
		double place(const DiscSound &aSound) const;
		// How many times it went round the loop since the last call.
		unsigned int takeWraps();
		// Whether the voice that goes on from there is one that fades in after
		// a wrap (DiscSound::mFadesIn).
		bool fadesIn() const { return mState.mFades; }

		// Keeps the state the disc has now, for restore() with the time this
		// returns. The oldest one kept is lost when there is no more room.
		double keep();
		// Puts back the state kept with this time. What was kept after it is
		// lost. Returns false when it is not there any more.
		bool restore(double aTime);

	private:
		enum PHASE
		{
			// The voice plays by itself.
			IDLE = 0,
			// The disc follows the finger.
			HELD = 1,
			// The finger has left, and the disc goes to where it was.
			LEFT = 2,
			// The disc goes to the speed of the voice.
			FREE = 3
		};
		enum POINT
		{
			MOVE = 0,
			GRAB = 1,
			LET_GO = 2
		};
		// One call of the app.
		struct Point
		{
			int mKind;
			// The clock of the disc when it came.
			double mCame;
			// When the finger was there, on its own clock, and when it was at
			// the first of the points that this one stands for (see add()).
			double mWhen;
			double mSince;
			// Where it was. Of LET_GO, the inertia.
			double mAt;
		};
		struct State
		{
			int mPhase;
			// Seconds the voice was mixed for since the disc was made, and
			// those that have passed without mixing it since it was last.
			double mClock;
			double mWaited;
			// Where the disc is, how fast it turns, and its level: the sound
			// fades out as the disc stops.
			double mAt;
			double mSpeed;
			double mLevel;
			// What the turns round the loop have added to mAt, in frames.
			double mTurns;
			unsigned int mWraps;
			// The sound fades at both ends of the loop region: the voice went
			// round, or was away from them. Until then only at the one the
			// voice goes to, or its level would step.
			bool mFades;
			// The points seen: the next one, and the first and the last of
			// the line the disc is on.
			unsigned int mNext;
			unsigned int mFirst;
			unsigned int mLast;
			// The time of the finger the disc is at.
			double mFinger;
			// The clock of the disc less the one of the finger, for the
			// points that came soonest. Not known before the first point.
			double mOffset;
			bool mOffsetKnown;
			// How old the last point gets before the next one comes, at the
			// most, and the usual time between two.
			double mAge;
			double mStep;
			// The fastest the finger went lately.
			double mPeak;
			// The disc has stopped where the finger is.
			bool mStill;
			// It has been in the mix since the finger landed, or since it was
			// left out of it.
			bool mHeard;
			// The speed the disc goes to by itself, and how long it takes to
			// change it by 1.
			double mMotor;
			double mInertia;
		};
		// The points are looked up by their number: a power of two.
		enum { POINTS = 256 };

		const Point &point(unsigned int aNumber) const { return mPoints[aNumber % POINTS]; }
		void add(int aKind, double aWhen, double aAt);
		void see(const Point &aPoint, unsigned int aNumber);
		void seePoints();
		void settle();
		double delay() const;
		double rate() const;
		double lineStart(unsigned int aNumber) const;
		double line(double aFinger, double &aSpeed) const;
		double fingerSpeed() const;
		bool hasArrived() const;
		double follow(double aTime);
		double spin(double aTime, double aVoiceSpeed, bool &aDone);
		void wrap(const DiscSound &aSound, bool aWasInLoop);
		void moveLevel(double aTime, double aVoiceSpeed);
		void play(unsigned int aChannels, const DiscSound &aSound, bool aInLoop, bool aBackwards,
			double aAt, double aStep, double aMore, double aFirst, double aLevel,
			float *aOutput, unsigned int aCount, unsigned int aStride,
			const float *aWindow, unsigned int aFrames) const;

		State mState;
		bool mHeld;
		double mShift;
		Point mPoints[POINTS];
		// The number of the next point.
		unsigned int mCount;

		State *mKept;
		unsigned int mKeptRoom;
		unsigned int mKeptFirst;
		unsigned int mKeptCount;
	};
};

#endif
