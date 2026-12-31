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

#include <math.h>
#include "soloud_internal.h"

// 3d audio operations

namespace SoLoud
{
	struct vec3
	{
		float mX, mY, mZ;

		bool null()
		{
			if (mX == 0 && mY == 0 && mZ == 0)
				return true;
			return false;
		}

		void neg()
		{
			mX = -mX;
			mY = -mY;
			mZ = -mZ;
		}

		float mag()
		{
			return sqrtf(mX * mX + mY * mY + mZ * mZ);
		}
		
		void normalize()
		{
			float m2 = mX * mX + mY * mY + mZ * mZ;
			if (m2 == 0.0f)
			{
				mX = mY = mZ = 0;
				return;
			}
			float invM = 1.0f / sqrtf(m2);
			mX *= invM;
			mY *= invM;
			mZ *= invM;
		}
		
		float dot(const vec3 &a)
		{
			return mX * a.mX + mY * a.mY + mZ * a.mZ;
		}
		
		vec3 sub(const vec3 &a)
		{
			vec3 r;
			r.mX = mX - a.mX;
			r.mY = mY - a.mY;
			r.mZ = mZ - a.mZ;
			return r;
		}

		vec3 cross(const vec3 &a)
		{
			vec3 r;

			r.mX = mY * a.mZ - a.mY * mZ;
			r.mY = mZ * a.mX - a.mZ * mX;
			r.mZ = mX * a.mY - a.mX * mY;

			return r;
		}
	};

	struct mat3
	{
		vec3 m[3];

		vec3 mul(const vec3 &a)
		{
			vec3 r;

			r.mX = m[0].mX * a.mX + m[0].mY * a.mY + m[0].mZ * a.mZ;
			r.mY = m[1].mX * a.mX + m[1].mY * a.mY + m[1].mZ * a.mZ;
			r.mZ = m[2].mX * a.mX + m[2].mY * a.mY + m[2].mZ * a.mZ;

			return r;
		}

		void lookatRH(const vec3 &at, vec3 up)
		{
			vec3 z = at;
			z.normalize();
			vec3 x = up.cross(z);
			x.normalize();
			vec3 y = z.cross(x);
			m[0] = x;
			m[1] = y;
			m[2] = z;
		}

		void lookatLH(const vec3 &at, vec3 up)
		{
			vec3 z = at;
			z.normalize();
			vec3 x = up.cross(z);
			x.normalize();
			vec3 y = z.cross(x);
			x.neg();  // flip x
			m[0] = x;
			m[1] = y;
			m[2] = z;
		}
	};

#ifndef MIN
#define MIN(a,b) ((a) < (b)) ? (a) : (b)
#endif

#ifndef MAX
#define MAX(a,b) ((a) > (b)) ? (a) : (b)
#endif

	float doppler(vec3 aDeltaPos, const vec3 &aSrcVel, const vec3 &aDstVel, float aFactor, float aSoundSpeed)
	{
		float deltamag = aDeltaPos.mag();
		if (deltamag == 0)
			return 1.0f;
		// flutter_soloud: the caller passes the listener-to-source vector,
		// but the OpenAL-style formula below wants source-to-listener
		// (an approaching source/listener must raise the pitch). Flip it.
		aDeltaPos.neg();
		float vls = aDeltaPos.dot(aDstVel) / deltamag;
		float vss = aDeltaPos.dot(aSrcVel) / deltamag;
		float maxspeed = aSoundSpeed / aFactor;
		vss = MIN(vss, maxspeed);
		vls = MIN(vls, maxspeed);
		const float ratio = (aSoundSpeed - aFactor * vls) / (aSoundSpeed - aFactor * vss);
		// flutter_soloud: an infinite factor or speed gives inf * 0 and 0 / 0
		// here. The ratio scales the voice's sample rate, so a NaN would reach
		// the mixer's float -> int step conversion: no shift instead.
		if (!(ratio == ratio) || ratio > 3.4e38f || ratio < -3.4e38f)
			return 1.0f;
		return ratio;
	}

