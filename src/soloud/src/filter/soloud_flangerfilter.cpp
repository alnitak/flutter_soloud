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
#include <string.h>
#include "soloud.h"
#include "soloud_flangerfilter.h"

namespace SoLoud
{
	FlangerFilterInstance::FlangerFilterInstance(FlangerFilter *aParent)
	{
		mParent = aParent;
		mBuffer = 0;
		mBufferLength = 0;
		mBufferChannels = 0;
		mOffset = 0;
		mIndex = 0;
		initParams(3);
		mParam[FlangerFilter::WET] = 1;
		mParam[FlangerFilter::FREQ] = mParent->mFreq;
		mParam[FlangerFilter::DELAY] = mParent->mDelay;
	}

	void FlangerFilterInstance::filter(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, unsigned int aChannels, float aSamplerate, double aTime)
	{
		updateParams(aTime);

		if (mBufferLength < mParam[FlangerFilter::DELAY] * aSamplerate ||
			aChannels != mBufferChannels)
		{
			delete[] mBuffer;
			mBufferLength = (int)ceil(mParam[FlangerFilter::DELAY] * aSamplerate);
			mBufferChannels = aChannels;
			mBuffer = new float[mBufferLength * aChannels];
			if (mBuffer == NULL)
			{
				mBufferLength = 0;
				mBufferChannels = 0;
				return;
			}
			memset(mBuffer, 0, sizeof(float) * mBufferLength * aChannels);
		}

		const unsigned int len = mBufferLength;
		if (len == 0 || aSamples == 0)
			return;
		int maxsamples = (int)ceil(mParam[FlangerFilter::DELAY] * aSamplerate);
		const double inc = mParam[FlangerFilter::FREQ] * M_PI * 2 / aSamplerate;
		const double cosInc = cos(inc);
		const double sinInc = sin(inc);
		const float wetHalf = 0.5f * mParam[FlangerFilter::WET];
		const unsigned int startOffset = mOffset % len;

		// ###### flutter_soloud local patch (flanger LFO per frame) ######
		// Every channel runs the LFO over this block's frames from the same
		// phase. Stock SoLoud let each channel carry on from where the
		// previous one ended, so with more than one channel the LFO ran
		// that many times too fast and its phase depended on the block size.
		for (unsigned int i = 0; i < aChannels; i++)
		{
			float *dBuf = mBuffer + (size_t)i * (size_t)len;
			float *aBuf = aBuffer + (size_t)i * (size_t)aBufferSize;
			unsigned int wrOfs = startOffset;
			double c = cos(mIndex);
			double s = sin(mIndex);
			for (unsigned int j = 0; j < aSamples; j++)
			{
				unsigned int delay = (unsigned int)((int)floor(maxsamples * (1.0 + c)) / 2);
				// ###### flutter_soloud local patch (full flanger delay) ######
				if (delay > len)
					delay %= len;
				const double nextC = c * cosInc - s * sinInc;
				s = s * cosInc + c * sinInc;
				c = nextC;

				const float in = aBuf[j];
				// ###### flutter_soloud local patch (full flanger delay) ######
				// Zero and a full revolution name the same slot. Only the
				// latter needs its old sample before we overwrite it.
				const unsigned int rdOfs = (wrOfs >= delay) ? (wrOfs - delay) : (wrOfs + len - delay);
				const float delayed = delay == 0 ? in : dBuf[rdOfs];
				dBuf[wrOfs] = in;
				aBuf[j] = in + (delayed - in) * wetHalf;
				if (++wrOfs >= len)
					wrOfs = 0;
			}
		}
		mIndex += inc * (double)aSamples;
		mOffset = (startOffset + aSamples) % len;
	}

	// ###### flutter_soloud local patch (seek drops the delay) ######
	void FlangerFilterInstance::dropDelayedAudio()
	{
		if (mBuffer)
			memset(mBuffer, 0, sizeof(float) * (size_t)mBufferLength * (size_t)mBufferChannels);
	}

	// ###### flutter_soloud local patch (filter tail) ######
	unsigned int FlangerFilterInstance::heldFrames() const
	{
		return mBuffer ? mBufferLength : 0;
	}

	struct FlangerFilterSnapshot : public FilterStateSnapshot
	{
		float *mBuffer;
		unsigned int mBufferLength;
		unsigned int mBufferChannels;
		unsigned int mOffset;
		double mIndex;
		uint64_t mParamChanged;
		float mParam[3];
		Fader mParamFader[3];
		FlangerFilterSnapshot() : mBuffer(0), mBufferLength(0), mBufferChannels(0), mOffset(0), mIndex(0), mParamChanged(0) {}
		size_t floats() const { return (size_t)mBufferLength * (size_t)mBufferChannels; }
		virtual ~FlangerFilterSnapshot() { delete[] mBuffer; }
	};

	static const char kFlangerSnapshotKind = 0;

