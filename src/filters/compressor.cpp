#include "compressor.h"
#include "../simd/soloud_simd.h"

#include <algorithm>
#include <cmath>

namespace {

// How many samples are worked out at a time.
constexpr unsigned int kLanes = 4;
constexpr unsigned int kBlock = 64;
static_assert(kBlock % kLanes == 0, "a block holds whole groups of samples");

// Replaces the aCount levels of each channel with the envelopes that follow
// them, from aEnvelopes on, which it brings up to date. aHighest gets the
// highest ones.
template <unsigned int kChannels>
inline void followLevels(float (&aLevels)[2][kBlock], unsigned int aCount,
                         float aAttack, float aRelease, float *aEnvelopes,
                         float *aHighest)
{
    float env[kChannels];
    float highest[kChannels];
    for (unsigned int c = 0; c < kChannels; ++c) {
        env[c] = aEnvelopes[c];
        highest[c] = aHighest[c];
    }
    for (unsigned int i = 0; i < aCount; ++i) {
        for (unsigned int c = 0; c < kChannels; ++c) {
            const float level = aLevels[c][i];
            const float coef = level > env[c] ? aAttack : aRelease;
            env[c] = coef * (env[c] - level) + level;
            aLevels[c][i] = env[c];
            highest[c] = std::max(highest[c], env[c]);
        }
    }
    for (unsigned int c = 0; c < kChannels; ++c) {
        aEnvelopes[c] = env[c];
        aHighest[c] = highest[c];
    }
}

} // namespace

CompressorInstance::CompressorInstance(Compressor *aParent)
{
    mParent = aParent;
    initParams(7);
    mParam[Compressor::WET] = aParent->mWet;
    mParam[Compressor::THRESHOLD] = aParent->mThreshold;
    mParam[Compressor::MAKEUP_GAIN] = aParent->mMakeupGain;
    mParam[Compressor::KNEE_WIDTH] = aParent->mKneeWidth;
    mParam[Compressor::RATIO] = aParent->mRatio;
    mParam[Compressor::ATTACK_TIME] = aParent->mAttackTime;
    mParam[Compressor::RELEASE_TIME] = aParent->mReleaseTime;

    mLastSamplerate = static_cast<float>(mParent->mSamplerate);
    attackCoef = expf(-1.0f / fmaxf(mParam[Compressor::ATTACK_TIME] * 0.001f * mLastSamplerate, 1e-6f));
    releaseCoef = expf(-1.0f / fmaxf(mParam[Compressor::RELEASE_TIME] * 0.001f * mLastSamplerate, 1e-6f));

    // The level detector runs in dB and starts from silence: the floor of
    // its input, 20 * log10(1e-8). Starting at 0 dBFS made every new voice
    // duck until the release brought the envelope down.
    for (unsigned int i = 0; i < MAX_CHANNELS; ++i) {
        mEnvelope[i] = -160.0f;
    }
}