	float attenuateInvDistance(float aDistance, float aMinDistance, float aMaxDistance, float aRolloffFactor)
	{
		float distance = MAX(aDistance, aMinDistance);
		distance = MIN(distance, aMaxDistance);
		const float denominator = aMinDistance + aRolloffFactor * (distance - aMinDistance);
		// flutter_soloud: with a min (and so a clamped) distance of 0 this is
		// 0 / 0. The source is then at the min distance: full volume.
		if (denominator <= 0)
			return 1;
		return aMinDistance / denominator;
	}

	float attenuateLinearDistance(float aDistance, float aMinDistance, float aMaxDistance, float aRolloffFactor)
	{
		float distance = MAX(aDistance, aMinDistance);
		distance = MIN(distance, aMaxDistance);
		// flutter_soloud: min == max (0 / 0) leaves no range to fade over.
		if (aMaxDistance <= aMinDistance)
			return 1;
		return 1 - aRolloffFactor * (distance - aMinDistance) / (aMaxDistance - aMinDistance);
	}

	float attenuateExponentialDistance(float aDistance, float aMinDistance, float aMaxDistance, float aRolloffFactor)
	{
		float distance = MAX(aDistance, aMinDistance);
		distance = MIN(distance, aMaxDistance);
		// flutter_soloud: a min distance of 0 makes this 0 / 0 (see above).
		if (aMinDistance <= 0)
			return 1;
		return powf(distance / aMinDistance, -aRolloffFactor);
	}

	void Soloud::update3dVoices_internal(unsigned int *aVoiceArray, unsigned int aVoiceCount)
	{
		vec3 speaker[MAX_CHANNELS];

		int i;
		for (i = 0; i < (signed)mChannels; i++)
		{
			speaker[i].mX = m3dSpeakerPosition[3 * i + 0];
			speaker[i].mY = m3dSpeakerPosition[3 * i + 1];
			speaker[i].mZ = m3dSpeakerPosition[3 * i + 2];
			speaker[i].normalize();
		}
		for (; i < MAX_CHANNELS; i++)
		{
			speaker[i].mX = 0;
			speaker[i].mY = 0;
			speaker[i].mZ = 0;
		}

		vec3 lpos, lvel, at, up;
		at.mX = m3dAt[0];
		at.mY = m3dAt[1];
		at.mZ = m3dAt[2];
		up.mX = m3dUp[0];
		up.mY = m3dUp[1];
		up.mZ = m3dUp[2];
		lpos.mX = m3dPosition[0];
		lpos.mY = m3dPosition[1];
		lpos.mZ = m3dPosition[2];
		lvel.mX = m3dVelocity[0];
		lvel.mY = m3dVelocity[1];
		lvel.mZ = m3dVelocity[2];
		mat3 m;
		if (mFlags & LEFT_HANDED_3D)
		{
			m.lookatLH(at, up);
		}
		else
		{
			m.lookatRH(at, up);
		}

		for (i = 0; i < (signed)aVoiceCount; i++)
		{
			AudioSourceInstance3dData * v = &m3dData[aVoiceArray[i]];

			float vol = 1;

			// custom collider
			if (v->mCollider)
			{
				vol *= v->mCollider->collide(this, v, v->mColliderData);
			}

			vec3 pos, vel;
			pos.mX = v->m3dPosition[0];
			pos.mY = v->m3dPosition[1];
			pos.mZ = v->m3dPosition[2];

			vel.mX = v->m3dVelocity[0];
			vel.mY = v->m3dVelocity[1];
			vel.mZ = v->m3dVelocity[2];

			if (!(v->mFlags & AudioSourceInstance::LISTENER_RELATIVE))
			{
				pos = pos.sub(lpos);
			}

			float dist = pos.mag();

			// attenuation

			if (v->mAttenuator)
			{
				vol *= v->mAttenuator->attenuate(dist, v->m3dMinDistance, v->m3dMaxDistance, v->m3dAttenuationRolloff);
			}
			else
			{
				switch (v->m3dAttenuationModel)
				{
				case AudioSource::INVERSE_DISTANCE:
					vol *= attenuateInvDistance(dist, v->m3dMinDistance, v->m3dMaxDistance, v->m3dAttenuationRolloff);
					break;
				case AudioSource::LINEAR_DISTANCE:
					vol *= attenuateLinearDistance(dist, v->m3dMinDistance, v->m3dMaxDistance, v->m3dAttenuationRolloff);
					break;
				case AudioSource::EXPONENTIAL_DISTANCE:
					vol *= attenuateExponentialDistance(dist, v->m3dMinDistance, v->m3dMaxDistance, v->m3dAttenuationRolloff);
					break;
				default:
					//case AudioSource::NO_ATTENUATION:
					break;
				}
			}

			// cone

			// (todo) vol *= conev;

			// doppler
			v->mDopplerValue = doppler(pos, vel, lvel, v->m3dDopplerFactor, m3dSoundSpeed);

			// panning
			pos = m.mul(pos);
			pos.normalize();

			// Apply volume to channels based on speaker vectors
			int j;
			for (j = 0; j < (signed)mChannels; j++)
			{
				float speakervol = (speaker[j].dot(pos) + 1) / 2;
				if (speaker[j].null())
					speakervol = 1;
				// Different speaker "focus" calculations to try, if the default "bleeds" too much..
				//speakervol = (speakervol * speakervol + speakervol) / 2;
				//speakervol = speakervol * speakervol;
				// flutter_soloud: upstream stores vol * speakervol here, but vol
				// also goes into m3dVolume (-> mOverallVolume), and the mixer
				// multiplies both, so attenuation was applied twice.
				v->mChannelVolume[j] = speakervol;
			}
			for (; j < MAX_CHANNELS; j++)
			{
				v->mChannelVolume[j] = 0;
			}

			v->m3dVolume = vol;
		}
	}

