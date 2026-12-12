// Standalone tests for the output device's rate converter
// (src/soloud/src/backend/miniaudio/soloud_miniaudio_resampler.h).
//
// An engine (48 kHz, and 192 kHz into a device far under it) plays into a
// device at another rate through miniaudio's own device path: a custom
// backend stands in for Core Audio, reports the device's rate and period,
// and pulls each period with ma_device_handle_backend_data_callback, as Core
// Audio's render callback does. Each case plays one tone and fits it in what
// the device receives; everything else (images, aliases, a frame dropped or
// repeated) is the residual, which must lie kResidualDb or more under the
// tone, and the tone must arrive at the phase the engine gave it, through
// the converter's delay. No tone is a multiple of 100 Hz, so none repeats
// within 16,000 engine frames: an engine frame skipped or repeated anywhere
// before or in the fit moves its phase. A tone above the device's Nyquist
// must come out kResidualDb or more under where it went in. The engine must
// be asked for exactly the frames the device's output takes from the
// converter's reset.
// miniaudio's linear resampler, which the device used before, is measured
// alongside for comparison: from 48 to 44.1 kHz it leaves an image of each
// tone 3.9 kHz under it, 24 dB down at 10 kHz.
//
// Needs no audio hardware. Build and run from the flutter_soloud repository
// root with:
//
//   ./test/common/device_resampler_test.sh [--asan|--tsan]