void CompressorInstance::filter(
    float *aBuffer,
    unsigned int aSamples,
    unsigned int aBufferSize,
    unsigned int aChannels,
    float aSamplerate,
    SoLoud::time aTime)
{
    soloud_simd::ScopedFlushDenormals flushDenormals;
    updateParams(aTime);

    if (aChannels == 0 || aSamples == 0 ||
        !soloud_simd::isFiniteBits(aSamplerate) || !(aSamplerate > 0.0f)) {
        return;
    }

    auto sanitizeParam = [this](unsigned int id, float fallback) {
        float value = mParam[id];
        if (!soloud_simd::isFiniteBits(value)) {
            value = fallback;
        }
        const float minVal = mParent->getParamMin(id);
        const float maxVal = mParent->getParamMax(id);
        if (value < minVal) value = minVal;
        else if (value > maxVal) value = maxVal;
        return value;
    };

    const float wet = sanitizeParam(Compressor::WET, mParent->mWet);
    if (wet <= 0.0f) {
        return;
    }

    const float attackMs = sanitizeParam(Compressor::ATTACK_TIME, mParent->mAttackTime);
    const float releaseMs = sanitizeParam(Compressor::RELEASE_TIME, mParent->mReleaseTime);

    // updateParams() marks a parameter that is fading as changed too.
    if (aSamplerate != mLastSamplerate ||
        (mParamChanged & ((1ULL << Compressor::ATTACK_TIME) |
                          (1ULL << Compressor::RELEASE_TIME))) != 0) {
        mLastSamplerate = aSamplerate;
        attackCoef = expf(-1.0f / fmaxf(attackMs * 0.001f * aSamplerate, 1e-6f));
        releaseCoef = expf(-1.0f / fmaxf(releaseMs * 0.001f * aSamplerate, 1e-6f));
        mParamChanged &= ~((1ULL << Compressor::ATTACK_TIME) |
                           (1ULL << Compressor::RELEASE_TIME));
    }

    // 10^(dB/20) == 2^(dB / (20 * log10(2))) == 2^(dB * 0.166096404744f)
    constexpr float kDbToLog2 = 0.1660964047443681f;
    // 20 * log10(x) == (20 * log10(2)) * log2(x) == 6.020599913279624f * log2(x)
    constexpr float kLog2ToDb = 6.020599913279624f;

    const float makeupGainLin =
        soloud_simd::fast_exp2(sanitizeParam(Compressor::MAKEUP_GAIN, mParent->mMakeupGain) * kDbToLog2);

    const unsigned int channels =
        aChannels > MAX_CHANNELS ? MAX_CHANNELS : aChannels;
    const float threshold = sanitizeParam(Compressor::THRESHOLD, mParent->mThreshold);
    const float knee = sanitizeParam(Compressor::KNEE_WIDTH, mParent->mKneeWidth);
    const float halfKnee = knee * 0.5f;
    const float kneeLo = threshold - halfKnee;
    const float kneeHi = threshold + halfKnee;
    const float ratio = sanitizeParam(Compressor::RATIO, mParent->mRatio);
    const float slope = 1.0f / ratio - 1.0f;
    const float softKneeScale = (knee > 0.0f) ? (slope / (2.0f * knee)) : 0.0f;
    const float dry = 1.0f - wet;
    const float wetMakeup = wet * makeupGainLin;
    const float atk = attackCoef;
    const float rel = releaseCoef;

    using soloud_simd::f32x4;
    // The level of the samples, in dB. A sample that is not a number is silent.
    const auto levelsOf = [&](f32x4 samples) {
        const f32x4 level = soloud_simd::max(
            soloud_simd::abs(soloud_simd::zero_nan(samples)), f32x4::splat(1e-8f));
        return soloud_simd::mul(f32x4::splat(kLog2ToDb), soloud_simd::fast_log2(level));
    };
    // The gain for these envelopes, in dB. Up to the knee there is no
    // reduction, in it a parabola, above it a line that goes on from there.
    const auto gainsFor = [&](f32x4 envelopes) {
        const f32x4 zero = f32x4::zero();
        const f32x4 inKnee =
            soloud_simd::clamp(soloud_simd::sub(envelopes, f32x4::splat(kneeLo)), zero,
                               f32x4::splat(knee));
        const f32x4 above =
            soloud_simd::max(soloud_simd::sub(envelopes, f32x4::splat(kneeHi)), zero);
        const f32x4 reductionDb = soloud_simd::fma(
            soloud_simd::mul(soloud_simd::mul(inKnee, inKnee), f32x4::splat(softKneeScale)),
            above, f32x4::splat(slope));
        const f32x4 reduction = soloud_simd::fast_exp2(
            soloud_simd::mul(reductionDb, f32x4::splat(kDbToLog2)));
        return soloud_simd::fma(f32x4::splat(dry), f32x4::splat(wetMakeup), reduction);
    };

    // Only the envelope has to go one sample at a time. The levels and the gains
    // are worked out for four, which costs a fraction of it, and the last ones
    // of an odd number of samples in the same way, on a copy. The envelopes of
    // two channels go together: a processor has time for the second one while it
    // waits for the first.
    for (unsigned int ch = 0; ch < channels; ch += 2) {
        const unsigned int pair = std::min(channels - ch, 2u);
        for (unsigned int done = 0; done < aSamples; done += kBlock) {
            const unsigned int count = std::min(kBlock, aSamples - done);
            const unsigned int whole = count - count % kLanes;
            // The levels, then the envelopes that follow them.
            float levels[2][kBlock];
            for (unsigned int c = 0; c < pair; ++c) {
                const float *samples = aBuffer + (size_t)(ch + c) * aBufferSize + done;
                for (unsigned int i = 0; i < whole; i += kLanes)
                    levelsOf(f32x4::loadu(samples + i)).storeu(levels[c] + i);
                if (whole < count) {
                    float rest[kLanes] = {};
                    std::copy(samples + whole, samples + count, rest);
                    levelsOf(f32x4::loadu(rest)).storeu(levels[c] + whole);
                }
            }

            float highest[2] = {-160.0f, -160.0f};
            if (pair == 2)
                followLevels<2>(levels, count, atk, rel, mEnvelope + ch, highest);
            else
                followLevels<1>(levels, count, atk, rel, mEnvelope + ch, highest);

            for (unsigned int c = 0; c < pair; ++c) {
                float *samples = aBuffer + (size_t)(ch + c) * aBufferSize + done;
                // Most signals are below the threshold for a good part of the
                // time.
                if (highest[c] <= kneeLo) {
                    const float gain = dry + wetMakeup;
                    for (unsigned int i = 0; i < count; ++i)
                        samples[i] *= gain;
                    continue;
                }
                for (unsigned int i = 0; i < whole; i += kLanes)
                    soloud_simd::mul(f32x4::loadu(samples + i),
                                     gainsFor(f32x4::loadu(levels[c] + i)))
                        .storeu(samples + i);
                if (whole < count) {
                    float rest[kLanes];
                    std::fill(levels[c] + count, levels[c] + whole + kLanes, 0.0f);
                    gainsFor(f32x4::loadu(levels[c] + whole)).storeu(rest);
                    for (unsigned int i = whole; i < count; ++i)
                        samples[i] *= rest[i - whole];
                }
            }
        }
    }
}

