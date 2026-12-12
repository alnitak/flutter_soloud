// The output device's sample-rate converter, for the miniaudio backend.
//
// SoLoud mixes at the engine's rate, and miniaudio converts what it mixes to
// the device's rate wherever the two differ: on iOS and macOS whenever the
// output runs at another rate (a Mac's built-in output at 44.1 kHz, an
// iPhone's Bluetooth or AirPlay route). miniaudio's own resampler low-passes
// each input frame and then interpolates linearly between them. Linear
// interpolation leaves an image of every tone f at (input rate - f), under it
// only by the interpolation's own sinc^2 response, and the output rate folds
// that image back into the band: from 48 to 44.1 kHz a tone at f comes back
// at f - 3.9 kHz, 24 dB under it at 10 kHz, 18 dB at 14 kHz, 11 dB at 20 kHz,
// and the tone itself loses up to 5 dB. No order of that low-pass removes the
// copy, as the image is made after it.
//
// This backend (ma_resample_algorithm_custom) interpolates with a
// Kaiser-windowed sinc instead: flat to kPassband of the lower rate's Nyquist
// (20 kHz at 44.1 kHz) and kStopbandDb under from that Nyquist up, so every
// image and alias lies about that far under its tone. A device far under the
// engine's rate would take more than kMaxTaps: there the passband narrows
// instead, and the stopband still starts at the Nyquist. Its phases are the
// exact output positions for any ratio whose reduced output rate is up to
// kMaxPhases (every pair of common rates: 48 to 44.1 kHz has 147); past that,
// the two nearest phases are interpolated. Like the linear resampler it
// consumes every input frame it's handed and reports the exact input count an
// output count needs, so miniaudio pulls from the engine as it did. The cost
// is a dot product of `taps` (156 at 48 to 44.1 kHz) per output sample, and
// half that many input frames of delay (1.6 ms at 48 kHz).
//
// Include after miniaudio.h. soloud_miniaudio.cpp sets it on every playback
// device it opens (use_device_resampler).

#pragma once

#include <cmath>
#include <cstddef>
#include <cstring>

namespace soloud_device_resampler
{
    constexpr double kStopbandDb = 100.0;
    constexpr double kPassband = 0.91;
    constexpr ma_uint32 kMaxPhases = 1024;
    // A device at 8 kHz behind a 48 kHz engine takes 856 taps. The cap binds
    // past a ratio of 14.4 (under 3.4 kHz behind 48 kHz, under 13.4 kHz
    // behind 192 kHz), where design() narrows the passband to fit.
    constexpr ma_uint32 kMaxTaps = 2048;
    constexpr double kPi = 3.14159265358979323846;

    struct State
    {
        ma_uint32 channels;
        ma_uint32 taps;        // window length, a multiple of 4
        ma_uint32 phases;      // table rows, less one
        ma_uint32 rateIn;      // reduced
        ma_uint32 rateOut;     // reduced
        ma_uint32 advanceInt;  // input frames per output frame: whole
        ma_uint32 advanceFrac; // and the remainder, of rateOut
        ma_uint32 inTimeInt;   // input frames to load before the next output
        ma_uint32 inTimeFrac;  // its position past the window's centre, of rateOut
        ma_uint32 head;        // the history's oldest frame
        float *coefficients;   // (phases + 1) rows of taps
        float *history;        // per channel, the last taps frames, twice
    };

    struct Layout
    {
        ma_uint32 taps;
        ma_uint32 phases;
        ma_uint32 rateIn;
        ma_uint32 rateOut;
        size_t coefficientsOffset;
        size_t historyOffset;
        size_t size;
    };

    inline ma_uint32 gcd(ma_uint32 a, ma_uint32 b)
    {
        while (b != 0)
        {
            const ma_uint32 t = a % b;
            a = b;
            b = t;
        }
        return a;
    }

    inline size_t align(size_t size) { return (size + 15) & ~(size_t)15; }

