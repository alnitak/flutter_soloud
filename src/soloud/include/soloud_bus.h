/*
SoLoud audio engine
Copyright (c) 2013-2020 Jari Komppa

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

#ifndef SOLOUD_BUS_H
#define SOLOUD_BUS_H

#include "soloud.h"

namespace SoLoud
{
	class Bus;

	// ###### flutter_soloud local patch (mix checkpoints) ######
	class BusSnapshot : public SourceStateSnapshot
	{
	public:
		float mVisualizationChannelVolume[MAX_CHANNELS];
		float mVisualizationWaveData[256];
	};

	// ###### flutter_soloud local patch (per-bus visualization) ######
	// Receives what leaves a bus: each block of the bus voice after the bus's
	// own filters, before its volume and pan, which are applied when the
	// parent mixes it. aGain is the bus voice's volume (with its fade) for the
	// block, 0 while the voice is inaudible and not mixed, for a tap that
	// wants the level too. Called on the audio thread
	// with the audio mutex held, in SoLoud's planar layout: channel c starts
	// at aBuffer + c * aStride.
	//
	// aFrame is the engine frame the block starts at, on the mix clock: the
	// frame of a ring read is Soloud::ringPlayheadFrame_internal(). With the
	// render-ahead ring a block is mixed ahead of the playhead, and a
	// retroactive re-mix hands the same frames again, as they now sound.
	//
	// Not called while nothing is mixed through the bus (the bus voice or an
	// outer bus is paused or stopped, or the device is stopped).
	class BusAudioTap
	{
	public:
		virtual ~BusAudioTap() {}
		virtual void onBusAudio(const float *aBuffer, unsigned int aSamples, unsigned int aStride, unsigned int aChannels, long long aFrame, float aGain) = 0;
	};

	class BusInstance : public AudioSourceInstance
	{
	public:
		Bus *mParent;
		unsigned int mScratchSize;
		AlignedFloatBuffer mScratch;

		// Approximate volume for channels.
		float mVisualizationChannelVolume[MAX_CHANNELS];
		// Mono-mixed wave data for visualization and for visualization FFT input
		float mVisualizationWaveData[256];

		BusInstance(Bus *aParent);
		virtual unsigned int getAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Hand a block of this bus voice, after its filters, to the parent's
		// audio tap, if any. Called by the mixer. See BusAudioTap. aGain is
		// the voice's volume, 0 for an inaudible voice, which is not mixed.
		void tapAudio_internal(const float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, long long aFrame, float aGain);
		virtual bool hasEnded();
		virtual ~BusInstance();

		// ###### flutter_soloud local patch (mix checkpoints) ######
		virtual SourceStateSnapshot *captureSourceState();
		virtual void restoreSourceState(SourceStateSnapshot *aSnapshot);
		virtual bool captureSourceStateInto(SourceStateSnapshot *aSnapshot);
	};

	class Bus : public AudioSource
	{
	public:
		Bus();
		// ###### flutter_soloud local patch ######
		// Stops the voices while this is still a Bus: ~BusInstance reads
		// mParent's members, which ~AudioSource's stop() would do too late.
		virtual ~Bus();
		virtual BusInstance *createInstance();
		// Set filter. Set to NULL to clear the filter.
		virtual void setFilter(unsigned int aFilterId, Filter *aFilter);
		// ###### flutter_soloud local patch (filter fade) ######
		// setFilter, and with aFadeTime greater than 0 the live instance
		// fades in from the unfiltered sound over that time (see
		// Soloud::fadeFilter); the same in insertFilter.
		void setFilter(unsigned int aFilterId, Filter *aFilter, time aFadeTime);
		// Move the filter and its live instance from aFromSlot to aToSlot,
		// leaving aFromSlot empty. Unlike setFilter, the live instance is
		// moved as-is, preserving its current parameter values.
		virtual void moveFilter(unsigned int aFromSlot, unsigned int aToSlot);
		// ###### flutter_soloud local patch (filter order) ######
		// Set aFilter at aSlot and move the filters from aSlot up by one slot,
		// live instances included, in one hold of the audio mutex. Does nothing
		// when the last slot is taken.
		void insertFilter(unsigned int aSlot, Filter *aFilter, time aFadeTime = 0);
		// Move the filter at aFromSlot to aToSlot, and the ones between by one
		// slot toward aFromSlot, live instances included, in one hold of the
		// audio mutex. The instances keep their parameters and fades.
		void reorderFilter(unsigned int aFromSlot, unsigned int aToSlot);
		// Play sound through the bus
		// ###### flutter_soloud local patch (birth stretch) ######
		// aPreservePitch, here and in the other plays: see Soloud::play(). A
		// bus that is not playing makes no voice, and leaves it as it is.
		handle play(AudioSource &aSound, float aVolume = 1.0f, float aPan = 0.0f, bool aPaused = 0, PreservePitchRequest *aPreservePitch = NULL);
		// Play sound through the bus, delayed in relation to other sounds called via this function.
		// aLoopStartOffset / aLoopEndOffset: optional exact frame offsets (-1 = inactive / use aLoopPoint/aLoopEndPoint).
		handle playClocked(time aSoundTime, AudioSource &aSound, float aVolume = 1.0f, float aPan = 0.0f, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Play sound through the bus at an absolute engine time (see Soloud::getEngineTime), with sample accuracy.
		handle playScheduled(time aEngineTime, AudioSource &aSound, float aVolume = 1.0f, float aPan = 0.0f, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, time aFadeIn = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a 3d audio source through the bus
		handle play3d(AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX = 0.0f, float aVelY = 0.0f, float aVelZ = 0.0f, float aVolume = 1.0f, bool aPaused = 0, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a 3d audio source through the bus, delayed in relation to other sounds called via this function.
		handle play3dClocked(time aSoundTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX = 0.0f, float aVelY = 0.0f, float aVelZ = 0.0f, float aVolume = 1.0f, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Start playing a 3d audio source through the bus at an absolute engine time (see Soloud::getEngineTime), with sample accuracy.
		handle play3dScheduled(time aEngineTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX = 0.0f, float aVelY = 0.0f, float aVelZ = 0.0f, float aVolume = 1.0f, float aScale = 1.0f, bool aLooping = false, time aLoopPoint = 0.0, time aLoopEndPoint = 0.0, long long aLoopStartOffset = -1, long long aLoopEndOffset = -1, time aRepeatEvery = 0.0, time aFadeIn = 0.0, PreservePitchRequest *aPreservePitch = NULL);
		// Set number of channels for the bus (default 2)
		result setChannels(unsigned int aChannels);
		// Enable or disable visualization data gathering
		void setVisualizationEnable(bool aEnable);
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Set the tap that receives what this bus mixes, or NULL to remove it.
		// Swapped under the audio mutex, so once this returns the audio thread
		// no longer calls the previous tap and it may be destroyed.
		// flutter_soloud visualizes buses through this rather than through
		// setVisualizationEnable and the getters below.
		void setAudioTap(BusAudioTap *aTap);
		// Move a live sound to this bus. Does nothing while the bus is not
		// playing (flutter_soloud local patch).
		void annexSound(handle aVoiceHandle);
		
		// Calculate and get 256 floats of FFT data for visualization. Visualization has to be enabled before use.
		float *calcFFT();

		// Get 256 floats of wave data for visualization. Visualization has to be enabled before use.
		float *getWave();

		// Get approximate volume for output channel for visualization. Visualization has to be enabled before use.
		float getApproximateVolume(unsigned int aChannel);

		// Get number of immediate child voices to this bus
		unsigned int getActiveVoiceCount();

		// Get current the resampler for this bus
		unsigned int getResampler();
		// Set the resampler for this bus
		void setResampler(unsigned int aResampler);
	public:
		// The live instance, or NULL while the bus is not playing. The engine
		// can delete the bus voice without going through Bus (stopAll, stop()
		// on the bus handle, an outer bus stopping, a scheduled stop on the
		// audio thread), so ~BusInstance clears it. Only read or written with
		// the audio mutex held.
		BusInstance *mInstance;
		unsigned int mChannelHandle;
		unsigned int mResampler;
		// FFT output data
		float mFFTData[256];
		// Snapshot of wave data for visualization
		float mWaveData[256];
		// Read by the audio thread under the audio mutex; see setAudioTap.
		BusAudioTap *mAudioTap;
		// Internal: find the bus' channel
		void findBusHandle();
		// ###### flutter_soloud local patch (per-bus visualization) ######
		// Internal: findBusHandle() with the audio mutex already held.
		void findBusHandle_internal();
		// Internal: the handle to play a sound through, 0 if not playing.
		handle getPlayHandle_internal();
	};
};

#endif