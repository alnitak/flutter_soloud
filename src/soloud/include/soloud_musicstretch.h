/*
SoLoud audio engine - time stretch for music

###### flutter_soloud local patch (time stretch) ######
A file of flutter_soloud, not of SoLoud.

The music mode of setPreservePitch: Signalsmith Stretch
(src/filters/signalsmith-stretch, MIT License, Copyright (c) 2022 Geraint
Luff / Signalsmith Audio Ltd.), run by the TimeStretch of a voice in place of
its speech algorithm.
*/

#ifndef SOLOUD_MUSICSTRETCH_H
#define SOLOUD_MUSICSTRETCH_H

#include "soloud.h"
#include "soloud_filter.h"

namespace SoLoud
{
	// Signalsmith Stretch and its saved state, defined where the library is
	// included (soloud_musicstretch.cpp).
	struct MusicStretchEngine;
	struct MusicStretchEngineState;

	// The state of a MusicStretch, for the mix checkpoints, recycled with the
	// filters' snapshots (FilterStateSnapshot::mKind tells it apart).
	struct MusicStretchSnapshot : public FilterStateSnapshot
	{
		MusicStretchSnapshot();
		virtual ~MusicStretchSnapshot();

		// The format of the stretch it was taken from.
		float mSamplerate;
		unsigned int mChannels;
		// Kept for the TimeStretch the stretch belongs to.
		unsigned int mMode;
		unsigned int mPendingMode;
		unsigned int mFadeInLeft;
		bool mFadeInWanted;
		double mPositionShift;

		// Room, in frames of each channel.
		unsigned int mRingCapacity;
		unsigned int mBreakpointCapacity;
		MusicStretchEngineState *mEngine;
		float *mRing;          // mRingFrames frames of each channel
		float *mOutput;        // MusicStretch::CHUNK_FRAMES frames of each channel
		long long *mBreakpoints;  // pairs: output frame, input frame

		int mState;
		bool mEnded;
		long long mRead;
		long long mFed;
		long long mOut;
		long long mEnd;
		int mEndFade;
		double mCarry;
		double mSpeed;
		long long mRingFrom;
		unsigned int mRingFrames;
		unsigned int mOutputFrames;
		unsigned int mBreakpointCount;
		long long mDrainPos;
		long long mDrainEnd;
		unsigned int mCrossfade;
		unsigned int mCrossfadeDone;
		// The source frame heard at the first output frame not given yet,
		// and at the end of a piece that has ended (see heardFrame()).
		double mTailFrom;
		double mTailTo;
	};

	// Changes the duration of audio and keeps its pitch: a phase vocoder,
	// Signalsmith Stretch, made for music. It keeps chords and high
	// frequencies that the speech algorithm, which looks for one period that
	// repeats, does not. It needs more of the source ahead: 125 ms to start,
	// then 65 ms and 60 ms more for each step of speed, against about 30 ms.
	//
	// A TimeStretch runs it: it reads the source and gives it the frames
	// (append()), tells it when the source has no more for now (end()), and
	// takes its output (produce(), give()). Its output is aligned with the
	// source: the first frame after a start, a seek or a gap is the first of
	// the source. The first 60 ms (the output latency) play at speed 1, the
	// rest at the speed asked. When the source has no more, it goes on with
	// silence as the input until what it holds has been heard, and cuts its
	// output there; the last 5 ms of the source fade out (see end()), and of
	// the output too. A piece lasts its source divided by the speed, and
	// 60 ms * (1 - 1 / speed) more.
	//
	// It works at one format only, set by init(), the only call that
	// allocates besides captureState() and newSnapshot(). The output does not
	// depend on how it is read: the library is run on pieces of CHUNK_FRAMES frames.
	class MusicStretch
	{
	public:
		// The most output frames the library makes at a time, and the most
		// input frames it is given at a time (faster speeds make fewer output
		// frames at a time).
		enum { CHUNK_FRAMES = 512, CHUNK_INPUT = 2048 };
		// The source frames a TimeStretch reads at a time.
		enum { BLOCK = SAMPLE_GRANULARITY };
		enum { MIN_SAMPLERATE = 8000, MAX_SAMPLERATE = 192000 };
		// The speeds it gives, 1/MAX_SPEED to MAX_SPEED. Up to EXACT_SPEED,
		// what it holds is at most what a snapshot keeps, so that switching
		// it off gives all of it.
		enum { MAX_SPEED = 64, EXACT_SPEED = 4 };