	void Soloud::update3dAudio()
	{
		unsigned int voicecount = 0;
		unsigned int voices[VOICE_COUNT];

		// Step 1 - find voices that need 3d processing
		lockAudioMutex_internal();
		int i;
		for (i = 0; i < (signed)mHighestVoice; i++)
		{
			if (mVoice[i] && mVoice[i]->mFlags & AudioSourceInstance::PROCESS_3D)
			{
				voices[voicecount] = i;
				voicecount++;
				m3dData[i].mFlags = mVoice[i]->mFlags;
			}
		}
		unlockAudioMutex_internal();

		// Step 2 - do 3d processing

		update3dVoices_internal(voices, voicecount);

		// Step 3 - update SoLoud voices

		lockAudioMutex_internal();
		for (i = 0; i < (int)voicecount; i++)
		{
			AudioSourceInstance3dData * v = &m3dData[voices[i]];
			AudioSourceInstance * vi = mVoice[voices[i]];
			if (vi)
			{
				updateVoiceRelativePlaySpeed_internal(voices[i]);
				updateVoiceVolume_internal(voices[i]);
				int j;
				for (j = 0; j < MAX_CHANNELS; j++)
				{
					vi->mChannelVolume[j] = v->mChannelVolume[j];
				}

				if (vi->mOverallVolume < 0.001f)
				{
					// Inaudible.
					vi->mFlags |= AudioSourceInstance::INAUDIBLE;

					if (vi->mFlags & AudioSourceInstance::INAUDIBLE_KILL)
					{
						stopVoice_internal(voices[i]);
					}
				}
				else
				{
					vi->mFlags &= ~AudioSourceInstance::INAUDIBLE;
				}
			}
		}

		mActiveVoiceDirty = true;
		unlockAudioMutex_internal();
	}


	static void configureLoopingLocked_internal(AudioSourceInstance *aVoice, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset)
	{
		if (!aLooping)
			return;
		aVoice->mFlags |= AudioSourceInstance::LOOPING;
		if (aLoopStartOffset >= 0 || aLoopEndOffset >= 0)
		{
			if (aLoopStartOffset >= 0) aVoice->mLoopStartFrame = aLoopStartOffset;
			if (aLoopEndOffset >= 0) aVoice->mLoopEndFrame = aLoopEndOffset;
		}
		else
		{
			aVoice->mLoopPoint = aLoopPoint < 0 ? 0 : aLoopPoint;
			aVoice->mLoopEndPoint = (aLoopEndPoint > aVoice->mLoopPoint) ? aLoopEndPoint : 0;
		}
	}

