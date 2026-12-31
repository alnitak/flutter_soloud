/*
SoLoud audio engine
Copyright (c) 2013-2018 Jari Komppa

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

#ifndef SOLOUD_WAV_H
#define SOLOUD_WAV_H

#include "soloud.h"
#include "soloud_repeat.h"

namespace SoLoud
{
	class Wav;
	class File;
	class MemoryFile;

	class WavInstance : public AudioSourceInstance
	{
		Wav *mParent;
		unsigned int mOffset;
		// ###### flutter_soloud local patch (repeating voice) ######
		// The decoded data can be read from any number of places at once, so
		// one voice plays every pass of a repetition (see setRepeat).
		RepeatTimeline mRepeat;
		unsigned int getRepeatedAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
	public:
		WavInstance(Wav *aParent);
		virtual unsigned int getAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
		virtual result rewind();
		virtual result seek(double aSeconds, float* mScratch, unsigned int mScratchSize);
		virtual bool hasEnded();
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// The wav data is fully decoded in memory, so the consumption state is
		// exactly mOffset; snapshot/restore make the source re-mixable.
		virtual SourceStateSnapshot *captureSourceState();
		virtual void restoreSourceState(SourceStateSnapshot *aState);
		virtual bool captureSourceStateInto(SourceStateSnapshot *aState);
		// ###### flutter_soloud local patch (retired voices) ######
		// An instance is a position in the decoded data and nothing else.
		virtual bool canBeRetired() { return true; }
		// ###### flutter_soloud local patch (repeating voice) ######
		virtual result setRepeat(time aEvery);
		virtual result stopRepeat();
		// ###### flutter_soloud local patch (reverse) ######
		virtual bool canReverse();
		virtual uint64_t sourceFrames();
		// ###### flutter_soloud local patch (scratch) ######
		virtual unsigned int readFrames(uint64_t aFirst, float *aBuffer, unsigned int aCount, unsigned int aStride);
	};

	class Wav : public AudioSource
	{
		result loadwav(MemoryFile *aReader);
		result loadogg(MemoryFile *aReader);
		result loadmp3(MemoryFile *aReader);
		result loadflac(MemoryFile *aReader);
		result loadnative(MemoryFile *aReader);
		result loadnativefile(const char *aFilename);
		result testAndLoadFile(MemoryFile *aReader);
	public:
		float *mData;
		unsigned int mSampleCount;
		unsigned int mActualSampleCount; // Actual decoded samples (may differ from mSampleCount for OGG)

		Wav();
		virtual ~Wav();
		result load(const char *aFilename);
		result loadMem(const unsigned char *aMem, unsigned int aLength, bool aCopy = false, bool aTakeOwnership = true);
		result loadFile(File *aFile);
		result loadRawWave8(unsigned char *aMem, unsigned int aLength, float aSamplerate = 44100.0f, unsigned int aChannels = 1);
		result loadRawWave16(short *aMem, unsigned int aLength, float aSamplerate = 44100.0f, unsigned int aChannels = 1);
		result loadRawWave(float *aMem, unsigned int aLength, float aSamplerate = 44100.0f, unsigned int aChannels = 1, bool aCopy = false, bool aTakeOwnership = true);

		virtual AudioSourceInstance *createInstance();
		time getLength();
		// ###### flutter_soloud local patch (repeating voice) ######
		virtual result checkRepeat(time aEvery, float aSpeed);
		// ###### flutter_soloud local patch (reverse) ######
		virtual result checkReverse();
	};
};

#endif