		MusicStretch();
		~MusicStretch();

		static bool supports(float aSamplerate, unsigned int aChannels);

		// Allocates the stretch for this format, and leaves it empty. No
		// exception leaves it. aSnapshots: also keep what newSnapshot() needs.
		// Returns INVALID_PARAMETER for a format supports() refuses,
		// OUT_OF_MEMORY when the allocation fails.
		result init(float aSamplerate, unsigned int aChannels, bool aSnapshots);
		// Whether init() succeeded for this format.
		bool fits(float aSamplerate, unsigned int aChannels) const;
		float getSamplerate() const { return mSamplerate; }
		unsigned int getChannels() const { return mChannels; }
		// The latencies of the library, in frames, once init() has
		// succeeded. A piece starts once getInputLatency() +
		// getOutputLatency() source frames and 5 ms have been read (or the
		// source has ended), and its first getOutputLatency() output frames
		// play at speed 1.
		int getInputLatency() const { return mInputLatency; }
		int getOutputLatency() const { return mOutputLatency; }

		// Drops what the stretch holds.
		void reset();
		// Whether it holds no audio to give.
		bool isEmpty() const { return mState == IDLE && mOutputFrames == 0; }
		// Whether it is between two pieces of the source: it reads none,
		// though it may still have output to give.
		bool isIdle() const { return mState == IDLE; }
		// Whether drain() has started to give what it holds as it is.
		bool isDraining() const { return mState == DRAIN; }
		// The speed it gives, near aSpeed.
		static double clampSpeed(double aSpeed);
		// The output frames that what it holds still gives at this speed; at
		// speed 1 while it drains, the frames drain() still gives.
		double heldOutputFrames(double aSpeed) const;
		// The source frame heard at the next output frame give() or drain()
		// writes, counted from the first frame of the piece, or of what
		// drain() gives. It is what the output is aligned with: the first
		// output latency of a piece plays at speed 1, and a change of speed
		// is heard the output latency later. It starts again from 0 with
		// the next piece, which only produce(), append() and resume()
		// start (the output of the piece before, still to give, then comes
		// before 0): the TimeStretch takes how much it moves in a give() or
		// a drain(), to keep the position of the voice on what is heard.
		double heardFrame() const;

		// Whether it needs more source frames before produce() can run.
		bool needsInput(double aSpeed) const;
		// aFrames frames of the source, channel c at aBuffer + c * aStride.
		// Only while needsInput() says so.
		void append(const float *aBuffer, unsigned int aStride, unsigned int aFrames);
		// The source has no more frames for now, or the piece is to end here
		// (a change of algorithm): what the stretch holds plays to its end,
		// and the next frames start again. The last 5 ms of the source fade
		// out as the library reads them, as the data of a stream does before
		// a gap: the library spreads a source that stops at once over its
		// window, before the end, which the speech algorithm does not. (What
		// drain() gives does not fade.)
		void end();
		// Makes output frames, once give() has given the ones it had and
		// needsInput() is false. Returns false when there are none to make:
		// the piece has ended (isIdle()), or it has just started and
		// needsInput() asks for more of the source.
		bool produce(double aSpeed);
		// Writes up to aFrames output frames, channel c at aDst + c * aStride
		// + aOffset. Returns the frames written.
		unsigned int give(float *aDst, unsigned int aStride, unsigned int aOffset,
			unsigned int aFrames);
		// Switched on again while it drains: what is left of it plays
		// stretched again, from where the drain is.
		void resume();
		// Writes what it holds as it is, without the speed: the source from
		// the frame being heard, which the resampler then plays at the speed.
		// The first frames cross from the stretched sound. Returns fewer than
		// aFrames once it is empty.
		unsigned int drain(float *aDst, unsigned int aStride, unsigned int aOffset,
			unsigned int aFrames);

		// Whether aState is a MusicStretchSnapshot.
		static bool isSnapshot(const FilterStateSnapshot *aState);
		// A new snapshot of the state, or NULL when the allocation fails.
		// Only on the thread that runs the stretch.
		MusicStretchSnapshot *captureState() const;
		// A new snapshot sized for this format, holding nothing yet, or NULL
		// when the allocation fails or init() was not asked for snapshots.
		// On any thread: it does not read the state.
		MusicStretchSnapshot *newSnapshot() const;
		// Whether aState is a snapshot of this format: refilling it then does
		// not allocate, and cannot fail.
		bool fitsSnapshot(const FilterStateSnapshot *aState) const;
		// Refills aState without allocating. Returns false, and leaves it as
		// it was, when it does not fit.
		bool captureStateInto(FilterStateSnapshot *aState) const;
		// Restores a snapshot of this format without allocating. Returns
		// false, and resets the stretch, when it does not fit.
		bool restoreState(const FilterStateSnapshot *aState);