	handle Soloud::play3d(AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX, float aVelY, float aVelZ, float aVolume, bool aPaused, unsigned int aBus, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (birth stretch) ######
		if (!BirthStretch::accepts(aPreservePitch))
			return 0;
		// ###### flutter_soloud local patch (reverse) ######
		if (!checkReverse_internal(aSound, aScale, 0, aPreservePitch))
			return 0;

		if (aSound.mFlags & AudioSource::SINGLE_INSTANCE)
		{
			aSound.stop();
		}
		// ###### flutter_soloud local patch (source engine pointer) ######
		bindSourceEngine_internal(*this, aSound);
		SoLoud::AudioSourceInstance *instance = aSound.createInstance();

		// ###### flutter_soloud local patch (birth stretch) ######
		// The stretch of a voice born with its pitch kept is made first,
		// with the mutex released (BirthStretch). What the voice does not
		// take goes once the mutex is released again.
		BirthStretch birth(aPreservePitch);
		if (!lockAudioMutexForBirth_internal(birth, aSound, instance))
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		int v = insertVoice_internal(aSound, instance, aVolume, 0, 1, aBus);
		if (v < 0)
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		handle h = getHandleFromVoice_internal(v);
		if (aScale != 1.0f && aScale != 0.0f)
		{
			setVoiceRelativePlaySpeed_internal(v, fabsf(aScale));
		}
		configureLoopingLocked_internal(mVoice[v], aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset);
		// ###### flutter_soloud local patch (reverse) ######
		if (!setVoiceBackwards_internal(v, aScale))
		{
			unlockAudioMutex_internal();
			return 0;
		}

		m3dData[v].mHandle = h;
		mVoice[v]->mFlags |= AudioSourceInstance::PROCESS_3D;
		m3dData[v].m3dPosition[0] = aPosX;
		m3dData[v].m3dPosition[1] = aPosY;
		m3dData[v].m3dPosition[2] = aPosZ;
		m3dData[v].m3dVelocity[0] = aVelX;
		m3dData[v].m3dVelocity[1] = aVelY;
		m3dData[v].m3dVelocity[2] = aVelZ;

		int samples = 0;
		if (aSound.mFlags & AudioSource::DISTANCE_DELAY)
		{
			vec3 pos;
			pos.mX = aPosX;
			pos.mY = aPosY;
			pos.mZ = aPosZ;
			if (!(mVoice[v]->mFlags & AudioSource::LISTENER_RELATIVE))
			{
				pos.mX -= m3dPosition[0];
				pos.mY -= m3dPosition[1];
				pos.mZ -= m3dPosition[2];
			}
			float dist = pos.mag();
			samples += (int)floorf((dist / m3dSoundSpeed) * (float)mSamplerate);
		}

		unsigned int uv = (unsigned int)v;
		update3dVoices_internal(&uv, 1);
		updateVoiceRelativePlaySpeed_internal(v);
		int j;
		for (j = 0; j < MAX_CHANNELS; j++)
		{
			mVoice[v]->mChannelVolume[j] = m3dData[v].mChannelVolume[j];
		}

		updateVoiceVolume_internal(v);
		
		// Fix initial voice volume ramp up
		int i;
		for (i = 0; i < MAX_CHANNELS; i++)
		{
			mVoice[v]->mCurrentChannelVolume[i] = mVoice[v]->mChannelVolume[i] * mVoice[v]->mOverallVolume;
		}

		if (mVoice[v]->mOverallVolume < 0.01f)
		{
			// Inaudible.
			mVoice[v]->mFlags |= AudioSourceInstance::INAUDIBLE;

			if (mVoice[v]->mFlags & AudioSourceInstance::INAUDIBLE_KILL)
			{
				stopVoice_internal(v);
			}
		}
		else
		{
			mVoice[v]->mFlags &= ~AudioSourceInstance::INAUDIBLE;
		}
		mActiveVoiceDirty = true;
		if (mVoice[v])
		{
			// ###### flutter_soloud local patch (birth stretch) ######
			// Not for a voice stopped above, inaudible. Before its birth is
			// recorded.
			installBirthStretch_internal(birth, v);
			mVoice[v]->mDelaySamples = samples > 0 ? (unsigned int)samples : 0;
			setVoicePause_internal(v, aPaused ? 1 : 0);
			if (mRenderRing.isInited())
			{
				journalBirth_internal(v, mStreamTime + (time)mVoice[v]->mDelaySamples / (time)mSamplerate);
			}
		}
		unlockAudioMutex_internal();
		return h;
	}