void CompressorInstance::setFilterParameter(unsigned int aAttributeId, float aValue)
{
    if (aAttributeId >= mNumParams)
        return;

    mParamFader[aAttributeId].mActive = 0;

    switch (aAttributeId)
    {
    case Compressor::WET:
        if (aValue < 0.f || aValue > 1.f)
            break;
        mParam[Compressor::WET] = aValue;
        break;
    case Compressor::THRESHOLD:
        if (aValue < mParent->getParamMin(Compressor::THRESHOLD) ||
            aValue > mParent->getParamMax(Compressor::THRESHOLD))
            return;
        mParam[Compressor::THRESHOLD] = aValue;
        break;
    case Compressor::MAKEUP_GAIN:
        if (aValue < mParent->getParamMin(Compressor::MAKEUP_GAIN) ||
            aValue > mParent->getParamMax(Compressor::MAKEUP_GAIN))
            return;
        mParam[Compressor::MAKEUP_GAIN] = aValue;
        break;
    case Compressor::KNEE_WIDTH:
        if (aValue < mParent->getParamMin(Compressor::KNEE_WIDTH) ||
            aValue > mParent->getParamMax(Compressor::KNEE_WIDTH))
            return;
        mParam[Compressor::KNEE_WIDTH] = aValue;
        break;
    case Compressor::RATIO:
        if (aValue < mParent->getParamMin(Compressor::RATIO) ||
            aValue > mParent->getParamMax(Compressor::RATIO))
            return;
        mParam[Compressor::RATIO] = aValue;
        break;
    case Compressor::ATTACK_TIME:
        if (aValue < mParent->getParamMin(Compressor::ATTACK_TIME) ||
            aValue > mParent->getParamMax(Compressor::ATTACK_TIME))
            return;
        mParam[Compressor::ATTACK_TIME] = aValue;
        attackCoef = expf(-1.0f / (mParam[Compressor::ATTACK_TIME] * 0.001f * mParent->mSamplerate));
        break;
    case Compressor::RELEASE_TIME:
        if (aValue < mParent->getParamMin(Compressor::RELEASE_TIME) ||
            aValue > mParent->getParamMax(Compressor::RELEASE_TIME))
            return;
        mParam[Compressor::RELEASE_TIME] = aValue;
        releaseCoef = expf(-1.0f / (mParam[Compressor::RELEASE_TIME] * 0.001f * mParent->mSamplerate));
        break;
    }

    mParamChanged |= 1ULL << (aAttributeId < 63 ? aAttributeId : 63);
}