	// Copies everything but the delay line, which the callers size.
	static void fillFlangerSnapshot(FlangerFilterSnapshot *s, unsigned int aBufferLength,
		unsigned int aBufferChannels, unsigned int aOffset, double aIndex,
		uint64_t aParamChanged, const float *aParam, const Fader *aParamFader)
	{
		s->mKind = &kFlangerSnapshotKind;
		s->mBufferLength = aBufferLength;
		s->mBufferChannels = aBufferChannels;
		s->mOffset = aOffset;
		s->mIndex = aIndex;
		s->mParamChanged = aParamChanged;
		for (int i = 0; i < 3; i++)
		{
			s->mParam[i] = aParam[i];
			s->mParamFader[i] = aParamFader[i];
		}
	}

	FilterStateSnapshot *FlangerFilterInstance::captureState()
	{
		FlangerFilterSnapshot *s = new FlangerFilterSnapshot();
		fillFlangerSnapshot(s, mBufferLength, mBufferChannels, mOffset, mIndex, mParamChanged, mParam, mParamFader);
		// The delay line holds every channel (see mBufferChannels).
		if (mBuffer && s->floats() > 0)
		{
			s->mBuffer = new float[s->floats()];
			memcpy(s->mBuffer, mBuffer, sizeof(float) * s->floats());
		}
		return s;
	}

	bool FlangerFilterInstance::captureStateInto(FilterStateSnapshot *aState)
	{
		if (aState == NULL || aState->mKind != &kFlangerSnapshotKind)
			return false;
		FlangerFilterSnapshot *s = static_cast<FlangerFilterSnapshot *>(aState);
		const size_t floats = (size_t)mBufferLength * (size_t)mBufferChannels;
		const bool hasBuffer = mBuffer && floats > 0;
		// The delay line must match in size (or both be absent).
		if (hasBuffer != (s->mBuffer != 0) || (hasBuffer && s->floats() != floats))
			return false;
		fillFlangerSnapshot(s, mBufferLength, mBufferChannels, mOffset, mIndex, mParamChanged, mParam, mParamFader);
		if (hasBuffer)
			memcpy(s->mBuffer, mBuffer, sizeof(float) * floats);
		return true;
	}

	void FlangerFilterInstance::restoreState(FilterStateSnapshot *aSnapshot)
	{
		FlangerFilterSnapshot *s = static_cast<FlangerFilterSnapshot *>(aSnapshot);
		mOffset = s->mOffset;
		mIndex = s->mIndex;
		mParamChanged = s->mParamChanged;
		for (int i = 0; i < 3; i++)
		{
			mParam[i] = s->mParam[i];
			mParamFader[i] = s->mParamFader[i];
		}
		if (s->mBuffer && s->floats() > 0)
		{
			// Same layout as the snapshot: mBufferLength floats per channel.
			if (mBufferLength != s->mBufferLength ||
				mBufferChannels != s->mBufferChannels || mBuffer == 0)
			{
				delete[] mBuffer;
				mBufferLength = s->mBufferLength;
				mBufferChannels = s->mBufferChannels;
				mBuffer = new float[s->floats()];
			}
			memcpy(mBuffer, s->mBuffer, sizeof(float) * s->floats());
		}
		else if (mBuffer)
		{
			// The snapshot predates the first block, when the delay line was
			// still empty: silence the live one rather than replay what it
			// heard since. Its storage is kept, so nothing is allocated here.
			memset(mBuffer, 0, sizeof(float) * (size_t)mBufferLength * (size_t)mBufferChannels);
		}
	}

	FlangerFilterInstance::~FlangerFilterInstance()
	{
		delete[] mBuffer;
	}

	FlangerFilter::FlangerFilter()
	{
		mDelay = 0.005f;
		mFreq = 10;
	}

	result FlangerFilter::setParams(float aDelay, float aFreq)
	{
		if (aDelay <= 0 || aFreq <= 0)
			return INVALID_PARAMETER;

		mDelay = aDelay;
		mFreq = aFreq;
		
		return 0;
	}

	int FlangerFilter::getParamCount()
	{
		return 3;
	}

	const char* FlangerFilter::getParamName(unsigned int aParamIndex)
	{
		if (aParamIndex > 2)
			return 0;
		const char *names[3] = {
			"Wet",
			"Delay",
			"Freq"
		};
		return names[aParamIndex];
	}

	unsigned int FlangerFilter::getParamType(unsigned int aParamIndex)
	{
		return FLOAT_PARAM;
	}

	float FlangerFilter::getParamMax(unsigned int aParamIndex)
	{
		switch (aParamIndex)
		{
		case DELAY: return 0.1f;
		case FREQ: return 100;
		}
		return 1;
	}

	float FlangerFilter::getParamMin(unsigned int aParamIndex)
	{
		if (aParamIndex == WET)
			return 0;
		return 0.001f;
	}

	FilterInstance *FlangerFilter::createInstance()
	{
		return new FlangerFilterInstance(this);
	}
}