	handle Soloud::play3dClocked(time aSoundTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX, float aVelY, float aVelZ, float aVolume, unsigned int aBus, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (birth stretch) ######
		if (!BirthStretch::accepts(aPreservePitch))
			return 0;
		// ###### flutter_soloud local patch (repeating voice) ######
		if (!checkRepeat_internal(aSound, aRepeatEvery, aScale, aLooping))
			return 0;
		// ###### flutter_soloud local patch (reverse) ######
		if (!checkReverse_internal(aSound, aScale, aRepeatEvery, aPreservePitch))
			return 0;

		if (aSound.mFlags & AudioSource::SINGLE_INSTANCE)
		{
			aSound.stop();
		}
		// ###### flutter_soloud local patch (source engine pointer) ######
		bindSourceEngine_internal(*this, aSound);
		SoLoud::AudioSourceInstance *instance = aSound.createInstance();

		// ###### flutter_soloud local patch (birth stretch) ######
		// The stretch of a voice born with its pitch kept is made first,
		// with the mutex released (BirthStretch). What the voice does not
		// take goes once the mutex is released again.
		BirthStretch birth(aPreservePitch);
		if (!lockAudioMutexForBirth_internal(birth, aSound, instance))
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		int v = insertVoice_internal(aSound, instance, aVolume, 0, 1, aBus);
		if (v < 0)
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		handle h = getHandleFromVoice_internal(v);
		if (aScale != 1.0f && aScale != 0.0f)
		{
			setVoiceRelativePlaySpeed_internal(v, fabsf(aScale));
		}
		if (!setVoiceRepeat_internal(v, aRepeatEvery))
		{
			unlockAudioMutex_internal();
			return 0;
		}
		configureLoopingLocked_internal(mVoice[v], aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset);
		// ###### flutter_soloud local patch (reverse) ######
		if (!setVoiceBackwards_internal(v, aScale))
		{
			unlockAudioMutex_internal();
			return 0;
		}

		m3dData[v].mHandle = h;
		mVoice[v]->mFlags |= AudioSourceInstance::PROCESS_3D;
		m3dData[v].m3dPosition[0] = aPosX;
		m3dData[v].m3dPosition[1] = aPosY;
		m3dData[v].m3dPosition[2] = aPosZ;
		m3dData[v].m3dVelocity[0] = aVelX;
		m3dData[v].m3dVelocity[1] = aVelY;
		m3dData[v].m3dVelocity[2] = aVelZ;

		int samples = (int)getClockedDelaySamplesLocked_internal(aSoundTime);
		if (aSound.mFlags & AudioSource::DISTANCE_DELAY)
		{
			vec3 pos;
			pos.mX = aPosX;
			pos.mY = aPosY;
			pos.mZ = aPosZ;
			float dist = pos.mag();
			samples += (int)floorf((dist / m3dSoundSpeed) * (float)mSamplerate);
		}

		unsigned int uv = (unsigned int)v;
		update3dVoices_internal(&uv, 1);
		updateVoiceRelativePlaySpeed_internal(v);
		int j;
		for (j = 0; j < MAX_CHANNELS; j++)
		{
			mVoice[v]->mChannelVolume[j] = m3dData[v].mChannelVolume[j];
		}

		updateVoiceVolume_internal(v);

		// Fix initial voice volume ramp up
		int i;
		for (i = 0; i < MAX_CHANNELS; i++)
		{
			mVoice[v]->mCurrentChannelVolume[i] = mVoice[v]->mChannelVolume[i] * mVoice[v]->mOverallVolume;
		}

		if (mVoice[v]->mOverallVolume < 0.01f)
		{
			// Inaudible.
			mVoice[v]->mFlags |= AudioSourceInstance::INAUDIBLE;

			if (mVoice[v]->mFlags & AudioSourceInstance::INAUDIBLE_KILL)
			{
				stopVoice_internal(v);
			}
		}
		else
		{
			mVoice[v]->mFlags &= ~AudioSourceInstance::INAUDIBLE;
		}
		mActiveVoiceDirty = true;
		if (mVoice[v])
		{
			// ###### flutter_soloud local patch (birth stretch) ######
			// Not for a voice stopped above, inaudible. Before its birth is
			// recorded.
			installBirthStretch_internal(birth, v);
			mVoice[v]->mDelaySamples = samples > 0 ? (unsigned int)samples : 0;
			setVoicePause_internal(v, 0);
			if (mRenderRing.isInited())
			{
				journalBirth_internal(v, mStreamTime + (time)mVoice[v]->mDelaySamples / (time)mSamplerate);
			}
		}
		unlockAudioMutex_internal();
		return h;
	}

