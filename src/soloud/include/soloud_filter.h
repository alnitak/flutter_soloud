/*
SoLoud audio engine
Copyright (c) 2013-2014 Jari Komppa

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

#ifndef SOLOUD_FILTER_H
#define SOLOUD_FILTER_H

#include <stddef.h>
#include <stdint.h>
#include "soloud.h"

namespace SoLoud
{
	class Fader;

	// ###### flutter_soloud local patch (mix checkpoints) ######
	// Base class for heap snapshots of a filter instance's mutable state,
	// captured at mix-quantum boundaries for retroactive re-mixing (see
	// OPTION_B_RETROACTIVE_REMIX_PLAN.md). Subclasses of FilterInstance that
	// support re-mixing derive their own snapshot struct from this.
	struct FilterStateSnapshot
	{
		virtual ~FilterStateSnapshot() {}
		// ###### flutter_soloud local patch (mix checkpoints) ######
		// False when part of the filter's state lives outside what was
		// captured (e.g. inside a user DSP callback or a VST3 plugin), so a
		// re-mix could not reproduce the original output.
		bool mComplete = true;
		// Identifies the concrete snapshot type for captureStateInto(): the
		// address of a static tag owned by that type, or nullptr.
		const void *mKind = nullptr;
	};

	class FilterInstance
	{
	public:
		unsigned int mNumParams;
		uint64_t mParamChanged;
		float *mParam;
		Fader *mParamFader;
		// ###### flutter_soloud local patch (mix checkpoints) ######
		// Unique for the process lifetime (never reused, unlike the instance's
		// address), so a checkpoint can tell whether a voice's filter slot
		// still holds the instance it captured.
		unsigned long long mInstanceId;
		// ###### flutter_soloud local patch (filter fade) ######
		// How much of the filter is heard: 1 is its output, 0 its input (the
		// filter is then not run at all). While mFadeGain is not mFadeTarget
		// the mixer runs the filter and crossfades its input with its output
		// sample by sample (filterFaded()), and mFadeGain moves by 1 every
		// mFadeTime seconds of the audio the filter processes. mFadeTarget
		// is 0 or 1. This is not the "wet" parameter, which a filter reads
		// once for each buffer.
		float mFadeGain;
		float mFadeTarget;
		time mFadeTime;
		// ###### flutter_soloud local patch (source rate in the filters) ######
		// The rate of the voice's audio at speed 1 (its mBaseSamplerate),
		// written by the mixer before it runs the filter. 0 for a global
		// filter. aSamplerate is this times the speed and the Doppler
		// effect: what must not change with them takes this one.
		float mSourceSamplerate;


		FilterInstance();
		// ###### flutter_soloud local patch (filter fade) ######
		// Fade to the filter's output (aOn) or to its input, from where
		// mFadeGain is, at the pace of aTime seconds for the whole way. With
		// 0 it is there at once.
		void fade(bool aOn, time aTime);
		// filter(), with the fade. aDry is room for aDrySize floats, where
		// the input is kept during a fade: a fade it is too small for ends
		// at once.
		void filterFaded(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, unsigned int aChannels, float aSamplerate, time aTime, float *aDry, size_t aDrySize);
		// ###### flutter_soloud local patch (mix checkpoints) ######
		// Returns a heap snapshot of the instance's mutable state, or nullptr
		// if this filter cannot be re-mixed; retroactive events affecting a
		// voice using such a filter degrade to going-forward behavior (the
		// already-mixed audio keeps the filter's original state). The caller
		// takes ownership of the returned snapshot.
		virtual FilterStateSnapshot *captureState() { return nullptr; }
		// Restores a snapshot produced by captureState(). Never called with
		// nullptr, and only with a snapshot of this instance's own type.
		virtual void restoreState(FilterStateSnapshot *) {}
		// Refills aState, a snapshot that is no longer needed (it may come
		// from another instance or filter type), with this instance's state
		// without allocating. Returns false, leaving aState untouched, when
		// it cannot be reused; the caller then falls back to captureState().
		// Checkpoints call
		// this on the audio thread every quantum, so filters with large state
		// (delay lines, reverb tanks) should implement it.
		virtual bool captureStateInto(FilterStateSnapshot *) { return false; }
		virtual result initParams(int aNumParams);
		virtual void updateParams(time aTime);
		virtual void filter(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, unsigned int aChannels, float aSamplerate, time aTime);
		virtual void filterChannel(float *aBuffer, unsigned int aSamples, float aSamplerate, time aTime, unsigned int aChannel, unsigned int aChannels);
		virtual float getFilterParameter(unsigned int aAttributeId);
		virtual void setFilterParameter(unsigned int aAttributeId, float aValue);
		// ###### flutter_soloud local patch (seek drops the delay) ######
		// The voice has been moved by a seek. A filter that plays its input
		// late (a look-ahead, an FFT window) drops what it still holds: it is
		// audio from before the seek. A tail the filter adds on purpose (an
		// echo, a reverb) is not, and goes on. Called with the audio mutex
		// held, so it must not allocate. The parameters stay.
		virtual void dropDelayedAudio() {}
		// ###### flutter_soloud local patch (filter tail) ######
		// How late the filter plays its input: the frames, at the rate of
		// the audio it processes, that it still gives once its input has gone
		// silent. A voice that ends, or waits for its data, plays them first.
		// The tail of an echo or a reverb does not count. Called by the mixer.
		virtual unsigned int heldFrames() const { return 0; }
		virtual void fadeFilterParameter(unsigned int aAttributeId, float aTo, time aTime, time aStartTime);
		virtual void oscillateFilterParameter(unsigned int aAttributeId, float aFrom, float aTo, time aTime, time aStartTime);
		virtual ~FilterInstance();
	};

	class Filter
	{
	public:
		enum PARAMTYPE
		{
			FLOAT_PARAM = 0,
			INT_PARAM,
			BOOL_PARAM
		};
		Filter();
		// ###### flutter_soloud local patch (filter fade) ######
		// Set while the live instances of the filter fade out before it is
		// removed: the instance of a voice that starts meanwhile is not
		// heard (its mFadeGain is 0). Changed under the audio mutex.
		bool mFadedOut;
		virtual int getParamCount();
		virtual const char* getParamName(unsigned int aParamIndex);
		virtual unsigned int getParamType(unsigned int aParamIndex);
		virtual float getParamMax(unsigned int aParamIndex);
		virtual float getParamMin(unsigned int aParamIndex);

		virtual FilterInstance *createInstance() = 0;
		virtual ~Filter();
	};
};

#endif
