/*
SoLoud audio engine
Copyright (c) 2013-2015 Jari Komppa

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

#ifndef SOLOUD_AUDIOSOURCE_H
#define SOLOUD_AUDIOSOURCE_H

#include <stdint.h>

#include "soloud.h"
#include "soloud_fader.h"
#include "soloud_filter.h"

namespace SoLoud
{
	class AudioSource;	
	class AudioSourceInstance;
	class AudioSourceInstance3dData;
	// ###### flutter_soloud local patch (time stretch) ######
	class TimeStretch;
	class MusicStretch;
	// ###### flutter_soloud local patch (scratch) ######
	class Disc;

	class AudioCollider
	{
	public:
		// Calculate volume multiplier. Assumed to return value between 0 and 1.
		virtual float collide(Soloud *aSoloud, AudioSourceInstance3dData *aAudioInstance3dData,	int aUserData) = 0;
	};

	class AudioAttenuator
	{
	public:
		virtual float attenuate(float aDistance, float aMinDistance, float aMaxDistance, float aRolloffFactor) = 0;
	};

	class AudioSourceInstance3dData
	{
	public:
		// ctor
		AudioSourceInstance3dData();
		// Set settings from audiosource
		void init(AudioSource &aSource);
		// 3d position
		float m3dPosition[3];
		// 3d velocity
		float m3dVelocity[3];
		// 3d cone direction
		/*
		float m3dConeDirection[3];
		// 3d cone inner angle
		float m3dConeInnerAngle;
		// 3d cone outer angle
		float m3dConeOuterAngle;
		// 3d cone outer volume multiplier
		float m3dConeOuterVolume;
		*/
		// 3d min distance
		float m3dMinDistance;
		// 3d max distance
		float m3dMaxDistance;
		// 3d attenuation rolloff factor
		float m3dAttenuationRolloff;
		// 3d attenuation model
		unsigned int m3dAttenuationModel;
		// 3d doppler factor
		float m3dDopplerFactor;
		// Pointer to a custom audio collider object
		AudioCollider *mCollider;
		// Pointer to a custom audio attenuator object
		AudioAttenuator *mAttenuator;
		// User data related to audio collider
		int mColliderData;

		// Doppler sample rate multiplier
		float mDopplerValue;		
		// Overall 3d volume
		float m3dVolume;
		// Channel volume
		float mChannelVolume[MAX_CHANNELS];
		// Copy of flags
		unsigned int mFlags;
		// Latest handle for this voice
		handle mHandle;
	};

	// ###### flutter_soloud local patch (mix checkpoints) ######
	// Base class for heap snapshots of a source instance's consumption state
	// (decoder position, stream offset, oscillator phase, ...), captured at
	// mix-quantum boundaries for retroactive re-mixing (see
	// OPTION_B_RETROACTIVE_REMIX_PLAN.md). Subclasses of AudioSourceInstance
	// that support re-mixing derive their own snapshot struct from this.
	struct SourceStateSnapshot
	{
		virtual ~SourceStateSnapshot() {}
		// ###### flutter_soloud local patch (mix checkpoints) ######
		// False when part of the instance's state lives outside what was
		// captured (e.g. inside a user DSP callback), so a re-mix from this
		// snapshot could not reproduce the original output. Such a voice
		// makes the checkpoint unrestorable.
		bool mComplete = true;
		// Identifies the concrete snapshot type for captureSourceStateInto():
		// the address of a static tag owned by that type, or nullptr.
		const void *mKind = nullptr;
	};

	// Base class for audio instances
	class AudioSourceInstance
	{
	public:
		enum FLAGS
		{			
			// This audio instance loops (if supported)
			LOOPING = 1,
			// This audio instance is protected - won't get stopped if we run out of voices
			PROTECTED = 2,
			// This audio instance is paused
			PAUSED = 4,
			// This audio instance is affected by 3d processing
			PROCESS_3D = 8,
			// This audio instance has listener-relative 3d coordinates
			LISTENER_RELATIVE = 16,
			// Currently inaudible
			INAUDIBLE = 32,
			// If inaudible, should be killed (default = don't kill kill)
			INAUDIBLE_KILL = 64,
			// If inaudible, should still be ticked (default = pause)
			INAUDIBLE_TICK = 128,
			// Don't auto-stop sound
			DISABLE_AUTOSTOP = 256,
			// Render exact output period directly into scratch when sample rates match 1:1
			REALTIME_DIRECT = 512
		};
		// Ctor
		AudioSourceInstance();
		// Dtor
		virtual ~AudioSourceInstance();
		// Play index; used to identify instances from handles
		unsigned int mPlayIndex;
		// Loop count
		unsigned int mLoopCount;
		// Flags; see AudioSourceInstance::FLAGS
		unsigned int mFlags;
		// Pan value, for getPan()
		float mPan;
		// Volume for each channel (panning)
		float mChannelVolume[MAX_CHANNELS];
		// Set volume
		float mSetVolume;
		// Overall volume overall = set * 3d
		float mOverallVolume;
		// Base samplerate; samplerate = base samplerate * relative play speed
		float mBaseSamplerate;
		// Samplerate; samplerate = base samplerate * relative play speed
		float mSamplerate;
		// Number of channels this audio source produces
		unsigned int mChannels;
		// Relative play speed; samplerate = base samplerate * relative play speed
		float mSetRelativePlaySpeed;
		// Overall relative plays peed; overall = set * 3d
		float mOverallRelativePlaySpeed;
		// ###### flutter_soloud local patch (time stretch) ######
		// The speed the mixer resamples the voice at: mOverallRelativePlaySpeed,
		// or only the Doppler effect while mTimeStretch gives the speed (see
		// mStretches). mSamplerate = mBaseSamplerate * mResampleSpeed.
		float mResampleSpeed;
		// Sets mSamplerate from mBaseSamplerate and mResampleSpeed: the one
		// place that computes the rate the mixer reads the voice at.
		void updateSamplerate_internal() { mSamplerate = mBaseSamplerate * mResampleSpeed; }
		// Whether the speed is to keep the pitch, as set with
		// Soloud::setPreservePitch().
		bool mPreservePitch;
		// The time stretch that gives the speed while mPreservePitch is set,
		// or NULL. Made by Soloud::setPreservePitch(), deleted with the voice:
		// once the switch is off it gives what it still holds, then nothing.
		TimeStretch *mTimeStretch;
		// Whether mTimeStretch gives the speed now: mPreservePitch is set and
		// the stretch has a format (the source's fits it). Kept by the mixer,
		// which may see the source change format.
		bool mStretches;
		// While the mixer reads the source directly after the switch was
		// turned off: the frames of the block the stretch gave first, from
		// what it still held. Soloud::pauseStarvedVoice_internal() counts
		// them, as they play after the start of the block.
		unsigned int mStretchDrained;
		// The seconds the time stretch moves the position by for the block
		// in the resampler, not added yet (TimeStretch::takePositionShift(),
		// TimeStretch::recountShift()): the mixer adds them to
		// mStreamPosition as the resampler plays the block, so that the
		// position moves by what each frame played makes heard. 0 without a
		// time stretch.
		double mHeardShift;
		// Whether the source has set mStreamPosition in a read of this pass
		// of the mixer (Soloud::readVoiceSamples_internal()): a later read
		// in the pass that leaves it as it is may have set it to the same
		// value, as a buffer stream that does not keep its data sets 0.
		// Cleared as each pass starts.
		bool mPositionSet;
		// The position before the mixer moved it on for this pass: the
		// shift does not take it back below that (the shift of a voice
		// played through a bus comes with the whole block the bus reads,
		// before the bus plays it). Set as each pass starts.
		time mPositionFloor;
		// What of mHeardShift would have taken the position back in a
		// pass: it comes off what the stretch moves the position by next,
		// and off the next passes, by no more than the mixer moves the
		// position on in each. 0 for a voice mixed directly.
		double mHeardCarry;
		// ###### flutter_soloud local patch (position in a loop) ######
		// How many times the source has gone from frame mWrapFrom, the end
		// of its loop region, to mWrapTo, the start of it, and that is not
		// heard yet: the mixer reads it a block at a time, ahead. The
		// position follows what is heard, so it still has to wrap as many
		// times (Soloud::wrapPosition_internal()).
		unsigned int mWraps;
		uint64_t mWrapFrom;
		uint64_t mWrapTo;
		// The blocks of its resampler the mixer has read: the stream of a
		// bus (the blocks it mixes its voices into, of SAMPLE_GRANULARITY
		// frames) is that many blocks long.
		unsigned int mBlocksRead;
		// The frames of the stream of the bus that mixed this voice last
		// that hold its output: from mBusRunStart, where the bus started
		// to mix it without a break (where its delay ended, or where it
		// was resumed), to mBusRunEnd, the end of the last block of the
		// bus it was mixed into. mBusRunOf is the handle of that bus: 0
		// while there is none (not mixed yet, or mixed by the main mix).
		// A voice moved to another bus (Bus::annexSound()) keeps it until
		// that one mixes it. Those the bus has not played yet, or has
		// played into a bus that has not played them, have not been heard
		// (Soloud::unplayedFrames_internal()).
		unsigned long long mBusRunStart;
		unsigned long long mBusRunEnd;
		unsigned int mBusRunOf;
		// ###### flutter_soloud local patch (reverse) ######
		// Whether the voice plays its source backwards: getAudio() gives the
		// frames that come before the place it is at, the nearest one first,
		// and moves back by them. All that follows (filters, resampler,
		// fades, pan, buses) gets a stream like any other, so the speeds
		// above stay positive whatever the direction is. Set only for a
		// source with canReverse(), by Soloud::turnVoice_internal() and
		// Soloud::startReversed_internal().
		bool mReverse;
		// The play speed with the direction as its sign, as it is set and
		// read from outside the mixer, and as the speed fader moves it.
		float signedPlaySpeed() const
		{
			return mReverse ? -mSetRelativePlaySpeed : mSetRelativePlaySpeed;
		}
		// How far the position moves, in seconds, for each second mixed.
		double positionSpeed() const
		{
			return mReverse ? -(double)mOverallRelativePlaySpeed : (double)mOverallRelativePlaySpeed;
		}
		// The slowest a voice goes while its speed fades through zero to the
		// other direction, and the speed that 0 stands for: a voice at speed
		// 0 would never end.
		static constexpr float MIN_PLAY_SPEED = 0.05f;
		// Where in the source the block in the resampler starts, and the
		// loop region it was read with, which may have changed since (from
		// NO_FRAME when the voice did not loop, to NO_FRAME when only the
		// end of the source ends it): with mSrcOffset they tell the frame
		// that is heard, which a turn starts from. mBlockFrame is NO_FRAME
		// for a block that came through the time stretch.
		static constexpr uint64_t NO_FRAME = ~(uint64_t)0;
		uint64_t mBlockFrame;
		uint64_t mBlockLoopStart;
		uint64_t mBlockLoopEnd;
		// ###### flutter_soloud local patch (scratch) ######
		// What moves the voice while it is scratched, or NULL for one that
		// never was. Made by Soloud::scratchBegin(), deleted with the voice.
		// While it is active the resampler plays what is left of its block,
		// whose frames the filters have been given, and reads no other: then
		// the disc reads the source, and the position is where it is.
		Disc *mDisc;
		// Whether it is active.
		bool isScratched() const;
		// How long this stream has played, in seconds.
		time mStreamTime;
		// Position of this stream, in seconds.
		time mStreamPosition;
		// Fader for the audio panning
		Fader mPanFader;
		// Fader for the audio volume
		Fader mVolumeFader;
		// Fader for the relative play speed
		Fader mRelativePlaySpeedFader;
		// Fader used to schedule pausing of the stream
		Fader mPauseScheduler;
		// Fader used to schedule stopping of the stream
		Fader mStopScheduler;
		// Affected by some fader
		int mActiveFader;
		// Current channel volumes, used to ramp the volume changes to avoid clicks
		float mCurrentChannelVolume[MAX_CHANNELS];
		// ID of the sound source that generated this instance
		unsigned int mAudioSourceID;
		// Handle of the bus this audio instance is playing on. 0 for root.
		unsigned int mBusHandle;
		// Filter pointer
		FilterInstance *mFilter[FILTERS_PER_STREAM];
		// Initialize instance. Mostly internal use.
		void init(AudioSource &aSource, int aPlayIndex);
		// Pointers to buffers for the resampler
		float *mResampleData[2];
		// Sub-sample playhead; 16.16 fixed point
		unsigned int mSrcOffset;
		// Samples left over from earlier pass
		unsigned int mLeftoverSamples;
		// ###### flutter_soloud local patch (voice tail) ######
		// Whether the mixer's latest read from the source came back empty.
		// hasEnded() turns true as soon as the last block is read into
		// mResampleData, up to SAMPLE_GRANULARITY source samples ahead of
		// the output; the mixer auto-stops a voice only once this is also
		// set, so the rest of that block is still played.
		bool mSourceDrained;
		// ###### flutter_soloud local patch (filter tail) ######
		// Frames of silence the voice's filters have been given since the
		// last audio of the source: once they are more than the filters hold,
		// these have given all of it. See Soloud::endVoice_internal().
		unsigned int mSilentFrames;
		// Whether the voice has filters, and the frames they hold together
		// (FilterInstance::heldFrames()).
		bool hasFilters(time &aHeldFrames) const;
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Set by BusInstance, so the mixer can hand a bus voice's filtered
		// blocks to the bus's audio tap without a virtual call per voice.
		bool mIsBus;
		// Number of samples to delay streaming
		unsigned int mDelaySamples;
		// Samples this voice may still produce before being stopped by a
		// scheduled absolute-time stop (scheduleStopAt). -1 means inactive.
		// Decremented while the voice is not paused, in lockstep with
		// mDelaySamples: in mixBus_internal for audible and ticking voices,
		// in the fader pass for inaudible non-ticking ones.
		long long mStopSamplesLeft;
		// ###### flutter_soloud local patch (retired voices) ######
		// Engine time of the stop mStopSamplesLeft was last set for, -1 when
		// none was. The countdown says how far the stop is, this says where:
		// a voice kept after its end for the render-ahead ring (see
		// canBeRetired()) is stopped at this time again when a rollback
		// plays it once more. Not part of a checkpoint, as the stop it
		// describes is not.
		time mStopEngineTime;
		// ###### flutter_soloud local patch (stop fade) ######
		// Output samples over which the voice fades to silence before the
		// stop mStopSamplesLeft counts down to: the fade ends with the last
		// sample the voice produces. 0: none, the stop cuts the sound.
		//
		// The gain is not stored. The mixer derives it from the samples
		// left before the stop (see applyStopFade()), so the fade ends on
		// the stop whatever the size of the mix buffer, it waits with the
		// countdown while the voice is paused, and a rollback of the
		// render-ahead ring, which puts the countdown back, mixes the same
		// fade again. Like the declick gain it is neither the volume of the
		// voice nor part of mOverallVolume.
		//
		// It belongs to the stop it was set with: whatever else sets
		// mStopSamplesLeft clears it. Not part of a checkpoint, as that
		// countdown is not when it is set after the capture.
		unsigned int mStopFadeSamples;
		// ###### flutter_soloud local patch (declick) ######
		// A gain of its own, apart from the volume, to fade a voice out
		// before the mixer stops or pauses it, or around a seek, and to
		// fade it back in: the volume the user set, its faders and its
		// oscillators are not touched, so a volume change during the fade
		// neither cancels it nor is lost. The gain is not part of
		// mOverallVolume either, which ranks the voices when more play than
		// the active voice limit: a voice that fades out keeps its place in
		// the mix until its fade is over.
		//
		// The mixer applies it to the voice's samples before panning, and
		// moves it by the output samples the voice is mixed for, so a ramp
		// lasts exactly its length whatever the size of the mix buffer, and
		// it waits while the voice is not mixed (paused, also to buffer).
		enum DECLICK_ACTION
		{
			// Nothing follows the ramp.
			DECLICK_NONE = 0,
			// The voice is stopped once the ramp is over, or as soon as it
			// is no longer mixed (it cannot be heard then).
			DECLICK_STOP = 1,
			// The voice is paused once the ramp is over, or as soon as it
			// is no longer mixed. Its gain stays at the end of the ramp.
			DECLICK_PAUSE = 2,
			// The voice plays on in silence once the ramp is over, for the
			// caller to move it (a seek) and fade it back in. A caller that
			// never comes back must not leave it silent for good: after
			// DECLICK_HOLD_TIME the gain goes back to 1 by itself, over
			// DECLICK_RELEASE_TIME.
			DECLICK_HOLD = 3,
			// ###### flutter_soloud local patch (starved voice) ######
			// The source has run out of the data it waits for. The voice
			// plays what its filters still hold (mDeclickDelaySamples) with
			// its position at the end of the source's audio, reading nothing
			// more, then fades and is paused, as with DECLICK_PAUSE. See
			// Soloud::pauseStarvedVoice_internal().
			DECLICK_STARVED = 4
		};
		// Seconds a voice waits in silence after a DECLICK_HOLD ramp, and
		// seconds its gain then takes to go back to 1.
		static constexpr double DECLICK_HOLD_TIME = 1.0;
		static constexpr double DECLICK_RELEASE_TIME = 0.02;
		// The gain now. 1 does nothing.
		float mDeclickGain;
		// Where the ramp ends.
		float mDeclickTarget;
		// Output samples the ramp still lasts. 0: no ramp is running.
		unsigned int mDeclickSamplesLeft;
		// Output samples before the ramp starts (a ramp put back by a
		// rollback of the render-ahead ring starts at its original time,
		// and the way back from a hold waits DECLICK_HOLD_TIME).
		unsigned int mDeclickDelaySamples;
		// What follows the ramp (DECLICK_ACTION).
		int mDeclickAction;
		// True while the voice plays on to a pause: it is paused already for
		// whoever asks.
		bool goesToPause() const
		{
			return mDeclickAction == DECLICK_PAUSE || mDeclickAction == DECLICK_STARVED;
		}
		// Output samples before a fade that a seek waits for is over (see
		// Soloud::getFadeOutTimeLeft()), 0 with none. At least one while the
		// mixer has not seen the end of the fade yet. A starved voice that
		// still plays what its filters hold is not fading. Nor is a paused
		// voice, which is silent: a pause without a fade cuts the one that
		// runs, and its ramp stands only until the next mix takes it away.
		time fadeOutSamplesLeft() const
		{
			if ((mFlags & PAUSED) ||
				(mDeclickAction != DECLICK_HOLD && mDeclickAction != DECLICK_PAUSE &&
				(mDeclickAction != DECLICK_STARVED || mDeclickDelaySamples != 0)))
				return 0;
			const time samples = (time)mDeclickDelaySamples + (time)mDeclickSamplesLeft;
			return samples < 1 ? 1 : samples;
		}
		// ###### flutter_soloud local patch (virtual voice fade in) ######
		// Set when the voice loses its place in the mix to the active voice
		// limit while it plays: it is cut there, and stays where it is.
		// When it gets a place again it fades in over VIRTUAL_FADE_TIME,
		// with the declick gain, instead of starting at full level. A voice
		// that never had a place does not fade in (it is the start of the
		// sound), nor does one that was paused meanwhile.
		bool mLeftMix;
		static constexpr double VIRTUAL_FADE_TIME = 0.01;
		// ###### flutter_soloud local patch (gap fade) ######
		// A source whose data can run out before its end (a stream) sets
		// mFadesGaps when its instance is made. A read that then comes up
		// short while the source has not ended leaves silence in the
		// output, which cuts the sound: a click. The last frames of such a
		// read fade to silence (GAP_FADE_TIME of them, or the ones the read
		// has), and the first frames that follow the gap fade in. See
		// Soloud::readSourceSamples_internal(), which applies it, at the
		// rate of the source. The frames of a read that comes whole are
		// never changed: nothing tells that they are the last ones.
		bool mFadesGaps;
		static constexpr double GAP_FADE_TIME = 0.005;
		// The voice has given audio: what follows a gap fades in, the first
		// data of a voice that started with none does not (it is the start
		// of the sound).
		bool mGapHadAudio;
		// The fade in after a gap: its frames, and those still to do (0:
		// none is running).
		unsigned int mGapFadeInFrames;
		unsigned int mGapFadeInLeft;
		// Set by getAudio() when the frames it reports are silence it gave
		// in place of audio that is not there yet (a source that must not
		// come up short then): the read counts as a gap. Cleared when read.
		bool mGapSilence;
		// ###### flutter_soloud local patch (looping streams wait) ######
		// Set by a source that asks for its data and waits for it: a read
		// that comes up short before the source has ended is a gap, not its
		// end. A looping voice then waits for the data where it is, instead
		// of wrapping to its loop point. See
		// Soloud::readSourceSamples_internal().
		bool mWaitsForData;
		// When looping, start playing from this time
		time mLoopPoint;
		// When looping, wrap before this time. Zero uses the natural source end.
		time mLoopEndPoint;
		// When looping, start playing from this exact frame offset. -1 means use mLoopPoint.
		long long mLoopStartFrame;
		// When looping, wrap before this exact frame offset. -1 means use mLoopEndPoint.
		long long mLoopEndFrame;
		// Number of source frames decoded since the last seek.
		uint64_t mSourceSamplePosition;
		// ###### flutter_soloud local patch (loop fade) ######
		// How long the voice fades out before the end of a loop region and
		// in after it wraps to the loop point, see Soloud::setLoopFadeTime.
		// Zero keeps the wrap sample-exact.
		time mLoopFadeTime;
		// ###### flutter_soloud local patch (loop fade) ######
		// The fade out that runs: the source frame it ends before and its
		// length in frames, zero for none. It is kept from its first frame
		// so that it runs to its end with the values it began with, also
		// when looping is turned off or the region or the fade time changes.
		uint64_t mLoopFadeOutEnd;
		uint64_t mLoopFadeOutFrames;
		// The fade in that runs: the source frame it starts at and its
		// length in frames, zero for none. It follows a fade out, at the
		// loop point after a wrap, or at the end of the fade out when the
		// voice plays on past it. Frames reached in another way do not fade
		// in (from before the region, after a seek, or after a wrap at the
		// source's end).
		uint64_t mLoopFadeInStart;
		uint64_t mLoopFadeInFrames;

		// Get N samples from the stream to the buffer. Report samples written.
		virtual unsigned int getAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize) = 0;
		// ###### flutter_soloud local patch (time stretch) ######
		// Whether the source takes its format (rate and channels) from its
		// data, inside getAudio(): it may not know it when it starts, and may
		// change it while it plays. A time stretch for it is made large
		// enough for any supported format.
		virtual bool takesFormatFromData() { return false; }
		// For such a source, the format its data has, which the voice takes
		// with its next read: the voice may not have read since the data came
		// (paused, or waiting for more data). False while no data has given
		// it. Called under the audio mutex.
		virtual bool dataFormat(float &aSamplerate, unsigned int &aChannels)
		{
			(void)aSamplerate;
			(void)aChannels;
			return false;
		}
		// ###### flutter_soloud local patch (mix checkpoints) ######
		// Returns a heap snapshot of the subclass-specific source-consumption
		// state (everything getAudio() mutates beyond the POD base-class
		// fields, which the engine snapshots itself), or nullptr if this
		// source is not restorable -- live streams, pull streams, synths.
		// Retroactive events affecting a voice with a nullptr snapshot
		// degrade to going-forward behavior. The caller takes ownership.
		virtual SourceStateSnapshot *captureSourceState() { return nullptr; }
		// Restores a snapshot produced by captureSourceState(). Never called
		// with nullptr, and only on the same instance that produced it.
		virtual void restoreSourceState(SourceStateSnapshot *) {}
		// ###### flutter_soloud local patch (bounded source history) ######
		// Whether restoreSourceState() can still reproduce the audio that
		// followed this snapshot exactly. Sources that keep only a bounded
		// history of consumed data (disk streams) return false once the
		// snapshot falls out of it; the rollback then degrades to
		// going-forward behavior instead of restoring. Asked under the audio
		// mutex right before a rollback.
		virtual bool canRestoreSourceState(SourceStateSnapshot *) { return true; }
		// Refills aState, a snapshot that is no longer needed (it may come
		// from another instance or source type), with this instance's state
		// without allocating. Returns false, leaving aState untouched, when
		// it cannot be reused; the caller then falls back to
		// captureSourceState(). Checkpoints call this on the audio thread
		// every quantum for every voice, so restorable sources implement it.
		virtual bool captureSourceStateInto(SourceStateSnapshot *) { return false; }
		// ###### flutter_soloud local patch (retired voices) ######
		// Whether the engine may keep this instance for a short while after
		// its voice ended, instead of deleting it at once. With the
		// render-ahead ring, an event placed at the playhead (a voice
		// started, stopped or changed) mixes the frames the device has not
		// played yet again, and a voice that ended in those frames has to
		// play its end again there: that takes its instance. An instance
		// that is not kept makes such an event wait for the next mix buffer
		// instead. Return true when the instance can restore its state
		// (captureSourceState()) and is harmless to keep: it is deleted at
		// the latest when its source is stopped or destroyed, and its voice
		// handle is invalid from the moment the voice ends, as always.
		virtual bool canBeRetired() { return false; }
		// Has the stream ended?
		virtual bool hasEnded() = 0;
		// Seek to certain place in the stream. Base implementation is generic "tape" seek (and slow).
		virtual result seek(time aSeconds, float *mScratch, unsigned int mScratchSize);
		// Rewind stream. Base implementation returns NOT_IMPLEMENTED, meaning it can't rewind.
		virtual result rewind();
		// Get information. Returns 0 by default.
		virtual float getInfo(unsigned int aInfoKey);
		// ###### flutter_soloud local patch (queued source lifetime) ######
		// Called by Soloud::stopAudioSource() with the audio mutex held, for
		// every voice: an instance that holds instances of other sources
		// (QueueInstance) deletes those of aAudioSourceID, whose source is
		// being stopped or destroyed.
		virtual void stopChildAudioSource_internal(unsigned int aAudioSourceID) { (void)aAudioSourceID; }
		// ###### flutter_soloud local patch (repeating voice) ######
		// Makes this instance start the sound again every aEvery seconds
		// (measured at the speed the voice has now) until the voice is
		// stopped, without cutting the passes that still sound. The play
		// functions call it with the voice paused, before it is first mixed.
		// The base implementation returns NOT_IMPLEMENTED: only a source that
		// can read its data from several places at once repeats (Wav, a
		// preserved BufferStream).
		virtual result setRepeat(time aEvery);
		// Makes a repeating instance (see setRepeat) start no further pass:
		// the passes that sound play to their end, and the voice ends with
		// the last of them. The base implementation returns NOT_IMPLEMENTED.
		virtual result stopRepeat();
		// ###### flutter_soloud local patch (reverse) ######
		// Whether getAudio() follows mReverse now: only a source that keeps
		// all its frames in memory can be read backwards (Wav, a preserved
		// BufferStream), and not while it repeats (see setRepeat).
		virtual bool canReverse() { return false; }
		// The frames of such a source: where a voice that plays backwards
		// starts. Called under the audio mutex.
		virtual uint64_t sourceFrames() { return 0; }
		// ###### flutter_soloud local patch (scratch) ######
		// Copies aCount frames of such a source from aFirst on, wherever the
		// voice is, to aBuffer (a channel every aStride floats). Returns how
		// many there were. Called under the audio mutex.
		virtual unsigned int readFrames(uint64_t aFirst, float *aBuffer, unsigned int aCount, unsigned int aStride)
		{
			(void)aFirst;
			(void)aBuffer;
			(void)aCount;
			(void)aStride;
			return 0;
		}
	};

	class Soloud;

	// Base class for audio sources
	class AudioSource
	{
	public:
		enum FLAGS
		{
			// The instances from this audio source should loop
			SHOULD_LOOP = 1,
			// Only one instance of this audio source should play at the same time
			SINGLE_INSTANCE = 2,
			// Visualization data gathering enabled. Only for busses.
			VISUALIZATION_DATA = 4,
			// Audio instances created from this source are affected by 3d processing
			PROCESS_3D = 8,
			// Audio instances created from this source have listener-relative 3d coordinates
			LISTENER_RELATIVE = 16,
			// Delay start of sound by the distance from listener
			DISTANCE_DELAY = 32,
			// If inaudible, should be killed (default)
			INAUDIBLE_KILL = 64,
			// If inaudible, should still be ticked (default = pause)
			INAUDIBLE_TICK = 128,
			// Disable auto-stop
			DISABLE_AUTOSTOP = 256
		};
		enum ATTENUATION_MODELS
		{
			// No attenuation
			NO_ATTENUATION = 0,
			// Inverse distance attenuation model
			INVERSE_DISTANCE = 1,
			// Linear distance attenuation model
			LINEAR_DISTANCE = 2,
			// Exponential distance attenuation model
			EXPONENTIAL_DISTANCE = 3
		};

		// Flags. See AudioSource::FLAGS
		unsigned int mFlags;
		// Base sample rate, used to initialize instances
		float mBaseSamplerate;
		// Default volume for created instances
		float mVolume;
		// Number of channels this audio source produces
		unsigned int mChannels;
		// Sound source ID. Assigned by SoLoud the first time it's played.
		unsigned int mAudioSourceID;
		// 3d min distance
		float m3dMinDistance;
		// 3d max distance
		float m3dMaxDistance;
		// 3d attenuation rolloff factor
		float m3dAttenuationRolloff;
		// 3d attenuation model
		unsigned int m3dAttenuationModel;
		// 3d doppler factor
		float m3dDopplerFactor;
		// Filter pointer
		Filter *mFilter[FILTERS_PER_STREAM];
		// Pointer to the Soloud object. Needed to stop all instances in dtor.
		Soloud *mSoloud;
		// Pointer to a custom audio collider object
		AudioCollider *mCollider;
		// Pointer to custom attenuator object
		AudioAttenuator *mAttenuator;
		// User data related to audio collider
		int mColliderData;
		// When looping, start playing from this time
		time mLoopPoint;

		// CTor
		AudioSource();
		// Set default volume for instances
		void setVolume(float aVolume);
		// Set the looping of the instances created from this audio source
		void setLooping(bool aLoop);
		// Set whether only one instance of this sound should ever be playing at the same time
		void setSingleInstance(bool aSingleInstance);
		// Set whether audio should auto-stop when it ends or not
		void setAutoStop(bool aAutoStop);
		
		// Set the minimum and maximum distances for 3d audio source (closer to min distance = max vol)
		void set3dMinMaxDistance(float aMinDistance, float aMaxDistance);
		// Set attenuation model and rolloff factor for 3d audio source
		void set3dAttenuation(unsigned int aAttenuationModel, float aAttenuationRolloffFactor);
		// Set doppler factor to reduce or enhance doppler effect, default = 1.0
		void set3dDopplerFactor(float aDopplerFactor);
		// Set the coordinates for this audio source to be relative to listener's coordinates.
		void set3dListenerRelative(bool aListenerRelative);
		// Enable delaying the start of the sound based on the distance.
		void set3dDistanceDelay(bool aDistanceDelay);

		// Set a custom 3d audio collider. Set to NULL to disable.
		void set3dCollider(AudioCollider *aCollider, int aUserData = 0);
		// Set a custom attenuator. Set to NULL to disable.
		void set3dAttenuator(AudioAttenuator *aAttenuator);

		// Set behavior for inaudible sounds
		void setInaudibleBehavior(bool aMustTick, bool aKill);

		// Set time to jump to when looping
		void setLoopPoint(time aLoopPoint);
		// Get current loop point value
		time getLoopPoint();

		// Set filter. Set to NULL to clear the filter.
		virtual void setFilter(unsigned int aFilterId, Filter *aFilter);
		// DTor
		virtual ~AudioSource();
		// Create instance from the audio source. Called from within Soloud class.
		virtual AudioSourceInstance *createInstance() = 0;
		// ###### flutter_soloud local patch (repeating voice) ######
		// Whether an instance of this source, played at speed aSpeed, can
		// repeat every aEvery seconds (see AudioSourceInstance::setRepeat):
		// SO_NO_ERROR, NOT_IMPLEMENTED for a source that cannot repeat, or
		// INVALID_PARAMETER for a period this source cannot keep.
		virtual result checkRepeat(time aEvery, float aSpeed);
		// ###### flutter_soloud local patch (reverse) ######
		// Whether an instance of this source can start backwards from its
		// end (see AudioSourceInstance::canReverse): SO_NO_ERROR, or
		// NOT_IMPLEMENTED for a source that does not hold all its frames.
		virtual result checkReverse();
		// Stop all instances of this audio source
		void stop();
	};
};

#endif