	handle Soloud::play3dScheduled(time aEngineTime, AudioSource &aSound, float aPosX, float aPosY, float aPosZ, float aVelX, float aVelY, float aVelZ, float aVolume, unsigned int aBus, float aScale, bool aLooping, time aLoopPoint, time aLoopEndPoint, long long aLoopStartOffset, long long aLoopEndOffset, time aRepeatEvery, time aFadeIn, PreservePitchRequest *aPreservePitch)
	{
		// ###### flutter_soloud local patch (birth stretch) ######
		if (!BirthStretch::accepts(aPreservePitch))
			return 0;
		// ###### flutter_soloud local patch (repeating voice) ######
		if (!checkRepeat_internal(aSound, aRepeatEvery, aScale, aLooping))
			return 0;
		// ###### flutter_soloud local patch (reverse) ######
		if (!checkReverse_internal(aSound, aScale, aRepeatEvery, aPreservePitch))
			return 0;

		if (aSound.mFlags & AudioSource::SINGLE_INSTANCE)
		{
			aSound.stop();
		}
		// ###### flutter_soloud local patch (source engine pointer) ######
		bindSourceEngine_internal(*this, aSound);
		SoLoud::AudioSourceInstance *instance = aSound.createInstance();

		// ###### flutter_soloud local patch (birth stretch) ######
		// The stretch of a voice born with its pitch kept is made first,
		// with the mutex released (BirthStretch). What the voice does not
		// take goes once the mutex is released again.
		BirthStretch birth(aPreservePitch);
		if (!lockAudioMutexForBirth_internal(birth, aSound, instance))
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		int v = insertVoice_internal(aSound, instance, aVolume, 0, 1, aBus);
		if (v < 0)
		{
			delete instance;
			unlockAudioMutex_internal();
			return 0;
		}
		handle h = getHandleFromVoice_internal(v);
		if (aScale != 1.0f && aScale != 0.0f)
		{
			setVoiceRelativePlaySpeed_internal(v, fabsf(aScale));
		}
		if (!setVoiceRepeat_internal(v, aRepeatEvery))
		{
			unlockAudioMutex_internal();
			return 0;
		}
		configureLoopingLocked_internal(mVoice[v], aLooping, aLoopPoint, aLoopEndPoint, aLoopStartOffset, aLoopEndOffset);
		// ###### flutter_soloud local patch (reverse) ######
		if (!setVoiceBackwards_internal(v, aScale))
		{
			unlockAudioMutex_internal();
			return 0;
		}

		m3dData[v].mHandle = h;
		mVoice[v]->mFlags |= AudioSourceInstance::PROCESS_3D;
		m3dData[v].m3dPosition[0] = aPosX;
		m3dData[v].m3dPosition[1] = aPosY;
		m3dData[v].m3dPosition[2] = aPosZ;
		m3dData[v].m3dVelocity[0] = aVelX;
		m3dData[v].m3dVelocity[1] = aVelY;
		m3dData[v].m3dVelocity[2] = aVelZ;

		int samples = (int)getScheduledDelaySamplesLocked_internal(aEngineTime);
		int distanceSamples = 0;
		if (aSound.mFlags & AudioSource::DISTANCE_DELAY)
		{
			vec3 pos;
			pos.mX = aPosX;
			pos.mY = aPosY;
			pos.mZ = aPosZ;
			float dist = pos.mag();
			distanceSamples = (int)floorf((dist / m3dSoundSpeed) * (float)mSamplerate);
			samples += distanceSamples;
		}

		unsigned int uv = (unsigned int)v;
		update3dVoices_internal(&uv, 1);
		updateVoiceRelativePlaySpeed_internal(v);
		int j;
		for (j = 0; j < MAX_CHANNELS; j++)
		{
			mVoice[v]->mChannelVolume[j] = m3dData[v].mChannelVolume[j];
		}

		updateVoiceVolume_internal(v);

		// Fix initial voice volume ramp up
		int i;
		for (i = 0; i < MAX_CHANNELS; i++)
		{
			mVoice[v]->mCurrentChannelVolume[i] = mVoice[v]->mChannelVolume[i] * mVoice[v]->mOverallVolume;
		}

		if (mVoice[v]->mOverallVolume < 0.01f)
		{
			// Inaudible.
			mVoice[v]->mFlags |= AudioSourceInstance::INAUDIBLE;

			if (mVoice[v]->mFlags & AudioSourceInstance::INAUDIBLE_KILL)
			{
				stopVoice_internal(v);
			}
		}
		else
		{
			mVoice[v]->mFlags &= ~AudioSourceInstance::INAUDIBLE;
		}
		mActiveVoiceDirty = true;
		// ###### flutter_soloud local patch (retroactive re-mix) ######
		// As in playScheduled(): with the render-ahead ring, a start time
		// inside the rendered-but-unplayed window (a time behind the playhead
		// clamps to the playhead, so a time of 0 means "now") rolls back and
		// re-mixes the window, so the voice is heard from that time instead
		// of from the next mix quantum. The voice is still paused here, with
		// its speed, loop and 3d gains already set, which is the state
		// retroactiveVoiceStart_internal() expects; the rollback re-applies
		// the 3d state of every voice. A distance delay moves the event later
		// by the time the sound takes to travel.
		// ###### flutter_soloud local patch (fade in) ######
		// Before the start is placed: the record of the birth takes the ramp.
		// ###### flutter_soloud local patch (birth stretch) ######
		// And the stretch, which a voice stopped above, inaudible, does not
		// get.
		if (mVoice[v])
		{
			installBirthStretch_internal(birth, v);
			armFadeIn_internal(v, aFadeIn);
		}
		if (mVoice[v] && mRenderRing.isInited())
		{
			time eventTime = aEngineTime;
			const time playhead = playheadTimeLocked_internal();
			if (eventTime < playhead)
				eventTime = playhead;
			eventTime += (time)distanceSamples / (time)mSamplerate;
			if (retroactiveVoiceStart_internal(v, eventTime, aSound))
			{
				unlockAudioMutex_internal();
				return h;
			}
		}
		if (mVoice[v])
		{
			mVoice[v]->mDelaySamples = samples > 0 ? (unsigned int)samples : 0;
			setVoicePause_internal(v, 0);
			if (mRenderRing.isInited())
			{
				journalBirth_internal(v, mStreamTime + (time)mVoice[v]->mDelaySamples / (time)mSamplerate);
			}
		}
		unlockAudioMutex_internal();
		return h;
	}

