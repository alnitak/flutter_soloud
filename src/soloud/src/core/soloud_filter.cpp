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

#include <atomic>

#include "soloud.h"
#include <cstdio>
#include <cstring>

namespace SoLoud
{

	int Filter::getParamCount()
	{
		return 1; // there's always WET
	}

	const char* Filter::getParamName(unsigned int aParamIndex)
	{
		return "Wet";
	}

	unsigned int Filter::getParamType(unsigned int aParamIndex)
	{
		return Filter::FLOAT_PARAM;
	}
	
	float Filter::getParamMax(unsigned int aParamIndex)
	{
		return 1;
	}

	float Filter::getParamMin(unsigned int aParamIndex)
	{
		return 0;
	}

	Filter::Filter()
	{
		// ###### flutter_soloud local patch (filter fade) ######
		mFadedOut = false;
	}

	Filter::~Filter()
	{
	}
	
	FilterInstance::FilterInstance()
	{
		// ###### flutter_soloud local patch (mix checkpoints) ######
		static std::atomic<unsigned long long> nextInstanceId(1);
		mInstanceId = nextInstanceId.fetch_add(1, std::memory_order_relaxed);
		mNumParams = 0;
		mParamChanged = 0;
		mParam = 0;
		mParamFader = 0;
		// ###### flutter_soloud local patch (filter fade) ######
		mFadeGain = 1.0f;
		mFadeTarget = 1.0f;
		mFadeTime = 0;
		mSourceSamplerate = 0;
	}

	// ###### flutter_soloud local patch (filter fade) ######
	void FilterInstance::fade(bool aOn, time aTime)
	{
		mFadeTarget = aOn ? 1.0f : 0.0f;
		// Written so that a NaN is a jump too.
		if (aTime > 0)
		{
			mFadeTime = aTime;
		}
		else
		{
			mFadeTime = 0;
			mFadeGain = mFadeTarget;
		}
	}

	// ###### flutter_soloud local patch (filter fade) ######
	void FilterInstance::filterFaded(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, unsigned int aChannels, float aSamplerate, time aTime, float *aDry, size_t aDrySize)
	{
		if (mFadeGain == mFadeTarget)
		{
			// At rest: the filter, or nothing.
			if (mFadeGain > 0)
				filter(aBuffer, aSamples, aBufferSize, aChannels, aSamplerate, aTime);
			return;
		}

		// The part of the way each sample covers.
		const double step = (mFadeTime > 0 && aSamplerate > 0)
			? 1.0 / (mFadeTime * (double)aSamplerate)
			: 1.0;
		if (aDry == NULL || (size_t)aSamples * aChannels > aDrySize || !(step < 1.0))
		{
			mFadeGain = mFadeTarget;
			if (mFadeGain > 0)
				filter(aBuffer, aSamples, aBufferSize, aChannels, aSamplerate, aTime);
			return;
		}

		unsigned int c, k;
		for (c = 0; c < aChannels; c++)
			memcpy(aDry + (size_t)c * aSamples, aBuffer + (size_t)c * aBufferSize, sizeof(float) * aSamples);

		filter(aBuffer, aSamples, aBufferSize, aChannels, aSamplerate, aTime);

		// Sample k gets the gain after k + 1 steps, counted from the gain
		// this call started with: the sum of the steps one by one would
		// round differently from one buffer size to another.
		const double from = mFadeGain;
		const bool up = mFadeTarget > mFadeGain;
		for (c = 0; c < aChannels; c++)
		{
			float *wet = aBuffer + (size_t)c * aBufferSize;
			const float *dry = aDry + (size_t)c * aSamples;
			for (k = 0; k < aSamples; k++)
			{
				double g = up ? from + step * (double)(k + 1) : from - step * (double)(k + 1);
				if (g > 1.0)
					g = 1.0;
				else if (g < 0.0)
					g = 0.0;
				wet[k] = dry[k] + (wet[k] - dry[k]) * (float)g;
			}
		}
		const double end = up ? from + step * (double)aSamples : from - step * (double)aSamples;
		if (up ? end >= 1.0 : end <= 0.0)
			mFadeGain = mFadeTarget;
		else
			mFadeGain = (float)end;
	}

	result FilterInstance::initParams(int aNumParams)
	{		
		mNumParams = aNumParams;
		delete[] mParam;
		delete[] mParamFader;
		mParam = new float[mNumParams];
		mParamFader = new Fader[mNumParams];

		if (mParam == NULL || mParamFader == NULL)
		{
			delete[] mParam;
			delete[] mParamFader;
			mParam = NULL;
			mParamFader = NULL;
			mNumParams = 0;
			return OUT_OF_MEMORY;
		}

		unsigned int i;
		for (i = 0; i < mNumParams; i++)
		{
			mParam[i] = 0;
			mParamFader[i].mActive = 0;
		}
		mParam[0] = 1; // set 'wet' to 1

		return 0;
	}

	void FilterInstance::updateParams(double aTime)
	{
		unsigned int i;
		for (i = 0; i < mNumParams; i++)
		{
			if (mParamFader[i].mActive > 0)
			{
				mParamChanged |= 1ULL << (i < 63 ? i : 63);
				mParam[i] = mParamFader[i].get(aTime);
			}
		}
	}

	FilterInstance::~FilterInstance()
	{
		delete[] mParam;
		delete[] mParamFader;
	}

	void FilterInstance::setFilterParameter(unsigned int aAttributeId, float aValue)
	{
		if (aAttributeId >= mNumParams)
			return;

		mParamFader[aAttributeId].mActive = 0;
		mParam[aAttributeId] = aValue;
		mParamChanged |= 1ULL << (aAttributeId < 63 ? aAttributeId : 63);
	}

	void FilterInstance::fadeFilterParameter(unsigned int aAttributeId, float aTo, double aTime, double aStartTime)
	{
		if (aAttributeId >= mNumParams)
			return;

		if (aTime <= 0 || aTo == mParam[aAttributeId])
		{
			setFilterParameter(aAttributeId, aTo);
			return;
		}

		mParamFader[aAttributeId].set(mParam[aAttributeId], aTo, aTime, aStartTime);
	}

	void FilterInstance::oscillateFilterParameter(unsigned int aAttributeId, float aFrom, float aTo, double aTime, double aStartTime)
	{
		if (aAttributeId >= mNumParams)
			return;

		if (aTime <= 0 || aFrom == aTo)
		{
			setFilterParameter(aAttributeId, aTo);
			return;
		}

		mParamFader[aAttributeId].setLFO(aFrom, aTo, aTime, aStartTime);
	}

	float FilterInstance::getFilterParameter(unsigned int aAttributeId)
	{
		if (aAttributeId >= mNumParams)
			return 0;

		return mParam[aAttributeId];
	}

	void FilterInstance::filter(float *aBuffer, unsigned int aSamples, unsigned int aBufferSize, unsigned int aChannels, float aSamplerate, double aTime)
	{
		unsigned int i;
		for (i = 0; i < aChannels; i++)
		{
			filterChannel(aBuffer + i * aBufferSize, aSamples, aSamplerate, aTime, i, aChannels);
		}
	}

	void FilterInstance::filterChannel(float * /*aBuffer*/, unsigned int /*aSamples*/, float /*aSamplerate*/, double /*aTime*/, unsigned int /*aChannel*/, unsigned int /*aChannels*/)
	{
	}

};