SoLoud::result Compressor::setParam(unsigned int aParamIndex, float aValue)
{
    switch (aParamIndex)
    {
    case WET:
        if (aValue < 0.f || aValue > 1.f)
            break;
        mWet = aValue;
        break;
    case THRESHOLD:
        if (aValue < getParamMin(THRESHOLD) || aValue > getParamMax(THRESHOLD))
            return SoLoud::INVALID_PARAMETER;
        mThreshold = aValue;
        break;
    case MAKEUP_GAIN:
        if (aValue < getParamMin(MAKEUP_GAIN) || aValue > getParamMax(MAKEUP_GAIN))
            return SoLoud::INVALID_PARAMETER;
        mMakeupGain = aValue;
        break;
    case KNEE_WIDTH:
        if (aValue < getParamMin(KNEE_WIDTH) || aValue > getParamMax(KNEE_WIDTH))
            return SoLoud::INVALID_PARAMETER;
        mKneeWidth = aValue;
        break;
    case RATIO:
        if (aValue < getParamMin(RATIO) || aValue > getParamMax(RATIO))
            return SoLoud::INVALID_PARAMETER;
        mRatio = aValue;
        break;
    case ATTACK_TIME:
        if (aValue < getParamMin(ATTACK_TIME) || aValue > getParamMax(ATTACK_TIME))
            return SoLoud::INVALID_PARAMETER;
        mAttackTime = aValue;
        break;
    case RELEASE_TIME:
        if (aValue < getParamMin(RELEASE_TIME) || aValue > getParamMax(RELEASE_TIME))
            return SoLoud::INVALID_PARAMETER;
        mReleaseTime = aValue;
        break;
    }
    return SoLoud::SO_NO_ERROR;
}

int Compressor::getParamCount()
{
    return 7; // WET..RELEASE_TIME
}

const char *Compressor::getParamName(unsigned int aParamIndex)
{
    switch (aParamIndex)
    {
    case WET:
        return "Wet";
    case THRESHOLD:
        return "Threshold";
    case MAKEUP_GAIN:
        return "Makeup Gain";
    case KNEE_WIDTH:
        return "Knee Width";
    case RATIO:
        return "Ratio";
    case ATTACK_TIME:
        return "Attack Time";
    case RELEASE_TIME:
        return "Release Time";
    }
    return "Wet";
}

unsigned int Compressor::getParamType(unsigned int aParamIndex)
{
    return FLOAT_PARAM;
}

float Compressor::getParamMax(unsigned int aParamIndex)
{
    switch (aParamIndex)
    {
    case WET:
        return 1.f;
    case THRESHOLD:
        return 0.f;
    case MAKEUP_GAIN:
        return 40.f;
    case KNEE_WIDTH:
        return 40.0f;
    case RATIO:
        return 10.0f;
    case ATTACK_TIME:
        return 100.f;
    case RELEASE_TIME:
        return 1000.f;
    }
    return 1;
}

float Compressor::getParamMin(unsigned int aParamIndex)
{
    switch (aParamIndex)
    {
    case WET:
        return 0.f;
    case THRESHOLD:
        return -80.0f;
    case MAKEUP_GAIN:
        return -40.f;
    case KNEE_WIDTH:
        return 0.f;
    case RATIO:
        return 1.f;
    case ATTACK_TIME:
        return 0.f;
    case RELEASE_TIME:
        return 0.f;
    }
    return 1;
}

Compressor::Compressor(unsigned int samplerate)
{
    mSamplerate = samplerate;
    mWet = 1.0f;
    mThreshold = -6.f;
    mMakeupGain = 0.f;
    mKneeWidth = 2.0f;
    mRatio = 3.0f;
    mAttackTime = 10.f;
    mReleaseTime = 100.f;
}

SoLoud::FilterInstance *Compressor::createInstance()
{
    return new CompressorInstance(this);
}