#define MINIAUDIO_IMPLEMENTATION
#define MA_ENABLE_ONLY_SPECIFIC_BACKENDS
#define MA_ENABLE_CUSTOM
#define MA_NO_DECODING
#define MA_NO_ENCODING
#define MA_NO_RESOURCE_MANAGER
#define MA_NO_NODE_GRAPH
#define MA_NO_ENGINE
#define MA_NO_GENERATION
#include "../../src/soloud/src/backend/miniaudio/miniaudio.h"
#include "../../src/soloud/src/backend/miniaudio/soloud_miniaudio_resampler.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace
{
    int gFailures = 0;

    void check(bool condition, const char *what)
    {
        if (!condition)
        {
            ++gFailures;
            std::printf("  FAIL: %s\n", what);
        }
    }

    constexpr ma_uint32 kEngineRate = 48000;
    constexpr ma_uint32 kChannels = 2;
    // The engine's rate in the case that runs.
    ma_uint32 gEngineRate = kEngineRate;
    constexpr double kResidualDb = -95.0;
    constexpr double kPi = 3.14159265358979323846;

    // The device the custom backend opens.
    ma_uint32 gDeviceRate = 44100;
    ma_uint32 gDevicePeriod = 512;

    ma_result onDeviceInit(ma_device *, const ma_device_config *, ma_device_descriptor *playback, ma_device_descriptor *)
    {
        playback->format = ma_format_f32;
        playback->channels = kChannels;
        playback->sampleRate = gDeviceRate;
        playback->periodSizeInFrames = gDevicePeriod;
        playback->periodCount = 2;
        return MA_SUCCESS;
    }
    ma_result onDeviceNoop(ma_device *) { return MA_SUCCESS; }
    ma_result onContextUninit(ma_context *) { return MA_SUCCESS; }
    ma_result onEnumerate(ma_context *, ma_enum_devices_callback_proc, void *) { return MA_SUCCESS; }
    ma_result onGetInfo(ma_context *, ma_device_type, const ma_device_id *, ma_device_info *info)
    {
        ma_strncpy_s(info->name, sizeof(info->name), "test", (size_t)-1);
        info->isDefault = MA_TRUE;
        return MA_SUCCESS;
    }
    ma_result onContextInit(ma_context *, const ma_context_config *, ma_backend_callbacks *callbacks)
    {
        // Asynchronous, as Core Audio is: no read, write or data loop.
        callbacks->onContextUninit = onContextUninit;
        callbacks->onContextEnumerateDevices = onEnumerate;
        callbacks->onContextGetDeviceInfo = onGetInfo;
        callbacks->onDeviceInit = onDeviceInit;
        callbacks->onDeviceUninit = onDeviceNoop;
        callbacks->onDeviceStart = onDeviceNoop;
        callbacks->onDeviceStop = onDeviceNoop;
        return MA_SUCCESS;
    }

    // The engine: one tone at a whole number of hertz, its phase exact at
    // every frame it is asked for.
    struct Engine
    {
        ma_uint32 hz = 0;
        ma_uint64 frames = 0;
    };

    void onData(ma_device *device, void *output, const void *, ma_uint32 frameCount)
    {
        Engine *e = (Engine *)device->pUserData;
        float *out = (float *)output;
        for (ma_uint32 i = 0; i < frameCount; ++i, ++e->frames)
        {
            const ma_uint64 phase = (e->hz * e->frames) % gEngineRate;
            const float v = (float)(0.5 * std::sin(2.0 * kPi * (double)phase / gEngineRate));
            for (ma_uint32 c = 0; c < kChannels; ++c)
                out[i * kChannels + c] = v;
        }
    }

    struct Played
    {
        bool ok = false;
        std::vector<float> left; // what the device received
        ma_uint64 engineFrames = 0;
        ma_uint64 latency = 0; // the converter's delay, in engine frames
    };

    // Plays [hz] at the engine's rate into the device for [frames] device
    // frames, through the sinc resampler or miniaudio's linear one.
    Played play(ma_uint32 hz, bool sinc, ma_uint64 frames)
    {
        Played played;
        ma_context_config contextConfig = ma_context_config_init();
        contextConfig.custom.onContextInit = onContextInit;
        ma_backend backends[] = {ma_backend_custom};
        ma_context context;
        if (ma_context_init(backends, 1, &contextConfig, &context) != MA_SUCCESS)
            return played;
        Engine engine;
        engine.hz = hz;
        ma_device_config config = ma_device_config_init(ma_device_type_playback);
        if (sinc)
            use_device_resampler(config);
        config.playback.format = ma_format_f32;
        config.playback.channels = kChannels;
        config.sampleRate = gEngineRate;
        config.periodSizeInFrames = gDevicePeriod;
        config.dataCallback = onData;
        config.pUserData = &engine;
        ma_device device;
        if (ma_device_init(&context, &config, &device) != MA_SUCCESS)
        {
            ma_context_uninit(&context);
            return played;
        }
        played.ok = device.sampleRate == gEngineRate && device.playback.internalSampleRate == gDeviceRate &&
                    ma_device_start(&device) == MA_SUCCESS;
        played.latency = ma_data_converter_get_input_latency(&device.playback.converter);
        std::vector<float> buffer((size_t)gDevicePeriod * kChannels);
        while (played.ok && played.left.size() < frames)
        {
            ma_device_handle_backend_data_callback(&device, buffer.data(), NULL, gDevicePeriod);
            for (ma_uint32 i = 0; i < gDevicePeriod; ++i)
                played.left.push_back(buffer[i * kChannels]);
        }
        // The fixed-size callback hands the engine a whole period at a time;
        // count what the converter took from it.
        played.engineFrames = engine.frames - device.playback.intermediaryBufferLen;
        ma_device_uninit(&device);
        ma_context_uninit(&context);
        return played;
    }

    // The tone at [hz] fitted by least squares over [from, from + n) of
    // [x], sampled at [rate]: its amplitude, its phase at [from] (of a sine,
    // in radians), and the rest's RMS against it, in dB.
    void fit(const std::vector<float> &x, size_t from, size_t n, double hz, double rate, double *amplitude,
             double *phase, double *residualDb)
    {
        const double w = 2.0 * kPi * hz / rate;
        double cc = 0, ss = 0, cs = 0, xc = 0, xs = 0;
        for (size_t i = 0; i < n; ++i)
        {
            const double c = std::cos(w * (double)i), s = std::sin(w * (double)i), v = x[from + i];
            cc += c * c;
            ss += s * s;
            cs += c * s;
            xc += v * c;
            xs += v * s;
        }
        const double det = cc * ss - cs * cs;
        const double a = (xc * ss - xs * cs) / det, b = (xs * cc - xc * cs) / det;
        double rest = 0;
        for (size_t i = 0; i < n; ++i)
        {
            const double r = x[from + i] - (a * std::cos(w * (double)i) + b * std::sin(w * (double)i));
            rest += r * r;
        }
        *amplitude = std::sqrt(a * a + b * b);
        *phase = std::atan2(a, b);
        const double toneRms = *amplitude / std::sqrt(2.0);
        *residualDb = 20.0 * std::log10(std::sqrt(rest / (double)n) / toneRms + 1e-30);
    }

    double rmsDb(const std::vector<float> &x, size_t from, size_t n, double reference)
    {
        double sum = 0;
        for (size_t i = 0; i < n; ++i)
            sum += (double)x[from + i] * x[from + i];
        return 20.0 * std::log10(std::sqrt(sum / (double)n) / reference + 1e-30);
    }

    constexpr size_t kSkip = 8192; // past the resampler's delay
    constexpr size_t kFit = 32768;

    // The phase (of a sine, in radians) of the engine's tone at [hz] in the
    // device's frame [frame]: device frame k shows the engine at frame
    // k * engineRate / rate, less the converter's delay.
    double expectedPhase(ma_uint32 hz, ma_uint64 frame, ma_uint32 rate, ma_uint32 engineRate, ma_uint64 latency)
    {
        // In cycles: hz * (frame / rate - latency / engineRate), exactly.
        const long long den = (long long)rate * engineRate;
        const long long num = (long long)hz * (long long)frame * engineRate - (long long)hz * (long long)latency * rate;
        return 2.0 * kPi * (double)(((num % den) + den) % den) / (double)den;
    }

    // The top of the passband the converter designs for a device at [rate]
    // behind an engine at [engineRate], in Hz: kPassband of the Nyquist, or,
    // where its taps reach kMaxTaps, the Nyquist less the narrowest
    // transition band those taps make (design() in
    // soloud_miniaudio_resampler.h), 3399 Hz at 192 kHz into 8 kHz.
    double passbandTop(ma_uint32 rate, ma_uint32 engineRate)
    {
        const double nyquist = 0.5 * (rate < engineRate ? rate : engineRate);
        ma_resampler_config config =
            ma_resampler_config_init(ma_format_f32, kChannels, engineRate, rate, ma_resample_algorithm_custom);
        soloud_device_resampler::Layout layout;
        if (soloud_device_resampler::layout(&config, &layout) != MA_SUCCESS)
            return 0;
        // The narrowest transition band the taps make, as design() has it
        // in cycles per engine frame, here in Hz.
        const double reach = (soloud_device_resampler::kStopbandDb - 7.95) / (14.36 * layout.taps) * engineRate;
        const double top = nyquist - reach;
        return top < soloud_device_resampler::kPassband * nyquist ? top : soloud_device_resampler::kPassband * nyquist;
    }

    // The device at [rate] behind an engine at [engineRate]: tones up to its
    // passband come out at the gain they went in at with nothing else
    // kResidualDb near them, tones past its Nyquist don't come out, and the
    // engine is asked for exactly what the device consumed. The passband
    // reaches [passbandEdge] Hz at least, given here rather than derived
    // from the design, so that a design that narrowed it fails: the tones up
    // to it are checked whatever the design says, and a tone at it is played
    // too, as one under it misses a cutoff lowered by less than the gap.
    void testRate(ma_uint32 rate, ma_uint32 period, std::vector<ma_uint32> tones, ma_uint32 passbandEdge,
                  ma_uint32 engineRate = kEngineRate)
    {
        if (std::find(tones.begin(), tones.end(), passbandEdge) == tones.end())
            tones.insert(std::upper_bound(tones.begin(), tones.end(), passbandEdge), passbandEdge);
        gEngineRate = engineRate;
        gDeviceRate = rate;
        gDevicePeriod = period;
        const double nyquist = 0.5 * (rate < engineRate ? rate : engineRate);
        const double passband = passbandTop(rate, engineRate);
        std::printf("device at %u Hz, %u-frame period, engine at %u Hz, passband to %.0f Hz\n", rate, period,
                    engineRate, passband);
        check(passband > 0, "the converter's design is known");
        char edgeWhat[200];
        std::snprintf(edgeWhat, sizeof(edgeWhat), "the passband reaches %u Hz, not just %.0f Hz", passbandEdge,
                      passband);
        check(passband >= passbandEdge, edgeWhat);
        const double checkedTo = passband > passbandEdge ? passband : passbandEdge;
        for (ma_uint32 hz : tones)
        {
            const Played sinc = play(hz, true, kSkip + kFit);
            const Played linear = play(hz, false, kSkip + kFit);
            check(sinc.ok && linear.ok, "the device opens at its rate behind the engine");
            if (!sinc.ok || !linear.ok)
                return;
            char what[200];
            // From its reset, the converter takes the engine's first frame
            // for the device's first, then engineRate / rate frames for each
            // further one: N device frames take exactly
            // 1 + (N - 1) * engineRate / rate, rounded down, as miniaudio
            // asks for no more than the frames each output needs.
            const ma_uint64 n = sinc.left.size();
            const ma_uint64 expected = 1 + (n - 1) * engineRate / rate;
            std::snprintf(what, sizeof(what), "%u Hz: the engine is asked for %llu frames for the device's %llu, not %llu",
                          hz, (unsigned long long)sinc.engineFrames, (unsigned long long)n,
                          (unsigned long long)expected);
            check(sinc.engineFrames == expected, what);
            if (hz <= checkedTo)
            {
                double gain, phase, residual, linearGain, linearPhase, linearResidual;
                fit(sinc.left, kSkip, kFit, hz, rate, &gain, &phase, &residual);
                fit(linear.left, kSkip, kFit, hz, rate, &linearGain, &linearPhase, &linearResidual);
                const double gainDb = 20.0 * std::log10(gain / 0.5);
                const double phaseError =
                    std::remainder(phase - expectedPhase(hz, kSkip, rate, engineRate, sinc.latency), 2.0 * kPi);
                std::printf("  %5u Hz  gain %+.4f dB  rest %7.1f dB  phase %+.1e rad   (linear: gain %+5.1f dB, rest "
                            "%6.1f dB)\n",
                            hz, gainDb, residual, phaseError, 20.0 * std::log10(linearGain / 0.5), linearResidual);
                std::snprintf(what, sizeof(what), "%u Hz comes out at the gain it went in at", hz);
                check(std::fabs(gainDb) < 0.05, what);
                std::snprintf(what, sizeof(what), "%u Hz: everything else is %.0f dB under it", hz, -kResidualDb);
                check(residual < kResidualDb, what);
                // A frame skipped or repeated moves it 2 pi hz / engineRate,
                // 0.03 rad at 1001 Hz in 192 kHz.
                std::snprintf(what, sizeof(what), "%u Hz arrives at the engine's phase, %.1e rad off", hz, phaseError);
                check(std::fabs(phaseError) < 1e-3, what);
            }
            else if (hz > nyquist)
            {
                const double level = rmsDb(sinc.left, kSkip, kFit, 0.5 / std::sqrt(2.0));
                const double linearLevel = rmsDb(linear.left, kSkip, kFit, 0.5 / std::sqrt(2.0));
                std::printf("  %5u Hz  past Nyquist: out at %7.1f dB   (linear: %6.1f dB)\n", hz, level, linearLevel);
                std::snprintf(what, sizeof(what), "%u Hz past the device's Nyquist doesn't come out", hz);
                check(level < kResidualDb, what);
            }
        }
    }

    // What the resampler reports matches what it does: the input an output
    // count needs is what processing that many outputs consumes, and the
    // outputs an input count gives are what processing all of it yields.
    void testCounts(ma_uint32 rateOut)
    {
        ma_resampler_config config =
            ma_resampler_config_init(ma_format_f32, kChannels, kEngineRate, rateOut, ma_resample_algorithm_custom);
        config.pBackendVTable = soloud_device_resampler::vtable();
        ma_resampler required, expected;
        check(ma_resampler_init(&config, NULL, &required) == MA_SUCCESS &&
                  ma_resampler_init(&config, NULL, &expected) == MA_SUCCESS,
              "the resampler initialises");
        std::vector<float> in(8192 * kChannels, 0.25f), out(8192 * kChannels);
        bool requiredMatches = true, expectedMatches = true;
        for (ma_uint64 n = 1; n < 1500; n += 37)
        {
            ma_uint64 need = 0;
            ma_resampler_get_required_input_frame_count(&required, n, &need);
            ma_uint64 inCount = need, outCount = n;
            ma_resampler_process_pcm_frames(&required, in.data(), &inCount, out.data(), &outCount);
            requiredMatches = requiredMatches && inCount == need && outCount == n;

            ma_uint64 gives = 0;
            ma_resampler_get_expected_output_frame_count(&expected, n, &gives);
            inCount = n;
            outCount = 8192;
            ma_resampler_process_pcm_frames(&expected, in.data(), &inCount, out.data(), &outCount);
            expectedMatches = expectedMatches && inCount == n && outCount == gives;
        }
        char what[160];
        std::snprintf(what, sizeof(what), "48000 to %u: the required input count is what the outputs consume", rateOut);
        check(requiredMatches, what);
        std::snprintf(what, sizeof(what), "48000 to %u: the expected output count is what the input gives", rateOut);
        check(expectedMatches, what);
        ma_resampler_uninit(&required, NULL);
        ma_resampler_uninit(&expected, NULL);
    }

    // Both resamplers process the same frames, from where each is, with an
    // output: what one gives must be what the other gives, bit for bit.
    // Right after a seek, the outputs are made of the frames it loaded.
    void checkGoOnAlike(ma_resampler &seeked, ma_resampler &played, const float *in, ma_uint64 frames,
                        const char *what)
    {
        std::vector<float> a(8192 * kChannels), b(8192 * kChannels);
        ma_uint64 seekedIn = frames, seekedOut = 8192;
        ma_uint64 playedIn = frames, playedOut = 8192;
        ma_resampler_process_pcm_frames(&seeked, in, &seekedIn, a.data(), &seekedOut);
        ma_resampler_process_pcm_frames(&played, in, &playedIn, b.data(), &playedOut);
        check(seekedIn == frames && playedIn == frames && seekedOut == playedOut && seekedOut > 0 &&
                  std::memcmp(a.data(), b.data(), sizeof(float) * kChannels * (size_t)seekedOut) == 0,
              what);
    }

    // A seek, as ma_resampler_process_pcm_frames documents it: with no output
    // and no output count, it takes every frame of the input count (zeros
    // with no input) and moves on as processing them would; with no input
    // count either, an output count's worth of zeros. A null count is never
    // read or written, and an output with no count is refused. Each seek is
    // compared with a resampler that processed the same frames with an
    // output, by the outputs that follow it at once: those of a seek with
    // input are made of the frames it was given (a seek that loaded zeros in
    // their place would be caught there, and nowhere later, once the
    // history has moved past them). Seeks with no input are made both
    // longer and shorter than the history (156 frames here): only after a
    // short one is any frame from before it still mixed in, so only there
    // would a seek that cleared the history, rather than load its zeros, be
    // caught.
    void testSeek()
    {
        ma_resampler_config config =
            ma_resampler_config_init(ma_format_f32, kChannels, kEngineRate, 44100, ma_resample_algorithm_custom);
        config.pBackendVTable = soloud_device_resampler::vtable();
        ma_resampler seeked, played;
        check(ma_resampler_init(&config, NULL, &seeked) == MA_SUCCESS &&
                  ma_resampler_init(&config, NULL, &played) == MA_SUCCESS,
              "the resampler initialises");
        std::vector<float> in(8192 * kChannels), zeros(8192 * kChannels, 0.0f);
        for (size_t i = 0; i < in.size(); ++i)
            in[i] = (float)std::sin(0.01 * (double)i);
        std::vector<float> a(8192 * kChannels);

        // By the input count: 1000 frames.
        ma_uint64 inCount = 1000;
        check(ma_resampler_process_pcm_frames(&seeked, in.data(), &inCount, NULL, NULL) == MA_SUCCESS &&
                  inCount == 1000,
              "a seek by the input count takes all of it");
        ma_uint64 playedIn = 1000, playedOut = 8192;
        ma_resampler_process_pcm_frames(&played, in.data(), &playedIn, a.data(), &playedOut);
        checkGoOnAlike(seeked, played, in.data() + 1000 * kChannels, 100,
                       "after a seek by the input count the resampler goes on from the frames it was given");

        // The same with no input, and fewer frames than the history holds:
        // 50 frames of zeros, then 20 outputs' worth.
        inCount = 50;
        check(ma_resampler_process_pcm_frames(&seeked, NULL, &inCount, NULL, NULL) == MA_SUCCESS && inCount == 50,
              "a short seek by the input count with no input takes all of it");
        playedIn = 50;
        playedOut = 8192;
        ma_resampler_process_pcm_frames(&played, zeros.data(), &playedIn, a.data(), &playedOut);
        checkGoOnAlike(seeked, played, in.data() + 5000 * kChannels, 100,
                       "after a short seek by the input count with no input the resampler goes on as from zeros "
                       "after the frames before them");
        ma_uint64 shortOut = 20;
        check(ma_resampler_process_pcm_frames(&seeked, NULL, NULL, NULL, &shortOut) == MA_SUCCESS && shortOut == 20,
              "a short seek by the output count with no input gives all of it");
        playedIn = 8192;
        playedOut = 20;
        ma_resampler_process_pcm_frames(&played, zeros.data(), &playedIn, a.data(), &playedOut);
        checkGoOnAlike(seeked, played, in.data() + 5100 * kChannels, 100,
                       "after a short seek by the output count with no input the resampler goes on as from zeros "
                       "after the frames before them");

        // By the input count with no input: 2000 frames of zeros.
        inCount = 2000;
        check(ma_resampler_process_pcm_frames(&seeked, NULL, &inCount, NULL, NULL) == MA_SUCCESS && inCount == 2000,
              "a seek by the input count with no input takes all of it");
        playedIn = 2000;
        playedOut = 8192;
        ma_resampler_process_pcm_frames(&played, zeros.data(), &playedIn, a.data(), &playedOut);
        checkGoOnAlike(seeked, played, in.data() + 1100 * kChannels, 100,
                       "after a seek by the input count with no input the resampler goes on as from zeros");

        // By the output count with no input and no input count: 300 outputs
        // of zeros.
        ma_uint64 outCount = 300;
        check(ma_resampler_process_pcm_frames(&seeked, NULL, NULL, NULL, &outCount) == MA_SUCCESS && outCount == 300,
              "a seek by the output count with no input gives all of it");
        playedIn = 8192;
        playedOut = 300;
        ma_resampler_process_pcm_frames(&played, zeros.data(), &playedIn, a.data(), &playedOut);
        checkGoOnAlike(seeked, played, in.data() + 1200 * kChannels, 4000,
                       "after a seek by the output count with no input the resampler goes on as from zeros");

        inCount = 100;
        check(ma_resampler_process_pcm_frames(&seeked, in.data(), &inCount, a.data(), NULL) == MA_INVALID_ARGS,
              "an output with no output count is refused");
        ma_resampler_uninit(&seeked, NULL);
        ma_resampler_uninit(&played, NULL);
    }
} // namespace