    inline ma_result layout(const ma_resampler_config *config, Layout *out)
    {
        if (config == NULL || config->format != ma_format_f32 || config->channels == 0 ||
            config->sampleRateIn == 0 || config->sampleRateOut == 0)
            return MA_INVALID_ARGS;
        const ma_uint32 g = gcd(config->sampleRateIn, config->sampleRateOut);
        out->rateIn = config->sampleRateIn / g;
        out->rateOut = config->sampleRateOut / g;
        out->phases = out->rateOut < kMaxPhases ? out->rateOut : kMaxPhases;
        // The lower rate's Nyquist, in cycles per input frame, and the
        // transition band below it.
        const double ratio = (double)config->sampleRateOut / config->sampleRateIn;
        const double nyquist = 0.5 * (ratio < 1.0 ? ratio : 1.0);
        const double transition = (1.0 - kPassband) * nyquist;
        const double length = (kStopbandDb - 7.95) / (14.36 * transition);
        ma_uint32 taps = 4 * (ma_uint32)std::ceil(length / 4.0);
        if (taps > kMaxTaps)
            taps = kMaxTaps;
        out->taps = taps;
        out->coefficientsOffset = align(sizeof(State));
        out->historyOffset = out->coefficientsOffset +
                             align(sizeof(float) * (size_t)(out->phases + 1) * taps);
        out->size = out->historyOffset + sizeof(float) * (size_t)config->channels * 2 * taps;
        return MA_SUCCESS;
    }

    // The zeroth-order modified Bessel function of the first kind.
    inline double besselI0(double x)
    {
        double sum = 1.0, term = 1.0;
        const double q = x * x / 4.0;
        for (int k = 1; k < 64; ++k)
        {
            term *= q / ((double)k * k);
            sum += term;
            if (term < sum * 1e-17)
                break;
        }
        return sum;
    }

    // Row p holds the taps for an output frame p / phases of an input frame
    // past the window's centre, oldest input frame first, each row summing to
    // one so every phase passes DC alike.
    inline void design(State *s, double nyquist)
    {
        // Mid-way through the transition band, whose top is the Nyquist. The
        // narrowest band the taps can make: wider than kPassband's only past
        // kMaxTaps, and then the band starts lower (from 3.4 kHz at 192 kHz
        // into 8 kHz) rather than run past the Nyquist, where what it let
        // through would fold back.
        const double reach = (kStopbandDb - 7.95) / (14.36 * s->taps);
        const double cutoff = reach > (1.0 - kPassband) * nyquist
                                  ? nyquist - 0.5 * reach
                                  : 0.5 * (1.0 + kPassband) * nyquist; // cycles per input frame
        const double beta = 0.1102 * (kStopbandDb - 8.7);
        const double i0Beta = besselI0(beta);
        const double half = s->taps / 2.0;
        for (ma_uint32 p = 0; p <= s->phases; ++p)
        {
            float *row = s->coefficients + (size_t)p * s->taps;
            const double frac = (double)p / s->phases;
            double sum = 0.0;
            for (ma_uint32 j = 0; j < s->taps; ++j)
            {
                const double t = frac + (half - 1.0) - j; // in input frames
                const double x = 2.0 * cutoff * t;
                const double sinc = x == 0.0 ? 1.0 : std::sin(kPi * x) / (kPi * x);
                const double r = t / half;
                const double window = r * r < 1.0 ? besselI0(beta * std::sqrt(1.0 - r * r)) / i0Beta : 0.0;
                const double h = 2.0 * cutoff * sinc * window;
                row[j] = (float)h;
                sum += h;
            }
            for (ma_uint32 j = 0; j < s->taps; ++j)
                row[j] = (float)(row[j] / sum);
        }
    }

    inline void reset(State *s)
    {
        s->inTimeInt = 1; // load an input frame before the first output, as the linear resampler does
        s->inTimeFrac = 0;
        s->head = 0;
        std::memset(s->history, 0, sizeof(float) * (size_t)s->channels * 2 * s->taps);
    }

    inline ma_result onGetHeapSize(void *, const ma_resampler_config *config, size_t *heapSize)
    {
        Layout l;
        const ma_result result = layout(config, &l);
        if (result != MA_SUCCESS)
            return result;
        *heapSize = l.size;
        return MA_SUCCESS;
    }