	result Soloud::set3dSoundSpeed(float aSpeed)
	{
		if (aSpeed <= 0)
			return INVALID_PARAMETER;
		m3dSoundSpeed = aSpeed;
		return SO_NO_ERROR;
	}

	
	float Soloud::get3dSoundSpeed()
	{
		return m3dSoundSpeed;
	}

	
	void Soloud::set3dListenerParameters(float aPosX, float aPosY, float aPosZ, float aAtX, float aAtY, float aAtZ, float aUpX, float aUpY, float aUpZ, float aVelocityX, float aVelocityY, float aVelocityZ)
	{
		m3dPosition[0] = aPosX;
		m3dPosition[1] = aPosY;
		m3dPosition[2] = aPosZ;
		m3dAt[0] = aAtX;
		m3dAt[1] = aAtY;
		m3dAt[2] = aAtZ;
		m3dUp[0] = aUpX;
		m3dUp[1] = aUpY;
		m3dUp[2] = aUpZ;
		m3dVelocity[0] = aVelocityX;
		m3dVelocity[1] = aVelocityY;
		m3dVelocity[2] = aVelocityZ;
	}

	
	void Soloud::set3dListenerPosition(float aPosX, float aPosY, float aPosZ)
	{
		m3dPosition[0] = aPosX;
		m3dPosition[1] = aPosY;
		m3dPosition[2] = aPosZ;
	}

	
	void Soloud::set3dListenerAt(float aAtX, float aAtY, float aAtZ)
	{
		m3dAt[0] = aAtX;
		m3dAt[1] = aAtY;
		m3dAt[2] = aAtZ;
	}

	
	void Soloud::set3dListenerUp(float aUpX, float aUpY, float aUpZ)
	{
		m3dUp[0] = aUpX;
		m3dUp[1] = aUpY;
		m3dUp[2] = aUpZ;
	}

	
	void Soloud::set3dListenerVelocity(float aVelocityX, float aVelocityY, float aVelocityZ)
	{
		m3dVelocity[0] = aVelocityX;
		m3dVelocity[1] = aVelocityY;
		m3dVelocity[2] = aVelocityZ;
	}

	
	void Soloud::set3dSourceParameters(handle aVoiceHandle, float aPosX, float aPosY, float aPosZ, float aVelocityX, float aVelocityY, float aVelocityZ)
	{
		FOR_ALL_VOICES_PRE_3D
			m3dData[ch].m3dPosition[0] = aPosX;
			m3dData[ch].m3dPosition[1] = aPosY;
			m3dData[ch].m3dPosition[2] = aPosZ;
			m3dData[ch].m3dVelocity[0] = aVelocityX;
			m3dData[ch].m3dVelocity[1] = aVelocityY;
			m3dData[ch].m3dVelocity[2] = aVelocityZ;
		FOR_ALL_VOICES_POST_3D
	}

	
	void Soloud::set3dSourcePosition(handle aVoiceHandle, float aPosX, float aPosY, float aPosZ)
	{
		FOR_ALL_VOICES_PRE_3D
			m3dData[ch].m3dPosition[0] = aPosX;
			m3dData[ch].m3dPosition[1] = aPosY;
			m3dData[ch].m3dPosition[2] = aPosZ;
		FOR_ALL_VOICES_POST_3D
	}

	
	void Soloud::set3dSourceVelocity(handle aVoiceHandle, float aVelocityX, float aVelocityY, float aVelocityZ)
	{
		FOR_ALL_VOICES_PRE_3D
			m3dData[ch].m3dVelocity[0] = aVelocityX;
			m3dData[ch].m3dVelocity[1] = aVelocityY;
			m3dData[ch].m3dVelocity[2] = aVelocityZ;
		FOR_ALL_VOICES_POST_3D
	}

	
	void Soloud::set3dSourceMinMaxDistance(handle aVoiceHandle, float aMinDistance, float aMaxDistance)
	{
		FOR_ALL_VOICES_PRE_3D
			m3dData[ch].m3dMinDistance = aMinDistance;
			m3dData[ch].m3dMaxDistance = aMaxDistance;
		FOR_ALL_VOICES_POST_3D
	}

	
	void Soloud::set3dSourceAttenuation(handle aVoiceHandle, unsigned int aAttenuationModel, float aAttenuationRolloffFactor)
	{
		FOR_ALL_VOICES_PRE_3D
			m3dData[ch].m3dAttenuationModel = aAttenuationModel;
			m3dData[ch].m3dAttenuationRolloff = aAttenuationRolloffFactor;
		FOR_ALL_VOICES_POST_3D
	}

	
	void Soloud::set3dSourceDopplerFactor(handle aVoiceHandle, float aDopplerFactor)
	{
		FOR_ALL_VOICES_PRE_3D
			m3dData[ch].m3dDopplerFactor = aDopplerFactor;
		FOR_ALL_VOICES_POST_3D
	}
};