int main()
{
    const std::vector<ma_uint32> tones = {1001, 5001, 10001, 12001, 14001, 16001, 18001, 20001, 22001, 23001, 23901};
    // The passband edges: 0.91 of the lower rate's Nyquist, rounded down.
    testRate(44100, 512, tones, 20065);
    testRate(44100, 471, {10001, 20001, 23001}, 20065);
    testRate(44100, 2048, {10001, 20001, 23001}, 20065);
    testRate(22050, 512, {1001, 5001, 10001, 12001, 16001, 20001}, 10032);
    testRate(32000, 512, {1001, 10001, 14001, 18001, 22001}, 14559);
    testRate(88200, 512, {1001, 10001, 20001, 21001}, 21839);
    testRate(96000, 512, {1001, 10001, 20001, 21001}, 21839);
    // Not a ratio of common rates: 5507 phases, so neighbours are interpolated.
    testRate(44056, 512, {1001, 10001, 16001, 20001, 23001}, 20045);
    // Far under the engine's rate the taps reach their cap: the passband
    // narrows (to 3399 Hz here, checked at its top too, and to no less than
    // 3395 Hz, where a tone checks it) so the stopband still starts at the
    // device's Nyquist, and a tone 1 Hz past it doesn't fold back (to
    // 3999 Hz). A cutoff 5 Hz higher lets it back at -91 dB.
    testRate(8000, 512, {1001, 3001, 3301, 3391, 3395, 4001, 4004, 4101, 6001, 20001, 90001}, 3395, 192000);
    for (ma_uint32 rate : {44100u, 22050u, 88200u, 96000u, 44056u})
        testCounts(rate);
    testSeek();
    if (gFailures)
    {
        std::printf("%d failure(s)\n", gFailures);
        return 1;
    }
    std::printf("All device resampler tests passed.\n");
    return 0;
}