	private:
		MusicStretch(const MusicStretch &);
		MusicStretch &operator=(const MusicStretch &);

		enum
		{
			IDLE,   // between two pieces of the source
			FILL,   // reading the source frames the start needs
			RUN,    // stretching
			END,    // the source has no more: playing what is held
			DRAIN   // giving what is held as it is
		};

		void release();
		float *ringPlane(unsigned int aChannel) const { return mRing + (size_t)aChannel * mRingCapacity; }
		float *outputPlane(unsigned int aChannel) const { return mOutput + (size_t)aChannel * CHUNK_FRAMES; }
		long long breakpointOut(unsigned int aIndex) const;
		long long breakpointIn(unsigned int aIndex) const;
		void pushBreakpoint(long long aOut, long long aIn);
		void trimBreakpoints();
		// The input frame at output frame aOut, between two breakpoints.
		double inputAt(long long aOut) const;
		// The source frame heard at output frame aOut.
		double heardAt(long long aOut) const { return inputAt(aOut - mOutputLatency) - mInputLatency; }
		// The output frame where source frame aSource is heard, at aSpeed
		// past the output made; before the start, as the start plays it.
		double outputAt(double aSource, double aSpeed) const;
		// The output frame where the source frame mEnd is heard.
		long long cutFrame(double aSpeed) const;
		int chunkFor(double aSpeed) const;
		long long inputFor(double aSpeed, int aChunk) const;
		// The source frames the start reads: the input latency, the output
		// latency that it plays at speed 1, and the frames to fade at the end
		// (kept back, see end()).
		int startLength() const;
		void start();
		// Runs the library on aInput source frames from mFed, silence past
		// the end or the frames read, for aOutput frames into mOutput from
		// aOffset.
		void stretch(long long aInput, int aOutput, unsigned int aOffset);
		void run(long long aInput, int aOutput);
		void finishSegment();
		// heardFrame() for the output frames of a piece that has ended,
		// given after its breakpoints have gone: within the last of them,
		// which finishSegment() keeps.
		double tailHeard() const;
		// The first source frame that the drain, or a snapshot, keeps.
		long long keptFrom() const;
		long long keptEnd() const;
		void fill(MusicStretchSnapshot *aState) const;
		MusicStretchSnapshot *allocateSnapshot() const;

		MusicStretchEngine *mEngine;
		MusicStretchEngineState *mBlank;  // a state of this format, for newSnapshot()

		// What init() set up.
		float mSamplerate;
		unsigned int mChannels;
		int mInputLatency;
		int mOutputLatency;
		int mHistory;      // the most source frames drain() gives, and a snapshot keeps
		int mFadeFrames;   // the frames before the cut that fade out
		unsigned int mRingCapacity;  // a power of 2
		unsigned int mBreakpointCapacity;  // a power of 2
		float *mRing;      // the source, mRingCapacity frames of each channel
		float *mOutput;    // CHUNK_FRAMES frames of each channel
		long long *mBreakpoints;

		// The state. Source frames count from the start of the piece being
		// stretched; output frames from its first one.
		int mState;
		bool mEnded;       // the source has no more after mEnd
		long long mRead;   // source frames read
		long long mFed;    // source frames given to the library (silence after mEnd)
		long long mOut;    // output frames made
		long long mEnd;
		int mEndFade;      // the frames before mEnd that fade out as the library reads them
		double mCarry;     // the fraction of a source frame not given yet
		double mSpeed;     // the speed last asked of produce()
		long long mRingBase;  // the ring index of source frame 0
		unsigned int mOutputPos;
		unsigned int mOutputFrames;
		unsigned int mBreakpointFirst;
		unsigned int mBreakpointCount;
		long long mDrainPos;
		long long mDrainEnd;
		unsigned int mCrossfade;      // drained frames that cross from mOutput
		unsigned int mCrossfadeDone;
		// The source frames heard at the first and after the last of the
		// output frames in mOutput when the piece they belong to ended (see
		// tailHeard()); after a drain, the frame it ended at.
		double mTailFrom;
		double mTailTo;
	};
}

#endif