    inline ma_result onInit(void *, const ma_resampler_config *config, void *heap, ma_resampling_backend **backend)
    {
        Layout l;
        const ma_result result = layout(config, &l);
        if (result != MA_SUCCESS)
            return result;
        if (heap == NULL)
            return MA_INVALID_ARGS;
        State *s = (State *)heap;
        s->channels = config->channels;
        s->taps = l.taps;
        s->phases = l.phases;
        s->rateIn = l.rateIn;
        s->rateOut = l.rateOut;
        s->advanceInt = l.rateIn / l.rateOut;
        s->advanceFrac = l.rateIn % l.rateOut;
        s->coefficients = (float *)((char *)heap + l.coefficientsOffset);
        s->history = (float *)((char *)heap + l.historyOffset);
        const double ratio = (double)config->sampleRateOut / config->sampleRateIn;
        design(s, 0.5 * (ratio < 1.0 ? ratio : 1.0));
        reset(s);
        *backend = s;
        return MA_SUCCESS;
    }

    inline void onUninit(void *, ma_resampling_backend *, const ma_allocation_callbacks *)
    {
        // Everything is in the heap miniaudio frees.
    }

    inline void load(State *s, const float *frame)
    {
        const ma_uint32 taps = s->taps;
        for (ma_uint32 c = 0; c < s->channels; ++c)
        {
            float *h = s->history + (size_t)c * 2 * taps;
            const float v = frame != NULL ? frame[c] : 0.0f;
            h[s->head] = v;
            h[s->head + taps] = v;
        }
        s->head = s->head + 1 == taps ? 0 : s->head + 1;
    }

    // In four sums, so the products needn't wait on each other.
    inline float dot(const float *x, const float *c, ma_uint32 taps)
    {
        float a0 = 0.0f, a1 = 0.0f, a2 = 0.0f, a3 = 0.0f;
        for (ma_uint32 j = 0; j < taps; j += 4)
        {
            a0 += x[j] * c[j];
            a1 += x[j + 1] * c[j + 1];
            a2 += x[j + 2] * c[j + 2];
            a3 += x[j + 3] * c[j + 3];
        }
        return (a0 + a1) + (a2 + a3);
    }

    inline void interpolate(const State *s, float *frame)
    {
        const ma_uint32 taps = s->taps;
        ma_uint32 row;
        float weight = 0.0f;
        if (s->phases == s->rateOut)
        {
            row = s->inTimeFrac;
        }
        else
        {
            const ma_uint64 position = (ma_uint64)s->inTimeFrac * s->phases;
            row = (ma_uint32)(position / s->rateOut);
            weight = (float)(position % s->rateOut) / (float)s->rateOut;
        }
        const float *c0 = s->coefficients + (size_t)row * taps;
        for (ma_uint32 c = 0; c < s->channels; ++c)
        {
            const float *x = s->history + (size_t)c * 2 * taps + s->head;
            float acc = dot(x, c0, taps);
            if (weight != 0.0f)
                acc += weight * (dot(x, c0 + taps, taps) - acc);
            frame[c] = acc;
        }
    }

    // Either count may be null, as ma_resampler_process_pcm_frames documents
    // for a seek (no output): with no output count, it takes every frame of
    // the input count; with no input count, zeros (if there is no input
    // either) for every output. A null count is never written.
    inline ma_result onProcess(void *, ma_resampling_backend *backend, const void *framesIn,
                               ma_uint64 *frameCountIn, void *framesOut, ma_uint64 *frameCountOut)
    {
        if ((framesOut != NULL && frameCountOut == NULL) || (frameCountIn == NULL && frameCountOut == NULL))
            return MA_INVALID_ARGS;
        State *s = (State *)backend;
        const float *in = (const float *)framesIn;
        float *out = (float *)framesOut;
        const ma_uint64 unbounded = ~(ma_uint64)0;
        const ma_uint64 inCount = frameCountIn != NULL ? *frameCountIn : (in == NULL ? unbounded : 0);
        const ma_uint64 outCount = frameCountOut != NULL ? *frameCountOut : unbounded;
        ma_uint64 inDone = 0, outDone = 0;
        while (outDone < outCount)
        {
            while (s->inTimeInt > 0 && inDone < inCount)
            {
                load(s, in != NULL ? in + inDone * s->channels : NULL);
                ++inDone;
                --s->inTimeInt;
            }
            if (s->inTimeInt > 0)
                break; // out of input
            if (out != NULL)
                interpolate(s, out + outDone * s->channels);
            ++outDone;
            s->inTimeInt += s->advanceInt;
            s->inTimeFrac += s->advanceFrac;
            if (s->inTimeFrac >= s->rateOut)
            {
                s->inTimeFrac -= s->rateOut;
                s->inTimeInt += 1;
            }
        }
        if (frameCountIn != NULL)
            *frameCountIn = inDone;
        if (frameCountOut != NULL)
            *frameCountOut = outDone;
        return MA_SUCCESS;
    }

    inline ma_uint64 onGetInputLatency(void *, const ma_resampling_backend *backend)
    {
        return ((const State *)backend)->taps / 2;
    }

    inline ma_uint64 onGetOutputLatency(void *, const ma_resampling_backend *backend)
    {
        const State *s = (const State *)backend;
        return (ma_uint64)(s->taps / 2) * s->rateOut / s->rateIn;
    }

    inline ma_result onGetRequiredInputFrameCount(void *, const ma_resampling_backend *backend,
                                                  ma_uint64 outputFrameCount, ma_uint64 *inputFrameCount)
    {
        const State *s = (const State *)backend;
        if (outputFrameCount == 0)
        {
            *inputFrameCount = 0;
            return MA_SUCCESS;
        }
        // As the linear resampler counts: the frames to load before the first
        // output, then each further output's advance.
        const ma_uint64 rest = outputFrameCount - 1;
        *inputFrameCount = s->inTimeInt + rest * s->advanceInt +
                           (s->inTimeFrac + rest * s->advanceFrac) / s->rateOut;
        return MA_SUCCESS;
    }

    inline ma_result onGetExpectedOutputFrameCount(void *, const ma_resampling_backend *backend,
                                                   ma_uint64 inputFrameCount, ma_uint64 *outputFrameCount)
    {
        const State *s = (const State *)backend;
        if (inputFrameCount < s->inTimeInt)
        {
            *outputFrameCount = 0;
            return MA_SUCCESS;
        }
        // The most outputs whose required input count is within inputFrameCount.
        const ma_uint64 spare = inputFrameCount - s->inTimeInt;
        *outputFrameCount = ((spare + 1) * s->rateOut - 1 - s->inTimeFrac) / s->rateIn + 1;
        return MA_SUCCESS;
    }

    inline ma_result onReset(void *, ma_resampling_backend *backend)
    {
        reset((State *)backend);
        return MA_SUCCESS;
    }

    inline ma_resampling_backend_vtable *vtable()
    {
        static ma_resampling_backend_vtable table = {
            onGetHeapSize,
            onInit,
            onUninit,
            onProcess,
            NULL, // onSetRate: a device's converter never changes rate
            onGetInputLatency,
            onGetOutputLatency,
            onGetRequiredInputFrameCount,
            onGetExpectedOutputFrameCount,
            onReset,
        };
        return &table;
    }
} // namespace soloud_device_resampler

// Sets a playback device's converter to this resampler.
inline void use_device_resampler(ma_device_config &config)
{
    config.resampling.algorithm = ma_resample_algorithm_custom;
    config.resampling.pBackendVTable = soloud_device_resampler::vtable();
    config.resampling.pBackendUserData = NULL;
}

// ###### flutter_soloud local patch (device resampler restart) ######
// ma_device_stop drops the queued playback frames, but leaves the converter's
// history intact. Clear it too, with the callback stopped and before restart.
inline ma_result stop_playback_device(ma_device *device)
{
    const ma_result result = ma_device_stop(device);
    if (result != MA_SUCCESS)
        return result;
    return ma_data_converter_reset(&device->playback.converter);
}
