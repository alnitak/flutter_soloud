#include "soloud_common.h"
#include "player.h"
#include "device_lifecycle_test_hooks.h"
#include "audiobuffer/circular_float_buffer.h"
#include "audiobuffer/pull_buffer_stream.h"
#include "audiobuffer/realtime_stream.h"
#include "filters/filters.h"
#include "soloud.h"
#include "soloud/include/soloud.h"
#include "soloud_timestretch.h"
#include "soloud_wav.h"
// #include "soloud_thread.h"
#include "soloud_file.h"
#include "soloud_wavstream.h"
#include "synth/basic_wave.h"
#include "synth/custom_source.h"
#include "soloud/src/backend/miniaudio/miniaudio.h"
#include "native_audio_decoder.h"
#include "native_stream/native_stream_source.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <limits>
#include <random>
#include <thread>

#ifdef _IS_WIN_
#include <stddef.h> // for size_t
#else
#include <unistd.h>
#endif

namespace
{
    constexpr unsigned int kOggXiphBufferStreamMaxBytes = 512u * 1024u * 1024u;
    constexpr int64_t kDefaultIdleTimeoutMs = 500;
    constexpr int64_t kMaxIdleWaitChunkMs = 24LL * 60 * 60 * 1000;

    // Device lifecycle configuration outlives each Player instance so a native
    // deinit/reinit cycle preserves the user's timeout policy.
    std::atomic<int64_t> gAudioDeviceIdleTimeoutMs{kDefaultIdleTimeoutMs};

    /// Reads [file] from the start, or only its first [maxBytes] bytes when
    /// non-zero.
    bool readFileBytes(SoLoud::DiskFile &file,
                       std::vector<unsigned char> &bytes,
                       size_t maxBytes = 0)
    {
        FILE *fp = file.getFilePtr();
        if (fp == nullptr || std::fseek(fp, 0, SEEK_END) != 0)
        {
            return false;
        }

#ifdef _WIN32
        const int64_t fileSize = _ftelli64(fp);
#else
        const long fileSize = std::ftell(fp);
#endif
        if (fileSize <= 0)
        {
            return false;
        }

        uint64_t toRead = static_cast<uint64_t>(fileSize);
        if (maxBytes > 0 && toRead > static_cast<uint64_t>(maxBytes))
        {
            toRead = static_cast<uint64_t>(maxBytes);
        }
        if (toRead > static_cast<uint64_t>(std::numeric_limits<size_t>::max()))
        {
            return false;
        }

        const size_t size = static_cast<size_t>(toRead);
        bytes.resize(size);
        if (std::fseek(fp, 0, SEEK_SET) != 0)
        {
            return false;
        }
        return std::fread(bytes.data(), 1, size, fp) == size;
    }

    bool isOggXiphBytes(const std::vector<unsigned char> &bytes)
    {
        if (bytes.size() < 35 || std::memcmp(bytes.data(), "OggS", 4) != 0)
        {
            return false;
        }

        size_t scanOffset = 0;
        const size_t scanLimit = std::min(bytes.size(), static_cast<size_t>(64 * 1024));
        while (scanOffset + 27 < scanLimit)
        {
            if (std::memcmp(bytes.data() + scanOffset, "OggS", 4) != 0)
            {
                ++scanOffset;
                continue;
            }

            const uint8_t segmentCount = bytes[scanOffset + 26];
            const size_t segmentTableOffset = scanOffset + 27;
            if (segmentTableOffset + segmentCount > scanLimit)
            {
                return false;
            }

            size_t payloadSize = 0;
            for (uint8_t i = 0; i < segmentCount; ++i)
            {
                payloadSize += bytes[segmentTableOffset + i];
            }

            const size_t payloadOffset = segmentTableOffset + segmentCount;
            if (payloadOffset + payloadSize > bytes.size())
            {
                return false;
            }

            if (payloadSize >= 8 &&
                std::memcmp(bytes.data() + payloadOffset, "OpusHead", 8) == 0)
            {
                return true;
            }

            if (payloadSize >= 13 &&
                std::memcmp(bytes.data() + payloadOffset + 1, "FLAC", 4) == 0 &&
                std::memcmp(bytes.data() + payloadOffset + 9, "fLaC", 4) == 0)
            {
                return true;
            }

            scanOffset = payloadOffset + payloadSize;
        }

        return false;
    }

    PlayerErrors fromDecoderError(DecoderError error)
    {
        switch (error)
        {
        case DecoderError::NoError:
            return noError;
        case DecoderError::FormatNotSupported:
            return audioFormatNotSupported;
        case DecoderError::NoXiphLibs:
            return xiphLibsNotFound;
        case DecoderError::FailedToCreateDecoder:
            return failedToCreateOpusDecoder;
        case DecoderError::ErrorReadingOggOpusPage:
        case DecoderError::CodecError:
            return failedToDecodeOpusPacket;
        }
        return unknownError;
    }

    /// Decode a whole Ogg Opus/FLAC file into a PRESERVED BufferStream.
    ///
    /// The stream is bound to no Player (BufferStream skips its buffering
    /// bookkeeping until one is set), so this runs without the engine's locks;
    /// Player::registerSound() attaches it.
    PlayerErrors decodeOggXiphBufferStream(ActiveSound *activeSound,
                                           std::vector<unsigned char> &bytes,
                                           unsigned int engineSampleRate,
                                           unsigned int engineChannels)
    {
        if (activeSound == nullptr || bytes.empty())
        {
            return invalidParameter;
        }

        // Ogg Opus decodes to the engine's format; FLAC reports its own.
        int sampleRate = static_cast<int>(engineSampleRate);
        int channels = static_cast<int>(engineChannels);
        auto ignoreMetadata = [](AudioMetadata) {};
        StreamDecoder decoder;
        auto [pcm, error] = decoder.decode(bytes, &sampleRate, &channels, ignoreMetadata);
        decoder.setDataEnded();
        // Flush what the decoder held back until it knew the data had ended.
        // A pass can come back empty while data is still pending (a packet
        // that yields no samples), so only a run of them ends the flush early.
        std::vector<unsigned char> noMoreData;
        int emptyPasses = 0;
        while (error == DecoderError::NoError)
        {
            auto [more, moreError] = decoder.decode(noMoreData, &sampleRate, &channels, ignoreMetadata);
            error = moreError;
            if (!more.empty())
            {
                pcm.insert(pcm.end(), more.begin(), more.end());
                emptyPasses = 0;
            }
            if (!decoder.hasPendingData() || (more.empty() && ++emptyPasses >= 64))
                break;
        }
        if (error != DecoderError::NoError)
        {
            return fromDecoderError(error);
        }
        if (sampleRate <= 0)
            sampleRate = static_cast<int>(engineSampleRate);
        if (channels <= 0)
            channels = static_cast<int>(engineChannels);

        activeSound->sound = std::make_unique<SoLoud::BufferStream>();
        activeSound->soundType = TYPE_BUFFER_STREAM;
        PCMformat pcmFormat = {static_cast<unsigned int>(sampleRate),
                               static_cast<unsigned int>(channels), 4,
                               PCM_F32LE};
        auto *bufferStream =
            static_cast<SoLoud::BufferStream *>(activeSound->sound.get());
        PlayerErrors loadError = bufferStream->setBufferStream(
            nullptr,
            activeSound,
            kOggXiphBufferStreamMaxBytes,
            BufferingType::PRESERVED,
            0.0f,
            pcmFormat);
        if (loadError != noError)
        {
            return loadError;
        }

        // In whole-frame chunks: addData() stages its input in a copy, and
        // staging the whole file would hold a third copy of the PCM at once.
        const size_t chunkSamples = static_cast<size_t>(channels) * 16384;
        for (size_t offset = 0; offset < pcm.size(); offset += chunkSamples)
        {
            const size_t count = std::min(chunkSamples, pcm.size() - offset);
            loadError = bufferStream->addData(
                pcm.data() + offset, static_cast<unsigned int>(count * sizeof(float)));
            if (loadError != noError)
            {
                return loadError;
            }
        }
        std::vector<float>().swap(pcm);

        bufferStream->setDataIsEnded();
        return noError;
    }
}

/// Translate a `SoLoud::SOLOUD_ERRORS` value into a `PlayerErrors` one.
///
/// The two enums are NOT interchangeable: they agree up to
/// `FILE_LOAD_FAILED` (3) and then diverge, because `PlayerErrors` inserts
/// `fileAlreadyLoaded` at 4. Casting one to the other silently turns, for
/// example, SoLoud's `NOT_IMPLEMENTED` (6) into `outOfMemory` (6).
static PlayerErrors fromSoLoudError(SoLoud::result result)
{
    switch (result)
    {
    case SoLoud::SO_NO_ERROR:
        return noError;
    case SoLoud::INVALID_PARAMETER:
        return invalidParameter;
    case SoLoud::FILE_NOT_FOUND:
        return fileNotFound;
    case SoLoud::FILE_LOAD_FAILED:
        return fileLoadFailed;
    case SoLoud::DLL_NOT_FOUND:
        return dllNotFound;
    case SoLoud::OUT_OF_MEMORY:
        return outOfMemory;
    case SoLoud::NOT_IMPLEMENTED:
        return notImplemented;
    case SoLoud::FORMAT_NOT_SUPPORTED:
        return audioFormatNotSupported;
    default:
        return unknownError;
    }
}

Player::Player() : mFilters(&soloud, nullptr, nullptr),
                   mPauseThreadRunning(false),
                   mIdleTimeoutMs(
                       gAudioDeviceIdleTimeoutMs.load(
                           std::memory_order_acquire))
{
}

Player::~Player()
{
    try
    {
        dispose();
    }
    catch (...)
    {
    }
#ifndef __EMSCRIPTEN__
    try
    {
        stopPauseEngineScheduler();
    }
    catch (...)
    {
    }
    if (mPauseThread.joinable())
    {
        try
        {
            mPauseThread.join();
        }
        catch (...)
        {
        }
    }
#endif
}

void Player::dispose()
{
    if (!mInited.load(std::memory_order_acquire))
        return;

    SOLOUD_TEST_BARRIER(playerDisposeEntered);

    // Reject new lifecycle work before waking and joining the scheduler.
    mLifecycleRequestsAccepted.store(false, std::memory_order_release);
    soloud.setAudioInterruptionCallback(nullptr, nullptr);
    mInterruptionActive.store(false, std::memory_order_release);
    mInited.store(false, std::memory_order_release);
    stopPauseEngineScheduler();

    // The scheduler join above waits for any device operation it was already
    // performing. Keep the same serialization lock held through the remaining
    // stop and backend teardown so no real device operation can overlap it.
    std::lock_guard<std::mutex> operationLock(
        mDeviceLifecycleOperationMutex);

    // Unregister callbacks before stopping voices. In particular, keep stale
    // Dart callback pointers from being used while teardown destroys sources.
    clearDartCallbackRegistrations();
    setVoiceEndedCallback(nullptr);
    setStateChangedCallback(nullptr);
    setVoiceInactiveCallback(nullptr);

    // Player::dispose() is the sole owner of native sound destruction during
    // engine teardown. This helper deliberately does not evaluate idle policy
    // or request a restart when the timeout is indefinite.
    stopDeviceAndDestroyAllSounds();
    soloud.deinit();
}

void Player::setVoiceEndedCallback(void (*voiceEndedCallback)(unsigned int *, double))
{
    soloud.setVoiceEndedCallback(voiceEndedCallback);
}

void Player::setVoiceInactiveCallback(bool (*voiceInactiveCallback)())
{
    soloud.setVoiceInactiveCallback(voiceInactiveCallback);
}

void Player::setStateChangedCallback(void (*stateChangedCallback)(unsigned int))
{
    soloud.setStateChangedCallback(stateChangedCallback);
}

// Defined in the miniaudio backend (soloud_miniaudio.cpp). Forward-declared
// here so we don't need to pull in the backend-internal header.
namespace SoLoud { void miniaudio_setLowLatency(bool aLowLatency); }
namespace SoLoud { void miniaudio_setLinuxAudioBackend(int aBackend); }
namespace SoLoud { ma_result miniaudio_listPlaybackDevices(std::vector<ma_device_info> &aDevices); }
namespace SoLoud { unsigned int miniaudio_getPlaybackDeviceSampleRate(const ma_device_id *aDeviceID); }
namespace SoLoud { SoLoud::result miniaudio_stopAudioDevice(); }
namespace SoLoud { SoLoud::result miniaudio_startAudioDevice(); }
namespace SoLoud { unsigned int miniaudio_getAudioDeviceState(); }

PlayerErrors Player::init(unsigned int sampleRate, unsigned int bufferSize, unsigned int channels, int deviceID, bool lowLatency, unsigned int devicePeriodFrames, unsigned int renderAheadFrames)
{
    if (mInited.load(std::memory_order_acquire))
        return playerAlreadyInited;

    mLifecycleRequestsAccepted.store(false, std::memory_order_release);

    // Refresh from the published policy: the constructor ran earlier, and
    // setAudioDeviceIdleTimeout() may have been called in between.
    mIdleTimeoutMs.store(
        gAudioDeviceIdleTimeoutMs.load(std::memory_order_acquire),
        std::memory_order_release);

    // Choose the device performance profile before SoLoud opens the backend.
    SoLoud::miniaudio_setLowLatency(lowLatency);

    // Anything below -1 is never a valid device selector.
    if (deviceID < -1)
        return invalidParameter;

    // -1 leaves this null, which asks miniaudio for the OS default device.
    void *playbackInfos_id = nullptr;
    // Must outlive `soloud.init()`: `playbackInfos_id` points into it.
    std::vector<PlaybackDevice> devices;
    if (deviceID >= 0)
    {
        // Get the device list and find the requested device
        devices = listPlaybackDevices();
        size_t const index = (size_t)deviceID;
        if (index >= devices.size())
            return noPlaybackDevicesFound;
        // Use the stored device ID from the PlaybackDevice struct
        playbackInfos_id = (void *)&devices[index].deviceId;
    }

    // Configure the render-ahead ring before the backend opens the device:
    // miniaudio_init() reads this to pick the device period, and
    // postinit_internal() allocates the ring.
    soloud.setRenderAheadConfig(devicePeriodFrames, renderAheadFrames);

    // initialize SoLoud.
    SoLoud::result result;
    try
    {
        result = soloud.init(0, SoLoud::Soloud::MINIAUDIO, sampleRate, bufferSize, channels, playbackInfos_id);
    }
    catch (...)
    {
        // SoLoud may already have allocated its audio mutex or partially
        // opened the backend. Roll all of that back before reporting failure.
        soloud.deinit();
        return backendNotInited;
    }

    if (result != SoLoud::SO_NO_ERROR)
    {
        // A failed backend init can still leave partial miniaudio/SoLoud
        // resources allocated. Initialization failure must be all-or-nothing.
        soloud.deinit();
        return backendNotInited;
    }
    else
    {
        // soloud.init() has already opened and started the device, so the
        // mixer is reading mPostClipScaler by the time this runs. The audio
        // mutex does NOT order the two -- clip_internal() runs after
        // unlockAudioMutex_internal() -- so the field is atomic instead; see
        // its declaration in soloud.h.
        soloud.setPostClipScaler(1.0f);
        mSampleRate = sampleRate;
        mBufferSize = bufferSize;
        mChannels = channels;
        // Start the deferred-pause scheduler now that the engine is in use.
        // Thread creation is part of initialization: if it fails, leave no
        // initialized backend or partially published lifecycle state behind.
        try {
            startPauseEngineScheduler();
        } catch (...) {
            stopPauseEngineScheduler();
            soloud.deinit();
            return backendNotInited;
        }
        mLifecycleRequestsAccepted.store(true, std::memory_order_release);
        mInterruptionActive.store(false, std::memory_order_release);
        soloud.setAudioInterruptionCallback(
            &Player::audioInterruptionCallback, this);
        // A new engine starts with the default 3D update mode.
        m3dAutoUpdate.store(true, std::memory_order_relaxed);
        // Publish initialized state only after all lifecycle support,
        // including interruption routing, is ready.
        mInited.store(true, std::memory_order_release);
        // Treat the freshly initialized engine as having just entered the idle
        // state and apply the configured idle timeout. With a finite timeout
        // (including zero) and nothing playing yet, this schedules the deferred
        // device stop; an indefinite (negative) timeout keeps the device — just
        // started by soloud.init() — running. Any play/unpause before the
        // deadline cancels the pending stop.
        if (mIdleTimeoutMs.load() >= 0)
            pauseEngine();
    }
    // `result` is `SO_NO_ERROR` here (anything else returned above), but map it
    // rather than cast: the two error enums are not interchangeable.
    return fromSoLoudError(result);
}

PlayerErrors Player::changeDevice(int deviceID)
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
        return backendNotInited;

    // Anything below -1 is never a valid device selector.
    if (deviceID < -1)
        return invalidParameter;

    // `nullptr` asks miniaudio for the current OS default output device. The
    // default device doesn't depend on a successful enumeration, so only
    // explicit IDs need the device list (same as `init()` does). Resolve it
    // before entering the lifecycle operation below: enumeration is slow and
    // must not run while holding mDeviceLifecycleOperationMutex.
    void *playbackInfos_id = nullptr;
    // Must outlive `miniaudio_changeDevice()`: `playbackInfos_id` points into it.
    std::vector<PlaybackDevice> devices;
    if (deviceID >= 0)
    {
        // Get the device list and find the requested device
        devices = listPlaybackDevices();
        size_t const index = (size_t)deviceID;
        if (index >= devices.size())
            return noPlaybackDevicesFound;
        // Use the stored device ID from the PlaybackDevice struct
        playbackInfos_id = (void *)&devices[index].deviceId;
    }

    bool shouldStartReplacement = false;
    PlayerErrors changeResult = noError;
    {
        std::lock_guard<std::mutex> operationLock(
            mDeviceLifecycleOperationMutex);
        // Re-check under the lock: the engine can be torn down while the
        // enumeration above is running.
        if (!mInited.load(std::memory_order_acquire) ||
            !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
            return backendNotInited;

        // Taken before the state this decision reads, so playback starting
        // mid-swap is detectable as newer intent below.
        const uint64_t token = currentDeviceRequestGeneration();

        // The replacement device only has to be started if the old one was
        // running, or if the idle policy says it should be. A device stopped by
        // stopAudioDevice() or by the idle timeout stays stopped across the
        // swap.
        const AudioDeviceState previousState = getAudioDeviceState();
        shouldStartReplacement =
            soloud.getActiveVoiceCount() != 0 ||
            mIdleTimeoutMs.load(std::memory_order_acquire) < 0 ||
            previousState == audioDeviceStarted ||
            previousState == audioDeviceStarting;

        SOLOUD_TEST_BARRIER(changeDeviceStartDecided);

        // Device replacement supersedes requests that targeted the old device,
        // but only those: a play() that created its voice after the decision
        // above queued a start that is newer than this swap, and erasing it
        // would leave the replacement stopped under active playback.
        if (!cancelSupersededDeviceRequests(token))
        {
            // Bring the replacement up here rather than relying solely on the
            // surviving request, so there is no window where a live voice is
            // rendering into a stopped device.
            shouldStartReplacement = true;
        }

        const SoLoud::result result =
            soloud.miniaudio_changeDevice(playbackInfos_id);

        // `NOT_IMPLEMENTED` means the engine was built without the miniaudio
        // backend, so there is no device to swap at all.
        if (result == SoLoud::NOT_IMPLEMENTED)
            changeResult = notImplemented;
        // Anything else non-zero is `UNKNOWN_ERROR`: the replacement device
        // could not be initialized or started. The engine itself may well still
        // be initialized, hence not `backendNotInited`.
        else if (result != SoLoud::SO_NO_ERROR)
            changeResult = audioDeviceFailedToStart;
        else if (shouldStartReplacement)
        {
            // Use the normal lifecycle start path so iOS reactivates the
            // AVAudioSession before starting the replacement Audio Unit.
            changeResult = performAudioDeviceStart();
        }
    }

    if (changeResult == noError && shouldStartReplacement)
        evaluateAudioDeviceIdle();
    return changeResult;
}

PlayerErrors Player::setLinuxAudioBackend(LinuxAudioBackend backend)
{
#if (defined(__linux__) || defined(__LINUX__)) && !defined(__ANDROID__)
    SoLoud::miniaudio_setLinuxAudioBackend(static_cast<int>(backend));

    // If the engine is not initialized, the backend is stored and will be used when initialized.
    if (!mInited.load(std::memory_order_acquire))
    {
        return noError;
    }

    bool shouldStartReplacement = false;
    bool restoredPrevious = false;
    PlayerErrors changeResult = noError;
    {
        std::lock_guard<std::mutex> operationLock(
            mDeviceLifecycleOperationMutex);
        if (!mInited.load(std::memory_order_acquire) ||
            !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
            return backendNotInited;

        const uint64_t token = currentDeviceRequestGeneration();
        const AudioDeviceState previousState = getAudioDeviceState();
        shouldStartReplacement =
            soloud.getActiveVoiceCount() != 0 ||
            mIdleTimeoutMs.load(std::memory_order_acquire) < 0 ||
            previousState == audioDeviceStarted ||
            previousState == audioDeviceStarting;

        if (!cancelSupersededDeviceRequests(token))
        {
            shouldStartReplacement = true;
        }

        const SoLoud::result result =
            soloud.miniaudio_changeLinuxBackend(static_cast<int>(backend));

        if (result != SoLoud::SO_NO_ERROR)
        {
            changeResult = audioDeviceFailedToStart;
            // The new backend could not be opened and the previous one was
            // reopened (stopped): bring it back up as it was.
            if (shouldStartReplacement &&
                getAudioDeviceState() != audioDeviceUninitialized)
                restoredPrevious = performAudioDeviceStart() == noError;
        }
        else if (shouldStartReplacement)
        {
            changeResult = performAudioDeviceStart();
        }
    }

    if ((changeResult == noError || restoredPrevious) && shouldStartReplacement)
        evaluateAudioDeviceIdle();
    return changeResult;
#else
    (void)backend;
    return noError;
#endif
}

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
namespace
{
    // What listPlaybackDevices() reports instead of the backend's devices,
    // while a test has set it. See soloudTestSetPlaybackDevices().
    std::mutex gTestPlaybackDevicesMutex;
    bool gTestPlaybackDevicesSet = false;
    std::vector<std::string> gTestPlaybackDeviceNames;
} // namespace

/// Test-only: makes Player::listPlaybackDevices() report [count] devices
/// with these [names], the first one the default, instead of enumerating
/// the backend. A negative [count] restores real enumeration.
extern "C" FFI_PLUGIN_EXPORT void soloudTestSetPlaybackDevices(
    const char *const *names, int count)
{
    std::lock_guard<std::mutex> lock(gTestPlaybackDevicesMutex);
    gTestPlaybackDevicesSet = count >= 0;
    gTestPlaybackDeviceNames.assign(names, names + (count > 0 ? count : 0));
}
#endif

// List available playback devices.
std::vector<PlaybackDevice> Player::listPlaybackDevices()
{
    std::vector<PlaybackDevice> ret;
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
    {
        std::lock_guard<std::mutex> lock(gTestPlaybackDevicesMutex);
        if (gTestPlaybackDevicesSet)
        {
            for (size_t i = 0; i < gTestPlaybackDeviceNames.size(); i++)
            {
                PlaybackDevice device{};
                device.name = gTestPlaybackDeviceNames[i];
                device.isDefault = i == 0;
                device.id = (unsigned int)i;
                ret.push_back(device);
            }
            return ret;
        }
    }
#endif
    // Enumerated by the backend so the list comes from the same audio backend
    // the engine opens devices on: the IDs below are only meaningful to that
    // backend, and `init()` / `changeDevice()` hand them straight to it.
    std::vector<ma_device_info> infos;
    const ma_result result = SoLoud::miniaudio_listPlaybackDevices(infos);
    if (result != MA_SUCCESS)
    {
        printf("Failed to get devices %d\n", result);
        return ret;
    }

    for (size_t i = 0; i < infos.size(); i++)
    {
        PlaybackDevice cd;
        cd.name = infos[i].name;
        cd.isDefault = infos[i].isDefault;
        cd.id = (unsigned int)i;
        cd.deviceId = infos[i].id; // Copy the device ID
        ret.push_back(cd);
    }
    return ret;
}

// The sample rate a playback device works at now, or 0 when it is not known.
unsigned int Player::getPlaybackDeviceSampleRate(int deviceID)
{
    // -1 is the OS default device, which needs no enumeration.
    if (deviceID == -1)
        return SoLoud::miniaudio_getPlaybackDeviceSampleRate(nullptr);
    if (deviceID < -1)
        return 0;

    // As in `init()` and `changeDevice()`: the ID is an index into the list.
    const std::vector<PlaybackDevice> devices = listPlaybackDevices();
    size_t const index = (size_t)deviceID;
    if (index >= devices.size())
        return 0;
    return SoLoud::miniaudio_getPlaybackDeviceSampleRate(&devices[index].deviceId);
}

bool Player::isInited()
{
    return mInited.load(std::memory_order_acquire);
}

int Player::getSoundsCount()
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    return (int)sounds.size();
}

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
int Player::getSoundByHandleCount()
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    return (int)mSoundByHandle.size();
}
#endif

const std::string Player::getErrorString(PlayerErrors errorCode) const
{
    switch (errorCode)
    {
    case noError:
        return "No error";
    case invalidParameter:
        return "error: some parameter is invalid!";
    case fileNotFound:
        return "error: file not found!";
    case fileLoadFailed:
        return "error: file found, but could not be loaded!";
    case fileAlreadyLoaded:
        return "error: file already loaded!";
    case dllNotFound:
        return "error: DLL not found, or wrong DLL!";
    case outOfMemory:
        return "error: out of memory!";
    case notImplemented:
        return "error: feature not implemented!";
    case backendNotInited:
        return "error: player not yet initialized!";
    case filterNotFound:
        return "error: filter not found!";
    case unknownError:
        return "error: unknown error!";
    case nullPointer:
        return "error: nullPointer!";
    case soundHashNotFound:
        return "error: sound hash not found!";
    case visualizationNotEnabled:
        return "error: visualization not enabled!";
    case maxNumberOfFiltersReached:
        return "error: max number of filter reached!";
    case filterAlreadyAdded:
        return "error: filter already added!";
    case playerAlreadyInited:
        return "error: the player is already initialized!";
    case soundHandleNotFound:
        return "error: audio handle is not found!";
    case filterParameterGetError:
        return "error: getting filter parameter error!";
    case noPlaybackDevicesFound:
        return "error: no playback devices found!";
    case pcmBufferFull:
        return "error: pcm buffer full!";
    case hashIsNotABufferStream:
        return "error: hash is not a buffer stream!";
    case streamEndedAlready:
        return "error: trying to add PCM data but the stream is marked to be ended!";
    case failedToCreateOpusDecoder:
        return "error: failed to create Opus decoder!";
    case failedToDecodeOpusPacket:
        return "error: failed to decode Opus packet!";
    case bufferStreamCanBePlayedOnlyOnce:
        return "error: buffer stream can be played only once!";
    case maxActiveVoiceCountReached:
        return "error: the maximum number of active voices has been reached!";
    case wrongBufferTypeToAskForTimeConsumed:
        return "error: trying to get time consumed from wrong buffer type!";
    case bufferStreamWithReleasedBufferTypeCannotBeSeeked:
        return "error: buffer stream with released buffer type cannot be seeked!";
    case audioFormatNotSupported:
        return "error: audio format not supported!";
    case xiphLibsNotFound:
        return "error: Xiph libraries not found!";
    case busIdNotFound:
        return "error: bus id not found!";
    case hashIsNotAPullBufferStream:
        return "error: hash is not a pull buffer stream!";
    case invalidPullBufferState:
        return "error: pull buffer stream is in an invalid state!";
    case audioDeviceFailedToStart:
        return "error: the output audio device could not be started!";
    case failedToStartPlayback:
        return "error: failed to start the playback, no valid voice handle!";
    case hashIsNotARealtimeStream:
        return "error: hash is not a realtime stream!";
    }
    return "Other error";
}

PlayerErrors Player::loadFile(
    const std::string &completeFileName,
    bool loadIntoMem,
    unsigned int *hash)
{
    *hash = 0;
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    return registerSound(
        decodeFile(completeFileName, loadIntoMem, mSampleRate, mChannels), *hash);
}

PlayerErrors Player::loadMem(
    const std::string &uniqueName,
    unsigned char *mem,
    int length,
    bool loadIntoMem,
    unsigned int &hash)
{
    hash = 0;
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    return registerSound(
        decodeMem(uniqueName, mem, length, loadIntoMem, mSampleRate, mChannels), hash);
}

Player::PendingSound Player::decodeFile(
    const std::string &completeFileName,
    bool loadIntoMem,
    unsigned int engineSampleRate,
    unsigned int engineChannels)
{
    SOLOUD_TEST_BARRIER(soundDecodeEntered);

    PendingSound pending;
    pending.sound = std::make_unique<ActiveSound>();
    ActiveSound *newSound = pending.sound.get();
    newSound->completeFileName = completeFileName;

    SoLoud::result result;
    if (loadIntoMem)
    {
        newSound->sound = std::make_unique<SoLoud::Wav>();
        newSound->soundType = TYPE_WAV;
        result = static_cast<SoLoud::Wav *>(newSound->sound.get())->load(completeFileName.c_str());
    }
    else
    {
        newSound->sound = std::make_unique<SoLoud::WavStream>();
        newSound->soundType = TYPE_WAVSTREAM;
        result = static_cast<SoLoud::WavStream *>(newSound->sound.get())->load(completeFileName.c_str());
    }

    pending.error = fromSoLoudError(result);
    if (result != SoLoud::SO_NO_ERROR)
    {
        // Open through DiskFile so Windows converts the UTF-8 path to UTF-16
        // the same way Wav/WavStream did above, and reuse the handle so the
        // header sniff and any fallback read come from the same open file.
        SoLoud::DiskFile file;
        std::vector<unsigned char> header;
        if (file.open(completeFileName.c_str()) == SoLoud::SO_NO_ERROR &&
            readFileBytes(file, header, 64))
        {
            std::vector<unsigned char> bytes;
            if (header.size() >= 4 && std::memcmp(header.data(), "OggS", 4) == 0 &&
                readFileBytes(file, bytes) && isOggXiphBytes(bytes))
            {
                pending.error = decodeOggXiphBufferStream(newSound, bytes, engineSampleRate, engineChannels);
            }
            else if (!loadIntoMem && NativeAudioDecoder::isSupportedNativeFormat(header.data(), header.size()))
            {
#if NATIVE_STREAM_SUPPORTED
                // M4A/MP4 streams from disk: only the container metadata and a
                // short head are decoded here, each voice decodes the rest.
                if (NativeAudioDecoder::isM4aOrMp4(header.data(), header.size()))
                {
                    auto stream = std::make_unique<SoLoud::NativeStream>();
                    if (stream->load(completeFileName.c_str()) == SoLoud::SO_NO_ERROR)
                    {
                        newSound->sound = std::move(stream);
                        newSound->soundType = TYPE_NATIVE_STREAM;
                        pending.error = noError;
                        return pending;
                    }
                }
#endif
                // Other native formats (AAC, AC-3, E-AC-3 elementary streams,
                // and M4A/MP4 without a streaming backend) have no streaming
                // decoder for LoadMode.disk: decode the whole file to PCM instead.
                newSound->sound = std::make_unique<SoLoud::Wav>();
                newSound->soundType = TYPE_WAV;
                if (NativeAudioDecoder::isM4aOrMp4(header.data(), header.size()))
                {
                    result = static_cast<SoLoud::Wav *>(newSound->sound.get())->load(completeFileName.c_str());
                }
                else
                {
                    file.seek(0);
                    result = static_cast<SoLoud::Wav *>(newSound->sound.get())->loadFile(&file);
                }
                pending.error = fromSoLoudError(result);
            }
        }
    }

    return pending;
}

Player::PendingSound Player::decodeMem(
    const std::string &uniqueName,
    unsigned char *mem,
    int length,
    bool loadIntoMem,
    unsigned int engineSampleRate,
    unsigned int engineChannels)
{
    PendingSound pending;
    // The decoders take the length unsigned: a negative one would read
    // gigabytes past [mem].
    if (mem == nullptr || length <= 0)
    {
        pending.error = invalidParameter;
        return pending;
    }
    pending.sound = std::make_unique<ActiveSound>();
    ActiveSound *newSound = pending.sound.get();
    newSound->completeFileName = uniqueName;

    SoLoud::result result;
    if (loadIntoMem)
    {
        newSound->sound = std::make_unique<SoLoud::Wav>();
        newSound->soundType = TYPE_WAV;
        result = static_cast<SoLoud::Wav *>(newSound->sound.get())->loadMem(mem, length, true, true);
    }
    else
    {
        newSound->sound = std::make_unique<SoLoud::WavStream>();
        newSound->soundType = TYPE_WAVSTREAM;
        // [mem] belongs to the caller, who frees it once this returns. The
        // stream streams from its own copy, so it neither keeps nor frees
        // [mem], also when it rejects the data and the fallbacks below read
        // [mem] again.
        result = static_cast<SoLoud::WavStream *>(newSound->sound.get())->loadMem(mem, length, true, true);
    }

    pending.error = fromSoLoudError(result);
    if (result != SoLoud::SO_NO_ERROR)
    {
        std::vector<unsigned char> bytes(mem, mem + length);
        if (isOggXiphBytes(bytes))
        {
            pending.error = decodeOggXiphBufferStream(newSound, bytes, engineSampleRate, engineChannels);
        }
        else if (!loadIntoMem && NativeAudioDecoder::isSupportedNativeFormat(mem, length))
        {
            newSound->sound = std::make_unique<SoLoud::Wav>();
            newSound->soundType = TYPE_WAV;
            result = static_cast<SoLoud::Wav *>(newSound->sound.get())->loadMem(mem, length, true, true);
            pending.error = fromSoLoudError(result);
        }
    }

    return pending;
}

void Player::addSound(std::unique_ptr<ActiveSound> sound)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    const unsigned int soundHash = sound->soundHash;
    ActiveSound *const raw = sound.get();
    mSoundByHash[soundHash] = raw;
    try
    {
        sounds.push_back(std::move(sound));
    }
    catch (...)
    {
        // push_back() left [sound] untouched, and it is destroyed as this
        // unwinds: the index must not keep pointing at it.
        mSoundByHash.erase(soundHash);
        throw;
    }
}

PlayerErrors Player::registerSound(PendingSound pending, unsigned int &hash)
{
    hash = 0;
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;
    if (pending.error != noError || pending.sound == nullptr)
        return pending.error != noError ? pending.error : nullPointer;

    unsigned int newHash = (int32_t)std::hash<std::string>{}(pending.sound->completeFileName) & 0x7fffffff;
    /// check if the sound has already been loaded
    auto const s = findByHash(newHash);

    // If the hash already exists, create a new unique random hash.
    // This allows loading the same file multiple times with unique identifiers.
    if (s != nullptr)
    {
        std::random_device rd;
        std::mt19937 g(rd());
        std::uniform_int_distribution<unsigned int> dist(0, 0x7fffffff);
        do
        {
            newHash = dist(g);
        } while (findByHash(newHash) != nullptr);
    }
    pending.sound->soundHash = newHash;

    if (pending.sound->soundType == TYPE_BUFFER_STREAM)
        static_cast<SoLoud::BufferStream *>(pending.sound->sound.get())->mThePlayer = this;

    pending.sound->filters = std::make_unique<Filters>(&soloud, pending.sound.get(), nullptr);
    addSound(std::move(pending.sound));
    hash = newHash;

    // Return fileAlreadyLoaded if the name hash was already in use,
    // even though we've now loaded a new instance with a unique hash.
    if (s != nullptr)
    {
        return fileAlreadyLoaded;
    }

    return noError;
}

PlayerErrors Player::joinTwoSources(
    const std::string &uniqueName,
    unsigned char *mem1,
    unsigned char *mem2,
    int length1,
    int length2,
    unsigned int &hash)
{
    hash = 0;
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    return registerSound(
        decodeJoinedSources(uniqueName, mem1, mem2, length1, length2, mSampleRate), hash);
}

Player::PendingSound Player::decodeJoinedSources(
    const std::string &uniqueName,
    unsigned char *mem1,
    unsigned char *mem2,
    int length1,
    int length2,
    unsigned int engineSampleRate)
{
    PendingSound pending;
    if (mem1 == nullptr || length1 <= 0 || mem2 == nullptr || length2 <= 0)
    {
        pending.error = invalidParameter;
        return pending;
    }

    SoLoud::Wav wav1;
    SoLoud::result res1 = wav1.loadMem(mem1, length1, false, false);
    if (res1 != SoLoud::SO_NO_ERROR)
    {
        pending.error = fromSoLoudError(res1);
        return pending;
    }

    SoLoud::Wav wav2;
    SoLoud::result res2 = wav2.loadMem(mem2, length2, false, false);
    if (res2 != SoLoud::SO_NO_ERROR)
    {
        pending.error = fromSoLoudError(res2);
        return pending;
    }

    unsigned int samples1 = wav1.mActualSampleCount > 0 ? wav1.mActualSampleCount : wav1.mSampleCount;
    unsigned int samples2 = wav2.mActualSampleCount > 0 ? wav2.mActualSampleCount : wav2.mSampleCount;
    unsigned int ch1 = wav1.mChannels;
    unsigned int ch2 = wav2.mChannels;
    float sr1 = wav1.mBaseSamplerate > 0.0f ? wav1.mBaseSamplerate : 44100.0f;
    float sr2 = wav2.mBaseSamplerate > 0.0f ? wav2.mBaseSamplerate : 44100.0f;

    if (samples1 == 0 || samples2 == 0 || wav1.mData == nullptr || wav2.mData == nullptr)
    {
        pending.error = fileLoadFailed;
        return pending;
    }

    auto downmixPlanarToMono = [](const float *planarData, unsigned int stride,
                                  unsigned int sampleCount, unsigned int channels,
                                  std::vector<float> &monoOut) {
        monoOut.resize(sampleCount);
        if (sampleCount == 0)
            return;
        std::memcpy(monoOut.data(), planarData, sampleCount * sizeof(float));
        if (channels == 1)
            return;
        float *dst = monoOut.data();
        for (unsigned int c = 1; c < channels; ++c)
        {
            const float *plane = planarData + static_cast<size_t>(c) * stride;
            for (unsigned int i = 0; i < sampleCount; ++i)
            {
                dst[i] += plane[i];
            }
        }
        const float invCh = 1.0f / static_cast<float>(channels);
        for (unsigned int i = 0; i < sampleCount; ++i)
        {
            dst[i] *= invCh;
        }
    };

    // Convert wav1 and wav2 to mono (plane-contiguous for SIMD vectorization)
    std::vector<float> mono1;
    downmixPlanarToMono(wav1.mData, wav1.mSampleCount, samples1, ch1, mono1);

    std::vector<float> mono2;
    downmixPlanarToMono(wav2.mData, wav2.mSampleCount, samples2, ch2, mono2);

    // Resample both channels to the engine's sample rate if needed,
    // avoiding real-time resampling during playback in the mixer.
    float targetSampleRate = engineSampleRate > 0 ? static_cast<float>(engineSampleRate) : (sr1 > 0.0f ? sr1 : 44100.0f);

    auto resampleMono = [](std::vector<float> &mono, unsigned int &sampleCount, float srcRate, float dstRate) {
        if (std::abs(srcRate - dstRate) <= 0.01f || sampleCount == 0)
        {
            return;
        }
        ma_uint64 expectedOutFrames = ma_convert_frames(
            NULL,
            0,
            ma_format_f32,
            1,
            static_cast<ma_uint32>(dstRate),
            mono.data(),
            sampleCount,
            ma_format_f32,
            1,
            static_cast<ma_uint32>(srcRate));

        if (expectedOutFrames == 0)
        {
            expectedOutFrames = static_cast<ma_uint64>(
                std::round(static_cast<double>(sampleCount) * static_cast<double>(dstRate) / static_cast<double>(srcRate)));
        }
        if (expectedOutFrames == 0)
        {
            expectedOutFrames = 1;
        }

        std::vector<float> resampled(static_cast<size_t>(expectedOutFrames));
        ma_uint64 convertedFrames = ma_convert_frames(
            resampled.data(),
            expectedOutFrames,
            ma_format_f32,
            1,
            static_cast<ma_uint32>(dstRate),
            mono.data(),
            sampleCount,
            ma_format_f32,
            1,
            static_cast<ma_uint32>(srcRate));

        if (convertedFrames > 0)
        {
            resampled.resize(static_cast<size_t>(convertedFrames));
            mono = std::move(resampled);
            sampleCount = static_cast<unsigned int>(mono.size());
        }
    };

    resampleMono(mono1, samples1, sr1, targetSampleRate);
    resampleMono(mono2, samples2, sr2, targetSampleRate);

    unsigned int maxFrames = std::max(samples1, samples2);
    if (maxFrames == 0)
    {
        pending.error = fileLoadFailed;
        return pending;
    }

    // Allocate stereo buffer: channel 0 (left) followed by channel 1 (right)
    float *stereoData = new float[maxFrames * 2];

    // Left channel
    std::memcpy(stereoData, mono1.data(), samples1 * sizeof(float));
    if (maxFrames > samples1)
    {
        std::memset(stereoData + samples1, 0, (maxFrames - samples1) * sizeof(float));
    }

    // Right channel
    std::memcpy(stereoData + maxFrames, mono2.data(), samples2 * sizeof(float));
    if (maxFrames > samples2)
    {
        std::memset(stereoData + maxFrames + samples2, 0, (maxFrames - samples2) * sizeof(float));
    }

    pending.sound = std::make_unique<ActiveSound>();
    ActiveSound *newSound = pending.sound.get();
    newSound->completeFileName = uniqueName;
    newSound->sound = std::make_unique<SoLoud::Wav>();
    newSound->soundType = TYPE_WAV;

    auto *joinedWav = static_cast<SoLoud::Wav *>(newSound->sound.get());
    // The Wav owns stereoData from here on: it frees it when it rejects it.
    SoLoud::result loadRawRes = joinedWav->loadRawWave(
        stereoData,
        maxFrames * 2,
        targetSampleRate,
        2,     // 2 channels: stereo
        false, // do not copy
        true   // take ownership
    );
    if (loadRawRes != SoLoud::SO_NO_ERROR)
    {
        pending.sound.reset();
    }

    pending.error = fromSoLoudError(loadRawRes);
    return pending;
}

PlayerErrors Player::setBufferStream(
    unsigned int &hash,
    unsigned long maxBufferSize,
    BufferingType bufferingType,
    SoLoud::time bufferingTimeNeeds,
    PCMformat pcmFormat,
    dartOnBufferingCallback_t onBufferingCallback,
    dartOnMetadataCallback_t onMetadataCallback)
{
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    hash = 0;

    std::random_device rd;
    std::mt19937 g(rd());
    std::uniform_int_distribution<unsigned int> dist(1, INT32_MAX);
    do
    {
        hash = dist(g);
    } while (findByHash(hash) != nullptr);

    auto newSound = std::make_unique<ActiveSound>();
    newSound.get()->completeFileName = "";
    newSound.get()->soundHash = hash;

    newSound.get()->sound = std::make_unique<SoLoud::BufferStream>();

    newSound.get()->soundType = SoundType::TYPE_BUFFER_STREAM;
    PlayerErrors e = static_cast<SoLoud::BufferStream *>(newSound.get()->sound.get())->setBufferStream(this, newSound.get(), static_cast<unsigned int>(maxBufferSize), bufferingType, bufferingTimeNeeds, pcmFormat, onBufferingCallback, onMetadataCallback);
    if (e != PlayerErrors::noError)
    {
        hash = 0;
        return e;
    }

    newSound.get()->filters = std::make_unique<Filters>(&soloud, newSound.get(), nullptr);
    addSound(std::move(newSound));

    return e;
}

PlayerErrors Player::setPullBufferStream(
    unsigned int &hash,
    unsigned int bufferSizeBytes,
    double bufferTriggerPosition,
    unsigned int sampleRate,
    unsigned int channels,
    BufferType format,
    uint64_t audioSizeBytes,
    dartOnBufferingCallback_t onBufferingCallback,
    dartOnMetadataCallback_t onMetadataCallback,
    dartOnMoreDataIsNeededCallback_t onMoreDataIsNeededCallback,
    dartOnAudioDurationCallback_t onAudioDurationCallback)
{
    if (!mInited)
        return backendNotInited;

    hash = 0;

    std::random_device rd;
    std::mt19937 g(rd());
    std::uniform_int_distribution<unsigned int> dist(1, INT32_MAX);
    do
    {
        hash = dist(g);
    } while (findByHash(hash) != nullptr);

    auto newSound = std::make_unique<ActiveSound>();
    newSound.get()->completeFileName = "";
    newSound.get()->soundHash = hash;

    newSound.get()->sound = std::make_unique<SoLoud::PullBufferStream>();
    newSound.get()->soundType = SoundType::TYPE_PULL_BUFFER_STREAM;

    auto *pullStream = static_cast<SoLoud::PullBufferStream *>(newSound.get()->sound.get());
    PlayerErrors e = pullStream->setPullBufferStream(
        this, newSound.get(), bufferSizeBytes, bufferTriggerPosition,
        sampleRate, channels, format, audioSizeBytes,
        onBufferingCallback, onMetadataCallback, onMoreDataIsNeededCallback,
        onAudioDurationCallback);
    if (e != PlayerErrors::noError)
    {
        hash = 0;
        return e;
    }

    newSound.get()->filters = std::make_unique<Filters>(&soloud, newSound.get(), nullptr);
    addSound(std::move(newSound));

    return e;
}

PlayerErrors Player::pinPullBufferStream(unsigned int hash,
                                         SoLoud::PullBufferStream *&stream)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto const s = findByHash(hash);

    if (s == nullptr)
        return PlayerErrors::soundHashNotFound;

    if (s->soundType != SoundType::TYPE_PULL_BUFFER_STREAM)
        return PlayerErrors::hashIsNotAPullBufferStream;

    stream = static_cast<SoLoud::PullBufferStream *>(s->sound.get());
    stream->pin();
    return PlayerErrors::noError;
}

namespace
{
    /// Unpins a stream Player::pinPullBufferStream() pinned.
    struct PullStreamUnpinner
    {
        SoLoud::PullBufferStream *stream;
        ~PullStreamUnpinner() { stream->unpin(); }
    };
}

PlayerErrors Player::resetPullBufferStream(unsigned int hash)
{
    // Pinned, see addPullBufferDataStream(): the reset waits for a delivery's
    // decode.
    SoLoud::PullBufferStream *stream = nullptr;
    if (pinPullBufferStream(hash, stream) != PlayerErrors::noError)
        return PlayerErrors::soundHashNotFound;
    const PullStreamUnpinner unpinner{stream};

    stream->resetPullBufferStream();
    return PlayerErrors::noError;
}

PlayerErrors Player::addPullBufferDataStream(
    unsigned int hash,
    const unsigned char *data,
    unsigned int aDataLen,
    uint64_t offset)
{
    // The stream is pinned, not used under sounds_mutex: disposeSound() and
    // disposeAllSound() destroy it only once the calls that pinned it have
    // unpinned it, so a feeder thread never decodes into a destroyed stream.
    // A delivery's decode can take tens of milliseconds, and every other
    // user of sounds_mutex (a voice's end on the mixer's dispatch too) would
    // wait for it.
    SoLoud::PullBufferStream *stream = nullptr;
    const PlayerErrors pinned = pinPullBufferStream(hash, stream);
    if (pinned != PlayerErrors::noError)
        return pinned;
    const PullStreamUnpinner unpinner{stream};
    SOLOUD_TEST_BARRIER(pullDataSoundLookedUp);

    return stream->addAudioData(data, aDataLen, offset);
}

#ifdef __EMSCRIPTEN__
PlayerErrors Player::takeStreamDecoderOutput(unsigned int hash)
{
    SoLoud::PullBufferStream *pullStream = nullptr;
    if (pinPullBufferStream(hash, pullStream) == PlayerErrors::noError)
    {
        const PullStreamUnpinner unpinner{pullStream};
        pullStream->takeDecoderOutput();
        return PlayerErrors::noError;
    }

    const SoundUse s = useSoundByHash(hash);
    if (s == nullptr || s->soundType != SoundType::TYPE_BUFFER_STREAM)
        return PlayerErrors::soundHashNotFound;
    auto *stream = static_cast<SoLoud::BufferStream *>(s->sound.get());
    std::lock_guard<std::recursive_mutex> delivery(stream->mDeliveryMutex);
    stream->takeDecoderOutput();
    return PlayerErrors::noError;
}
#endif

PlayerErrors Player::getPullBufferTimeRange(
    unsigned int hash,
    double *startTime,
    double *endTime)
{
    // Pinned, see addPullBufferDataStream(): the range waits for a
    // delivery's decode.
    SoLoud::PullBufferStream *pullStream = nullptr;
    const PlayerErrors pinned = pinPullBufferStream(hash, pullStream);
    if (pinned != PlayerErrors::noError)
        return pinned;
    const PullStreamUnpinner unpinner{pullStream};

    double start = 0.0;
    double end = 0.0;
    pullStream->getBufferTimeRange(start, end);
    if (startTime != nullptr) *startTime = start;
    if (endTime != nullptr) *endTime = end;
    return PlayerErrors::noError;
}

PlayerErrors Player::setRealtimeStream(
    unsigned int &hash,
    unsigned int sampleRate,
    unsigned int channels,
    BufferType format,
    unsigned int bufferCapacityFrames,
    unsigned int historyFrames)
{
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    hash = 0;

    std::random_device rd;
    std::mt19937 g(rd());
    std::uniform_int_distribution<unsigned int> dist(1, INT32_MAX);
    do
    {
        hash = dist(g);
    } while (findByHash(hash) != nullptr);

    auto newSound = std::make_unique<ActiveSound>();
    newSound->completeFileName = "";
    newSound->soundHash = hash;
    newSound->sound = std::make_unique<SoLoud::RealtimeStream>();
    newSound->soundType = SoundType::TYPE_REALTIME_STREAM;

    auto *realtimeStream = static_cast<SoLoud::RealtimeStream *>(newSound->sound.get());
    PlayerErrors e = realtimeStream->init(
        &soloud, sampleRate, channels, format, bufferCapacityFrames,
        historyFrames);
    if (e != PlayerErrors::noError)
    {
        hash = 0;
        return e;
    }

    newSound->filters = std::make_unique<Filters>(&soloud, newSound.get(), nullptr);
    addSound(std::move(newSound));

    return PlayerErrors::noError;
}

PlayerErrors Player::resetRealtimeStream(unsigned int hash)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto const s = findByHashUnlocked(hash);

    if (s == nullptr)
        return PlayerErrors::soundHashNotFound;

    if (s->soundType != SoundType::TYPE_REALTIME_STREAM)
        return PlayerErrors::hashIsNotARealtimeStream;

    static_cast<SoLoud::RealtimeStream *>(s->sound.get())->resetBuffer();
    return PlayerErrors::noError;
}

// Every RealtimeStream operation below holds sounds_mutex for its whole
// duration, not just for the lookup: disposeSound()/disposeAllSound() remove
// and destroy the ActiveSound only after acquiring it, so this keeps the
// stream (and its ActiveSound::handle list, which injectIntoPlayingWindow()
// reads) alive while a producer thread or isolate is using it. Lock order is
// sounds_mutex -> SoLoud audio mutex, the same as disposeSound() and
// addAudioDataStream().
namespace
{
    /// Whether [numFrames] frames of [rs] fit in a caller buffer holding
    /// [numSamples] samples (frames * channels, for both the interleaved and
    /// the planar layouts).
    bool realtimeFramesFit(const SoLoud::RealtimeStream *rs,
                           unsigned int numFrames,
                           unsigned int numSamples)
    {
        return static_cast<uint64_t>(numFrames) * rs->mChannels <=
               static_cast<uint64_t>(numSamples);
    }
} // namespace

unsigned int Player::pushRealtimeFloat32(
    unsigned int hash,
    const float *data,
    unsigned int numFrames,
    unsigned int numSamples)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    if (rs == nullptr || !realtimeFramesFit(rs, numFrames, numSamples))
        return 0;
    return rs->pushDataFloat32(data, numFrames);
}

unsigned int Player::pushRealtimeInt16(
    unsigned int hash,
    const int16_t *data,
    unsigned int numFrames,
    unsigned int numSamples)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    if (rs == nullptr || !realtimeFramesFit(rs, numFrames, numSamples))
        return 0;
    return rs->pushDataInt16(data, numFrames);
}

unsigned int Player::pushRealtimeClockedFloat32(
    unsigned int hash,
    double soundTime,
    const float *data,
    unsigned int numFrames,
    unsigned int numSamples)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    if (rs == nullptr || !realtimeFramesFit(rs, numFrames, numSamples))
        return 0;
    return rs->pushDataClockedFloat32(soundTime, data, numFrames);
}

unsigned int Player::pushRealtimeScheduledFloat32(
    unsigned int hash,
    double engineTime,
    const float *data,
    unsigned int numFrames,
    unsigned int numSamples)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    if (rs == nullptr || !realtimeFramesFit(rs, numFrames, numSamples))
        return 0;
    return rs->pushDataScheduledFloat32(engineTime, data, numFrames);
}

unsigned int Player::getRealtimeAvailableToRead(unsigned int hash)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    return rs != nullptr ? rs->getAvailableToRead() : 0;
}

unsigned int Player::getRealtimeAvailableToWrite(unsigned int hash)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    return rs != nullptr ? rs->getAvailableToWrite() : 0;
}

unsigned int Player::getRealtimeUnderrunCount(unsigned int hash)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto *rs = findRealtimeStreamUnlocked(hash);
    return rs != nullptr ? rs->getUnderrunCount() : 0;
}

PlayerErrors Player::createCustomAudioSource(
    unsigned int &hash,
    unsigned int sampleRate,
    unsigned int channels,
    SoLoudSourceDspCallback_t callback,
    void *userData,
    SoLoudSourceInstanceLifecycleCallback_t lifecycleCallback,
    bool singleInstance,
    const char *webJsCallbackName,
    bool mustTickWhenInaudible,
    bool killWhenInaudible)
{
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    hash = 0;

    if (sampleRate == 0 || channels == 0 || channels > MAX_CHANNELS)
        return invalidParameter;

    if (callback == nullptr && (webJsCallbackName == nullptr || webJsCallbackName[0] == '\0'))
        return invalidParameter;

    std::random_device rd;
    std::mt19937 g(rd());
    std::uniform_int_distribution<unsigned int> dist(1, INT32_MAX);
    do
    {
        hash = dist(g);
    } while (findByHash(hash) != nullptr);

    auto newSound = std::make_unique<ActiveSound>();
    newSound->completeFileName = "";
    newSound->soundHash = hash;

    auto customSource = std::make_unique<SoLoud::CustomAudioSource>(
        sampleRate, channels, callback, userData, lifecycleCallback,
        singleInstance, webJsCallbackName);
    customSource->setInaudibleBehavior(mustTickWhenInaudible, killWhenInaudible);

    newSound->sound = std::move(customSource);
    newSound->soundType = SoundType::TYPE_CUSTOM_SOURCE;
    newSound->filters = std::make_unique<Filters>(&soloud, newSound.get(), nullptr);

    addSound(std::move(newSound));

    return PlayerErrors::noError;
}

PlayerErrors Player::addAudioDataStream(
    unsigned int hash,
    const unsigned char *data,
    unsigned int aDataLen)
{
    // Pin instead of holding sounds_mutex through a decode. A voice
    // ending on the mixer needs that mutex to remove its handle.
    const SoundUse s = useSoundByHash(hash);

    if (s == nullptr)
        return PlayerErrors::soundHashNotFound;

    if (s->soundType != SoundType::TYPE_BUFFER_STREAM)
        return hashIsNotABufferStream;

    auto *stream = static_cast<SoLoud::BufferStream *>(s->sound.get());
    std::lock_guard<std::recursive_mutex> delivery(stream->mDeliveryMutex);
    return stream->addData(data, aDataLen, false);
}

PlayerErrors Player::resetBufferStream(unsigned int hash)
{
    const SoundUse s = useSoundByHash(hash);

    if (s == nullptr || s->soundType != SoundType::TYPE_BUFFER_STREAM)
    {
        return PlayerErrors::soundHashNotFound;
    }

    auto *stream = static_cast<SoLoud::BufferStream *>(s->sound.get());
    std::lock_guard<std::recursive_mutex> delivery(stream->mDeliveryMutex);
    // Reset seeks every voice in the sound's handle list.
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    stream->resetBuffer();
    return PlayerErrors::noError;
}

PlayerErrors Player::setBufferIcyMetaInt(unsigned int hash, int icyMetaInt)
{
    const SoundUse s = useSoundByHash(hash);

    if (s == nullptr || s->soundType != SoundType::TYPE_BUFFER_STREAM)
    {
        return PlayerErrors::soundHashNotFound;
    }

    auto *stream = static_cast<SoLoud::BufferStream *>(s->sound.get());
    std::lock_guard<std::recursive_mutex> delivery(stream->mDeliveryMutex);
    stream->setBufferIcyMetaInt(icyMetaInt);
    return PlayerErrors::noError;
}

PlayerErrors Player::getStreamTimeConsumed(unsigned int hash, float *timeConsumed)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto const s = findByHash(hash);

    if (s == nullptr || s->soundType != SoundType::TYPE_BUFFER_STREAM)
        return PlayerErrors::soundHashNotFound;

    if (static_cast<SoLoud::BufferStream *>(s->sound.get())->getBufferingType() != BufferingType::RELEASED)
        return PlayerErrors::wrongBufferTypeToAskForTimeConsumed;

    *timeConsumed = static_cast<float>(static_cast<SoLoud::BufferStream *>(s->sound.get())->getStreamTimeConsumed());
    return PlayerErrors::noError;
}

PlayerErrors Player::setDataIsEnded(unsigned int hash)
{
    const SoundUse s = useSoundByHash(hash);

    if (s == nullptr || s->soundType != SoundType::TYPE_BUFFER_STREAM)
        return PlayerErrors::soundHashNotFound;

    auto *stream = static_cast<SoLoud::BufferStream *>(s->sound.get());
    std::lock_guard<std::recursive_mutex> delivery(stream->mDeliveryMutex);
    stream->setDataIsEnded();
    return PlayerErrors::noError;
}

bool Player::runWithSoundsLock(const std::function<void()> &work,
                               const std::function<bool()> &cancelled)
{
    if (!cancelled)
    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        work();
        return true;
    }
    for (;;)
    {
        {
            std::unique_lock<std::recursive_mutex> lock(sounds_mutex,
                                                        std::try_to_lock);
            if (lock.owns_lock())
            {
                if (cancelled())
                    return false;
                work();
                return true;
            }
        }
        if (cancelled())
            return false;
        // Held for as long as a play, a delivery or a disposal takes: rarely
        // long, and the caller has nothing else to do meanwhile.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

PlayerErrors Player::getBufferSize(unsigned int hash, unsigned int *sizeInBytes)
{
    const SoundUse s = useSoundByHash(hash);

    if (s == nullptr || s->soundType != SoundType::TYPE_BUFFER_STREAM)
        return PlayerErrors::soundHashNotFound;

    auto *bufferStream = static_cast<SoLoud::BufferStream *>(s->sound.get());
    std::lock_guard<std::recursive_mutex> delivery(bufferStream->mDeliveryMutex);
    std::lock_guard<std::recursive_mutex> bufferLock(bufferStream->mBuffer.bufferMutex);
    *sizeInBytes = static_cast<unsigned int>(
        bufferStream->mBuffer.getActiveSizeInBytes() +
        bufferStream->buffer.size());
    return PlayerErrors::noError;
}

PlayerErrors Player::loadWaveform(
    int waveform,
    bool superWave,
    float scale,
    float detune,
    unsigned int &hash)
{
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    hash = 0;

    std::random_device rd;
    std::mt19937 g(rd());
    std::uniform_int_distribution<unsigned int> dist(1, INT32_MAX);
    do
    {
        hash = dist(g);
    } while (findByHash(hash) != nullptr);

    // Built in full before it is listed, so an allocation that fails leaves
    // nothing behind.
    auto added = std::make_unique<ActiveSound>();
    added->completeFileName = "";
    added->soundHash = hash;
    // [waveform] comes from Dart as a plain integer: it is stored as one (an
    // unknown id plays as a square wave), not converted to the enum.
    auto basicWave = std::make_unique<Basicwave>(SoLoud::Soloud::WAVE_SQUARE, superWave, scale, detune);
    basicWave->setWaveform(waveform);
    basicWave->setSamplerate(mSampleRate);
    added->sound = std::move(basicWave);
    added->soundType = TYPE_SYNTH;
    added->filters = std::make_unique<Filters>(&soloud, added.get(), nullptr);
    addSound(std::move(added));

    return noError;
}

void Player::setWaveformScale(unsigned int soundHash, float newScale)
{
    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->soundType != TYPE_SYNTH)
        return;

    static_cast<Basicwave *>(s->sound.get())->setScale(newScale);
}

void Player::setWaveformDetune(unsigned int soundHash, float newDetune)
{
    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->soundType != TYPE_SYNTH)
        return;

    static_cast<Basicwave *>(s->sound.get())->setDetune(newDetune);
}

void Player::setWaveform(unsigned int soundHash, int newWaveform)
{
    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->soundType != TYPE_SYNTH)
        return;

    static_cast<Basicwave *>(s->sound.get())->setWaveform(newWaveform);
}

void Player::setWaveformFreq(unsigned int soundHash, float newFreq)
{
    // A NaN or infinite frequency would leave the oscillator's phase
    // non-finite for good.
    if (!std::isfinite(newFreq))
        return;

    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->soundType != TYPE_SYNTH)
        return;

    static_cast<Basicwave *>(s->sound.get())->setFreq(newFreq);
}

void Player::setWaveformSuperwave(unsigned int soundHash, bool superwave)
{
    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->soundType != TYPE_SYNTH)
        return;

    static_cast<Basicwave *>(s->sound.get())->setSuperWave(superwave);
}

template <typename Change, typename Record>
void Player::changePause(SoLoud::handle handle, Change change, Record record)
{
    // A delivery checks the engine pause and its record under sounds_mutex.
    // Do not let it see a user pause as a buffering pause between the two
    // updates. Pin before locking, as disposal may race us.
    const bool group = soloud.isVoiceGroup(handle);
    const SoundUse sound = group ? SoundUse() : useSoundByHandle(handle);
    std::unique_lock<std::recursive_mutex> streams(sounds_mutex, std::defer_lock);
    if (group || (sound != nullptr &&
                  (sound->soundType == SoundType::TYPE_BUFFER_STREAM ||
                   sound->soundType == SoundType::TYPE_PULL_BUFFER_STREAM)))
        streams.lock();

    change();
    if (!streams.owns_lock())
        return;

    // A group has no ActiveSound of its own. Copy its members while the
    // array is stable, then use the same pause bookkeeping as for individual
    // handles without nesting the audio mutex.
    SoLoud::handle members[VOICE_COUNT];
    const unsigned int count = voicesOf(handle, members);
    for (unsigned int i = 0; i < count; ++i)
    {
        ActiveSound *s = sound;
        if (group)
            s = findByHandle(members[i]);
        if (s == nullptr)
            continue;
        for (auto &voice : s->handle)
        {
            if (voice.handle == members[i])
            {
                record(voice, *s);
                break;
            }
        }
    }
}

void Player::takeOverPause(ActiveHandle &voice, ActiveSound &sound)
{
    voice.isBufferingPaused = false;
    voice.pauseDueAt = MAX_DOUBLE;
    // A mixer pause made before the user action no longer applies.
    if (sound.soundType == SoundType::TYPE_BUFFER_STREAM)
        static_cast<SoLoud::BufferStream *>(sound.sound.get())
            ->takeBufferingPause(voice.handle);
    if (sound.soundType == SoundType::TYPE_PULL_BUFFER_STREAM)
        static_cast<SoLoud::PullBufferStream *>(sound.sound.get())
            ->takeBufferingPause();
}

void Player::applyPauseState(unsigned int handle, bool pause, bool isUserAction,
                             double fadeTime)
{
    changePause(
        handle,
        [&]
        {
            // A fade out is the work of the mixer: while the audio device is
            // not running it would not advance, and the pause at its end
            // would wait for the device. Nothing is heard then, so the voice
            // can be paused at once. A fade in waits for the mixer by itself.
            if (fadeTime > 0 &&
                (!pause || getAudioDeviceState() == audioDeviceStarted))
                soloud.setPauseWithFade(handle, pause, fadeTime);
            else
                soloud.setPause(handle, pause);
        },
        [&](ActiveHandle &voice, ActiveSound &sound)
        {
            if (isUserAction)
            {
                takeOverPause(voice, sound);
                return;
            }
            voice.isBufferingPaused = pause;
            // The voice goes on, and so does the time to its scheduled pause.
            if (!pause && voice.pauseDueAt != MAX_DOUBLE)
            {
                const SoLoud::handle resumed = voice.handle;
                const SoLoud::time due = voice.pauseDueAt;
                soloud.schedulePause(resumed, due - soloud.getStreamTime(resumed));
            }
        });

    if (!pause)
    {
        // Unpausing queues device startup on the lifecycle scheduler instead of
        // starting the device inline: ma_device_start() blocks for tens of
        // milliseconds (seconds on some Android devices) and this runs on the
        // FFI (UI) thread.
        resumeEngine();
        return;
    }

    // When pausing, let the idle policy decide whether the device should be
    // stopped. The scheduler performs the authoritative active-voice check.
    // A voice that is fading to its pause is still active: the mixer asks
    // for the check again when it pauses the voice.
    evaluateAudioDeviceIdle();
}

PlayerErrors Player::setPause(unsigned int handle, bool pause, bool isUserAction,
                              double fadeTime)
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
    {
        return PlayerErrors::backendNotInited;
    }

    if (!isValidHandle(handle))
        return PlayerErrors::soundHandleNotFound;

    applyPauseState(handle, pause, isUserAction, fadeTime);
    return PlayerErrors::noError;
}

PlayerErrors Player::pauseSwitch(unsigned int handle)
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
    {
        return PlayerErrors::backendNotInited;
    }

    if (!isValidHandle(handle))
        return PlayerErrors::soundHandleNotFound;

    applyPauseState(handle, !soloud.getPause(handle), true);

    return PlayerErrors::noError;
}

void Player::evaluateAudioDeviceIdle()
{
    std::lock_guard<std::mutex> interruptionLock(mInterruptionMutex);
    evaluateAudioDeviceIdleLocked();
}

bool Player::requestAudioDeviceIdleFromMixer()
{
    // The mixer must not wait here. An OS interruption's handler holds this
    // lock while it handles the interruption, and every lifecycle request
    // from a control thread holds it too. While the mixer waited, nothing
    // would be mixed.
    std::unique_lock<std::mutex> interruptionLock(mInterruptionMutex,
                                                  std::try_to_lock);
    if (!interruptionLock.owns_lock())
        return false;
    evaluateAudioDeviceIdleLocked();
    return true;
}

void Player::evaluateAudioDeviceIdleLocked()
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire) ||
        mInterruptionActive.load(std::memory_order_acquire))
    {
        return;
    }
#ifdef __EMSCRIPTEN__
    // The mixer invokes the inactive callback only after releasing SoLoud's
    // audio mutex, so this count is safe even for scheduled/natural endings.
    if (soloud.getActiveVoiceCount() == 0 &&
        mIdleTimeoutMs.load(std::memory_order_acquire) >= 0)
        soloud.pause();
#else
    // Do not inspect SoLoud voice state on the FFI caller thread.
    //
    // The lifecycle scheduler performs the authoritative active-voice check
    // after the configured timeout and immediately before stopping the
    // device.
    requestDeviceLifecycle(DeviceLifecycleRequest::idleStop);
#endif
}

void Player::audioInterruptionCallback(void *context, bool began)
{
    if (context != nullptr)
        static_cast<Player *>(context)->handleAudioInterruption(began);
}

void Player::handleAudioInterruption(bool began)
{
    {
        std::lock_guard<std::mutex> interruptionLock(mInterruptionMutex);
        SOLOUD_TEST_BARRIER(audioInterruptionLocked);
        if (!mInited.load(std::memory_order_acquire) ||
            !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
            return;

        mInterruptionActive.store(began, std::memory_order_release);
        if (began)
        {
#ifdef __EMSCRIPTEN__
            soloud.pause();
#else
            // This immediate stop supersedes pending starts/idle deadlines.
            // The callback only posts work; the backend call runs on the
            // scheduler.
            requestDeviceLifecycle(DeviceLifecycleRequest::interruptionStop);
#endif
            return;
        }

        if (mIdleTimeoutMs.load(std::memory_order_acquire) < 0)
        {
            // Indefinite keep-alive: recover whether or not anything plays.
#ifdef __EMSCRIPTEN__
            // Web has no lifecycle scheduler thread. Its AudioContext
            // operations are nonblocking, so recover inline.
            soloud.resume();
#else
            requestDeviceLifecycle(DeviceLifecycleRequest::start);
#endif
            return;
        }
    }

    // Recover only for active playback. A finite timeout with an idle engine
    // leaves the interruption-stopped device stopped; a later play or unpause
    // starts it normally.
    //
    // Counting the active voices waits for SoLoud's audio mutex: for the
    // mixer's mix, or a stream's seek inside it. That wait is made without
    // mInterruptionMutex, which every lifecycle request takes: a play's or an
    // unpause's start request on the UI thread would otherwise wait for the
    // mix along with this handler. Unlocking the audio mutex can also report
    // ended voices on this thread, and their report takes sounds_mutex; a
    // buffering check holds sounds_mutex while it asks for a start or an idle
    // stop (mInterruptionMutex), so counting under mInterruptionMutex could
    // deadlock against it.
    SOLOUD_TEST_BARRIER(audioInterruptionCounting);
    if (soloud.getActiveVoiceCount() == 0)
        return;
    SOLOUD_TEST_BARRIER(audioInterruptionCounted);

    std::lock_guard<std::mutex> interruptionLock(mInterruptionMutex);
    // A teardown or a new interruption may have begun meanwhile.
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire) ||
        mInterruptionActive.load(std::memory_order_acquire))
        return;
#ifdef __EMSCRIPTEN__
    soloud.resume();
#else
    requestDeviceLifecycle(DeviceLifecycleRequest::start);
#endif
    // The voices counted may have stopped since, and asked for an idle stop
    // that this start has just superseded. Evaluate again, after the start:
    // the device stops once idle, as the timeout says, only if no voice is
    // active by then.
    evaluateAudioDeviceIdleLocked();
}

// On some platforms (notably iOS) the OS can take a short time to fully
// tear down or hand back the audio session after the last active voice is
// stopped/paused. If we pause the SoLoud engine immediately, a subsequent
// play/resume request can arrive while the audio device is still settling,
// which can cause the OS to keep the Control Center / lock-screen media
// controls in an inconsistent state or to fail to restart playback cleanly.
//
// To avoid this, we defer the engine pause by ~500 ms. This gives the audio
// backend and the OS enough time to stabilize, while still pausing the
// engine promptly once no voices remain active. It also coalesces rapid
// stop/pause events so we don't pause/unpause the device repeatedly. The
// latter happens when stopping many sounds in a short time and new sounds
// are then started causing a lag when starting to play again.
//
// Instead of spawning a detached thread for every request, a single
// persistent scheduler thread handles all device lifecycle requests.
void Player::pauseEngine()
{
    std::lock_guard<std::mutex> interruptionLock(mInterruptionMutex);
    if (!mLifecycleRequestsAccepted.load(std::memory_order_acquire) ||
        mInterruptionActive.load(std::memory_order_acquire))
        return;
#ifdef __EMSCRIPTEN__
    // Web: the wasm build is single-threaded (no pthreads), so the deferred
    // scheduler thread cannot run. Pause the device immediately instead. The
    // browser's AudioContext does not have the OS audio-session settling issue
    // that motivates the delay on native platforms.
    if (mInited.load(std::memory_order_acquire) &&
        soloud.getActiveVoiceCount() == 0 && mIdleTimeoutMs.load() >= 0)
        soloud.pause();
#else
    requestDeviceLifecycle(DeviceLifecycleRequest::idleStop);
#endif
}

// Restart the audio device off the UI thread. The native ma_device_start()
// blocks for tens of milliseconds (seconds on some Android devices) while the
// OS restarts the device, so running it inline on the FFI (UI) thread freezes
// the app. Post the request to the same scheduler thread that handles the
// deferred pause; it calls soloud.resume() there instead. A newer start request
// invalidates a pending deferred pause so a play() arriving during the pause
// coalescing window keeps the device running.
void Player::resumeEngine()
{
    std::lock_guard<std::mutex> interruptionLock(mInterruptionMutex);
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire) ||
        mInterruptionActive.load(std::memory_order_acquire))
        return;
#ifdef __EMSCRIPTEN__
    // Web: the wasm build is single-threaded (no pthreads), so there is no
    // scheduler thread. The AudioContext resume is effectively instant, so
    // start the device inline.
    soloud.resume();
#else
    requestDeviceLifecycle(DeviceLifecycleRequest::start);
#endif
}

void Player::publishAudioDeviceIdleTimeout(int64_t timeoutMs)
{
    gAudioDeviceIdleTimeoutMs.store(timeoutMs, std::memory_order_release);
}

void Player::applyPublishedAudioDeviceIdleTimeout()
{
    setAudioDeviceIdleTimeout(
        gAudioDeviceIdleTimeoutMs.load(std::memory_order_acquire));
}

void Player::setAudioDeviceIdleTimeout(int64_t timeoutMs)
{
    publishAudioDeviceIdleTimeout(timeoutMs);
    // Stored even when the engine is not initialized, so init() cannot start
    // from a value that was superseded before it ran.
    mIdleTimeoutMs.store(timeoutMs, std::memory_order_release);

    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
        return;

    if (timeoutMs < 0)
    {
        // Indefinite timeout: start the device now (off the UI thread) and
        // cancel any pending deferred idle-pause, so the device keeps running
        // even with no active voices.
        resumeEngine();
    }
    else
    {
        // Queue an idle-stop request immediately. The scheduler applies the
        // timeout and performs the authoritative active-voice check.
        evaluateAudioDeviceIdle();
    }
}

PlayerErrors Player::performAudioDeviceStop(bool explicitRequest)
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
        return backendNotInited;

    // Web deliberately suppresses automatic idle pauses, but an explicit stop
    // must still operate the device. Native explicit and automatic stops both
    // reach the same miniaudio backend operation through these two entry paths.
    SoLoud::result result = explicitRequest
        ? SoLoud::miniaudio_stopAudioDevice()
        : soloud.pause();
    if (result != SoLoud::SO_NO_ERROR)
        return unknownError;
    return noError;
}

PlayerErrors Player::performAudioDeviceStart()
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
        return backendNotInited;
    if (mInterruptionActive.load(std::memory_order_acquire))
        return noError;

    SOLOUD_TEST_BARRIER(performAudioDeviceStartEntered);

    // Use the normal resume hook so iOS reactivates AVAudioSession before the
    // Audio Unit is restarted.
    SoLoud::result result = soloud.resume();
    if (result == SoLoud::SO_NO_ERROR)
        return noError;

    // The start failed. Rebuild the device and try once more before giving up.
    //
    // The backend keeps the stream open across an idle stop, so a device that
    // has been stopped for a while can be holding a stream the OS has since
    // invalidated. On Android this is the common case: AAudio only reports a
    // disconnect through the error callback of a *running* stream, so a stream
    // that is torn down while stopped -- a route change, or the framework
    // reclaiming resources from a backgrounded app -- is never rerouted, and
    // the staleness only surfaces here, as AAudioStream_requestStart failing.
    //
    // Replacing the device recreates the stream against the current default
    // output. Voices, loaded sources and filters all live in SoLoud rather than
    // in the device, so playback resumes where it left off.
    //
    // Callers hold mDeviceLifecycleOperationMutex, so this cannot interleave
    // with another device operation. One retry only: if a freshly built device
    // will not start either, the failure is not staleness.
    const SoLoud::result rebuilt = soloud.miniaudio_changeDevice(nullptr);
    if (rebuilt != SoLoud::SO_NO_ERROR)
        return audioDeviceFailedToStart;

    result = soloud.resume();
    if (result != SoLoud::SO_NO_ERROR)
        return audioDeviceFailedToStart;
    return noError;
}

void Player::reportAutomaticDeviceStartFailure()
{
    soloud.notifyStateChanged(
        (unsigned int)PlayerStateEvents::event_audio_device_start_failed);
}

void Player::invalidatePendingDeviceRequest()
{
#ifndef __EMSCRIPTEN__
    {
        std::lock_guard<std::mutex> lock(mPauseMutex);
        mPendingDeviceRequest = DeviceLifecycleRequest::none;
        mIdleStopRequestedAfterImmediateOperation = false;
        mStartRequestedAfterInterruptionStop = false;
        ++mDeviceRequestGeneration;
    }
    mPauseCv.notify_one();
#endif
}

uint64_t Player::currentDeviceRequestGeneration()
{
#ifdef __EMSCRIPTEN__
    return 0;
#else
    std::lock_guard<std::mutex> lock(mPauseMutex);
    return mDeviceRequestGeneration;
#endif
}

bool Player::cancelSupersededDeviceRequests(uint64_t token)
{
#ifdef __EMSCRIPTEN__
    // Web posts no lifecycle requests at all: there is no scheduler thread, so
    // every path acts inline and there is nothing queued to lose.
    (void)token;
    return true;
#else
    {
        std::lock_guard<std::mutex> lock(mPauseMutex);

        if (mDeviceRequestGeneration != token)
        {
            // Something landed after the caller's decision. Only immediate work
            // carries intent a direct operation must not erase; a newer idle
            // request is still safe to drop.
            const bool newerImmediateIntent =
                mPendingDeviceRequest == DeviceLifecycleRequest::start ||
                mPendingDeviceRequest ==
                    DeviceLifecycleRequest::interruptionStop ||
                mImmediateDeviceRequestInFlight ==
                    DeviceLifecycleRequest::start ||
                mImmediateDeviceRequestInFlight ==
                    DeviceLifecycleRequest::interruptionStop ||
                mStartRequestedAfterInterruptionStop;
            if (newerImmediateIntent)
                return false;
        }

        mPendingDeviceRequest = DeviceLifecycleRequest::none;
        mIdleStopRequestedAfterImmediateOperation = false;
        mStartRequestedAfterInterruptionStop = false;
        ++mDeviceRequestGeneration;
    }
    mPauseCv.notify_one();
    return true;
#endif
}

bool Player::isDeviceRequestCurrent(uint64_t generation)
{
#ifdef __EMSCRIPTEN__
    (void)generation;
    return true;
#else
    std::lock_guard<std::mutex> lock(mPauseMutex);
    return !mStopPauseThread &&
           mDeviceRequestGeneration == generation;
#endif
}

PlayerErrors Player::stopAudioDevice(bool force)
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
        return backendNotInited;

    std::lock_guard<std::mutex> operationLock(
        mDeviceLifecycleOperationMutex);

    // Taken before the active-voice count is read, so a play() that creates its
    // voice and queues a start while this operation is deciding is detectable
    // as newer intent below. play() deliberately does not wait for this mutex,
    // so that window is reachable in ordinary use.
    const uint64_t token = currentDeviceRequestGeneration();

    // The conditional form is intentionally a successful no-op while any
    // voice is active.
    if (!force && soloud.getActiveVoiceCount() != 0)
        return noError;

    SOLOUD_TEST_BARRIER(stopAudioDeviceVoiceCountObserved);

    if (!cancelSupersededDeviceRequests(token))
    {
        // A start (playback, an unpause) or an OS interruption stop landed
        // after the decision above. It is newer than this stop, so it stays
        // queued.
        if (!force)
        {
            // The conditional form asked to stop only while idle, and the
            // engine is no longer idle. Leaving the device running is the
            // documented successful no-op.
            return noError;
        }
        // A forced stop is an explicit instruction and still stops the device.
        // The newer request survives, so the scheduler restarts the device
        // afterwards -- native acquisition order decides, and neither request
        // is lost.
    }

    return performAudioDeviceStop(true);
}

PlayerErrors Player::startAudioDevice()
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
        return backendNotInited;

    PlayerErrors result;
    {
        std::lock_guard<std::mutex> operationLock(
            mDeviceLifecycleOperationMutex);

        // An explicit start is an authoritative request from the app, so it
        // clears the interruption latch rather than being suppressed by it.
        //
        // Returning noError here without touching the device made this API
        // able to report success while leaving the device stopped, and the
        // latch can be stuck: iOS does not reliably deliver
        // AVAudioSessionInterruptionTypeEnded -- notably when the interruption
        // ends while the app is backgrounded or suspended -- and the flag is
        // otherwise only cleared by init()/deinit(). Once missed, every later
        // start was a silent no-op for the lifetime of the engine.
        //
        // If an interruption really is still in force the OS refuses to
        // activate the session and the start below fails, which surfaces a real
        // error instead of a false success. A genuine new interruption arriving
        // afterwards sets the flag again through the normal callback.
        //
        // Clearing the latch and cancelling superseded work happen under
        // mInterruptionMutex so they are atomic with respect to the OS
        // interruption callback. Without that, a genuine interruption arriving
        // in this window is indistinguishable from the stale flag this is meant
        // to clear, and the cancellation below would erase the stop it queued.
        uint64_t token;
        {
            std::lock_guard<std::mutex> interruptionLock(mInterruptionMutex);
            mInterruptionActive.store(false, std::memory_order_release);
            // Cancel a stale delayed idle stop before prewarming the device.
            // Nothing concurrent can be newer than this point: the latch and
            // the request queue moved together.
            invalidatePendingDeviceRequest();
            token = currentDeviceRequestGeneration();
        }

        SOLOUD_TEST_BARRIER(startAudioDeviceLatchCleared);

        result = performAudioDeviceStart();
        if (result == noError)
        {
            if (mInterruptionActive.load(std::memory_order_acquire))
            {
                // A genuine interruption arrived while the start was in flight,
                // so performAudioDeviceStart() skipped it. Reporting success
                // here is exactly the "succeeded but left the device stopped"
                // bug this API exists to avoid, and cancelling now would erase
                // the interruption stop the callback queued.
                result = audioDeviceFailedToStart;
            }
            else
            {
                // Only cancel work that predates the completed start.
                cancelSupersededDeviceRequests(token);
            }
        }
    }

    if (result == noError)
        evaluateAudioDeviceIdle();
    return result;
}

AudioDeviceState Player::getAudioDeviceState()
{
    if (!mInited.load(std::memory_order_acquire))
        return audioDeviceUninitialized;

    return (AudioDeviceState)SoLoud::miniaudio_getAudioDeviceState();
}

bool Player::requestDeviceLifecycle(DeviceLifecycleRequest request)
{
#ifdef __EMSCRIPTEN__
    (void)request;
    return false;
#else
    bool shouldNotify = false;

    {
        std::lock_guard<std::mutex> lock(mPauseMutex);

        if (!mPauseThreadRunning || mStopPauseThread)
            return false;

        const bool immediatePending =
            mPendingDeviceRequest == DeviceLifecycleRequest::start ||
            mPendingDeviceRequest ==
                DeviceLifecycleRequest::interruptionStop;

        const bool immediateInFlight =
            mImmediateDeviceRequestInFlight == DeviceLifecycleRequest::start ||
            mImmediateDeviceRequestInFlight ==
                DeviceLifecycleRequest::interruptionStop;

        switch (request)
        {
        case DeviceLifecycleRequest::idleStop:
            if (immediatePending || immediateInFlight)
            {
                // Do not replace the immediate operation or advance the
                // generation that validates it. Run a fresh idle timeout
                // after the immediate operation completes.
                mIdleStopRequestedAfterImmediateOperation = true;
                return true;
            }

            // A newer idle request restarts an existing idle deadline.
            mPendingDeviceRequest = DeviceLifecycleRequest::idleStop;
            ++mDeviceRequestGeneration;
            shouldNotify = true;
            break;

        case DeviceLifecycleRequest::start:
            // An OS interruption stop has higher priority than startup.
            if (mPendingDeviceRequest ==
                    DeviceLifecycleRequest::interruptionStop ||
                mImmediateDeviceRequestInFlight ==
                    DeviceLifecycleRequest::interruptionStop)
            {
                // The interruption stop retains priority, but the recovery
                // start must run after it completes if the interruption has
                // ended.
                mIdleStopRequestedAfterImmediateOperation = false;
                mStartRequestedAfterInterruptionStop = true;
                return true;
            }

            // Playback startup supersedes all older idle work.
            mStartRequestedAfterInterruptionStop = false;
            mIdleStopRequestedAfterImmediateOperation = false;
            mPendingDeviceRequest = DeviceLifecycleRequest::start;
            ++mDeviceRequestGeneration;
            shouldNotify = true;
            break;

        case DeviceLifecycleRequest::interruptionStop:
            // Highest-priority operation.
            // A new interruption supersedes any recovery start from an older
            // interruption cycle.
            mStartRequestedAfterInterruptionStop = false;
            mIdleStopRequestedAfterImmediateOperation = false;
            mPendingDeviceRequest =
                DeviceLifecycleRequest::interruptionStop;
            ++mDeviceRequestGeneration;
            shouldNotify = true;
            break;

        case DeviceLifecycleRequest::none:
            return false;
        }
    }

    if (shouldNotify)
        mPauseCv.notify_one();

    return true;
#endif
}

void Player::startPauseEngineScheduler()
{
#ifndef __EMSCRIPTEN__
    std::lock_guard<std::mutex> lock(mPauseMutex);
    if (mPauseThreadRunning)
        return;
    mStopPauseThread = false;
    mPendingDeviceRequest = DeviceLifecycleRequest::none;
    mImmediateDeviceRequestInFlight = DeviceLifecycleRequest::none;
    mIdleStopRequestedAfterImmediateOperation = false;
    mStartRequestedAfterInterruptionStop = false;
    ++mDeviceRequestGeneration;
    mPauseThread = std::thread(&Player::pauseEngineScheduler, this);
    mPauseThreadRunning = true;
#endif
}

void Player::stopPauseEngineScheduler()
{
#ifndef __EMSCRIPTEN__
    {
        std::lock_guard<std::mutex> lock(mPauseMutex);
        if (!mPauseThreadRunning && !mPauseThread.joinable())
            return;
        mStopPauseThread = true;
        mPendingDeviceRequest = DeviceLifecycleRequest::none;
        mIdleStopRequestedAfterImmediateOperation = false;
        mStartRequestedAfterInterruptionStop = false;
        ++mDeviceRequestGeneration;
    }
    mPauseCv.notify_all();
    if (mPauseThread.joinable())
    {
        mPauseThread.join();
    }
    {
        std::lock_guard<std::mutex> lock(mPauseMutex);
        mPauseThreadRunning = false;
        mImmediateDeviceRequestInFlight = DeviceLifecycleRequest::none;
    }
#endif
}

void Player::pauseEngineScheduler()
{
    while (true)
    {
        std::unique_lock<std::mutex> lock(mPauseMutex);
        mPauseCv.wait(lock, [this] {
            return mPendingDeviceRequest != DeviceLifecycleRequest::none ||
                   mStopPauseThread;
        });
        if (mStopPauseThread)
            break;

        const DeviceLifecycleRequest request = mPendingDeviceRequest;
        const uint64_t requestGeneration = mDeviceRequestGeneration;
        mPendingDeviceRequest = DeviceLifecycleRequest::none;

        // Starts and interruption stops are performed immediately. Mark the
        // operation in flight before releasing mPauseMutex so idle requests
        // cannot replace or invalidate it while the backend call is running.
        if (request == DeviceLifecycleRequest::start ||
            request == DeviceLifecycleRequest::interruptionStop)
        {
            mImmediateDeviceRequestInFlight = request;
            lock.unlock();

            std::lock_guard<std::mutex> operationLock(
                mDeviceLifecycleOperationMutex);

            if (isDeviceRequestCurrent(requestGeneration))
            {
                if (request == DeviceLifecycleRequest::start)
                {
                    // performAudioDeviceStart() has already rebuilt the device
                    // and retried by the time it reports an error, so this is
                    // the end of the automatic recovery path. Nothing above can
                    // return it to the caller -- play()/setPause() completed
                    // long ago -- so publish it as an event instead.
                    if (performAudioDeviceStart() != noError)
                        reportAutomaticDeviceStartFailure();
                }
                else
                {
                    performAudioDeviceStop(true);
                }
            }

            bool shouldNotify = false;

            {
                std::lock_guard<std::mutex> pauseLock(mPauseMutex);

                mImmediateDeviceRequestInFlight =
                    DeviceLifecycleRequest::none;

                if (mStopPauseThread)
                {
                    mStartRequestedAfterInterruptionStop = false;
                    mIdleStopRequestedAfterImmediateOperation = false;
                }
                else
                {
                    const bool interruptionStopPending =
                        mPendingDeviceRequest ==
                        DeviceLifecycleRequest::interruptionStop;

                    if (request == DeviceLifecycleRequest::interruptionStop &&
                        mStartRequestedAfterInterruptionStop &&
                        !mInterruptionActive.load(std::memory_order_acquire) &&
                        !interruptionStopPending)
                    {
                        // The interruption has ended. Run the recovery start
                        // now that the higher-priority stop has completed.
                        mStartRequestedAfterInterruptionStop = false;
                        mPendingDeviceRequest =
                            DeviceLifecycleRequest::start;
                        ++mDeviceRequestGeneration;
                        shouldNotify = true;
                    }
                    else if (mIdleStopRequestedAfterImmediateOperation)
                    {
                        const bool anotherImmediatePending =
                            mPendingDeviceRequest ==
                                DeviceLifecycleRequest::start ||
                            mPendingDeviceRequest ==
                                DeviceLifecycleRequest::interruptionStop;

                        if (!anotherImmediatePending)
                        {
                            mIdleStopRequestedAfterImmediateOperation = false;

                            if (mPendingDeviceRequest !=
                                DeviceLifecycleRequest::idleStop)
                            {
                                mPendingDeviceRequest =
                                    DeviceLifecycleRequest::idleStop;
                                ++mDeviceRequestGeneration;
                            }

                            shouldNotify = true;
                        }
                        // Otherwise leave the deferred flag set. It must run
                        // after the newer immediate operation completes.
                    }
                }
            }

            if (shouldNotify)
                mPauseCv.notify_one();

            continue;
        }

        // An idle-stop request waits for the configured timeout. Any newer
        // request advances the generation and invalidates this deadline. A
        // newer idle-stop restarts the delay; a newer start cancels it.
        const int64_t timeoutMs = mIdleTimeoutMs.load();
        if (timeoutMs < 0)
            continue;
        if (timeoutMs > 0)
        {
            // std::condition_variable may convert its duration to a
            // higher-resolution clock representation. Bound each individual
            // wait so a valid 64-bit millisecond timeout cannot overflow that
            // conversion on platforms whose clock uses 64-bit nanoseconds.
            int64_t remainingMs = timeoutMs;
            while (remainingMs > 0)
            {
                const int64_t waitMs =
                    std::min(remainingMs, kMaxIdleWaitChunkMs);
                const bool interrupted = mPauseCv.wait_for(
                    lock,
                    std::chrono::milliseconds(waitMs),
                    [this, requestGeneration] {
                        return mDeviceRequestGeneration != requestGeneration ||
                               mStopPauseThread;
                    });
                if (interrupted)
                    break;
                remainingMs -= waitMs;
            }
        }

        if (mStopPauseThread)
            break;

        // The request is stale. The replacement intent remains pending and is
        // processed on the next iteration.
        if (mDeviceRequestGeneration != requestGeneration)
            continue;

        lock.unlock();
        std::lock_guard<std::mutex> operationLock(
            mDeviceLifecycleOperationMutex);
        if (isDeviceRequestCurrent(requestGeneration) &&
            mInited.load(std::memory_order_acquire) &&
            mLifecycleRequestsAccepted.load(std::memory_order_acquire) &&
            soloud.getActiveVoiceCount() == 0 &&
            mIdleTimeoutMs.load() >= 0)
        {
            performAudioDeviceStop(false);
        }
    }
}

bool Player::getPause(unsigned int handle)
{
    return soloud.getPause(handle);
}

bool Player::getPauseLocked(unsigned int handle)
{
    return soloud.getPauseLocked(handle);
}

// The slowest relative play speed, forwards and, with its sign, backwards:
// setRelativePlaySpeed(), the speed fades and oscillations, and every play for
// its scale raise a slower one to it (playSpeed(), playScale()).
static constexpr float kMinPlaySpeed = SoLoud::AudioSourceInstance::MIN_PLAY_SPEED;

// A relative play speed raised to kMinPlaySpeed, in the direction of its
// sign, when it is slower. 0 has no direction and stays: the engine makes it
// the slowest speed in the one the voice has. A fade raises its end and an
// oscillation both its ends: a fade goes from the voice's speed to its end,
// and an oscillation moves between its ends, so neither goes slower than
// kMinPlaySpeed (through 0, to the other direction, the engine sees to it).
static float playSpeed(float speed)
{
    if (speed == 0)
        return speed;
    return speed < 0 ? std::min(speed, -kMinPlaySpeed)
                     : std::max(speed, kMinPlaySpeed);
}

// playSpeed() for the scale of a play, which raises it before it repeats the
// sound with it (repeatEvery) or gives it to the engine. A voice that has not
// started has no direction: 0 is forwards.
static float playScale(float scale)
{
    return scale == 0 ? kMinPlaySpeed : playSpeed(scale);
}

PlayerErrors Player::setRelativePlaySpeed(unsigned int handle, float speed)
{
    const PlayerErrors error =
        fromSoLoudError(soloud.setRelativePlaySpeed(handle, playSpeed(speed)));
    resumeReversed(handle);
    return error;
}

PlayerErrors Player::setReverse(unsigned int handle, bool reverse)
{
    const PlayerErrors error = fromSoLoudError(soloud.setReverse(handle, reverse));
    resumeReversed(handle);
    return error;
}

PlayerErrors Player::scratchBegin(unsigned int handle, double &position)
{
    const SoLoud::result result = soloud.scratchBegin(handle, &position);
    // The handle has become invalid meanwhile: the sound has ended.
    if (result == SoLoud::INVALID_PARAMETER)
        return soundHandleNotFound;
    resumeReversed(handle);
    return fromSoLoudError(result);
}

PlayerErrors Player::scratchTo(unsigned int handle, double position, double timeStamp)
{
    return fromSoLoudError(soloud.scratchTo(handle, position, timeStamp));
}

PlayerErrors Player::scratchEnd(unsigned int handle, double inertia)
{
    return fromSoLoudError(soloud.scratchEnd(handle, inertia));
}

unsigned int Player::voicesOf(SoLoud::handle handle,
                              SoLoud::handle (&voices)[VOICE_COUNT])
{
    if (!soloud.isVoiceGroup(handle))
    {
        voices[0] = handle;
        return 1;
    }
    unsigned int count = 0;
    soloud.lockAudioMutex_internal();
    const auto *group = soloud.voiceGroupHandleToArray_internal(handle);
    while (group && count < VOICE_COUNT && group[count])
    {
        voices[count] = group[count];
        ++count;
    }
    soloud.unlockAudioMutex_internal();
    return count;
}

void Player::resumeReversed(SoLoud::handle handle)
{
    SoLoud::handle voices[VOICE_COUNT];
    const unsigned int count = voicesOf(handle, voices);
    for (unsigned int i = 0; i < count; ++i)
    {
        if (!soloud.getReverse(voices[i]) && !soloud.isScratched(voices[i]))
            continue;
        const SoundUse sound = useSoundByHandle(voices[i]);
        if (sound == nullptr || sound->soundType != SoundType::TYPE_BUFFER_STREAM)
            continue;
        auto *stream = static_cast<SoLoud::BufferStream *>(sound->sound.get());
        // With all its data here no voice waits for any.
        if (!stream->dataIsEnded)
            stream->checkBuffering(0);
    }
}

float Player::getRelativePlaySpeed(unsigned int handle)
{
    return soloud.getRelativePlaySpeed(handle);
}

// The modes pass to the engine as they are.
static_assert((int)PRESERVE_PITCH_SPEECH == (int)SoLoud::TimeStretch::SPEECH &&
                  (int)PRESERVE_PITCH_MUSIC == (int)SoLoud::TimeStretch::MUSIC,
              "PreservePitchMode and SoLoud::TimeStretch::Mode differ");

PlayerErrors Player::setPreservePitch(unsigned int handle, bool preserve, int mode)
{
    if (!isValidHandle(handle))
        return soundHandleNotFound;
    if (mode != PRESERVE_PITCH_SPEECH && mode != PRESERVE_PITCH_MUSIC)
        return invalidParameter;
    const SoLoud::result result = soloud.setPreservePitch(handle, preserve, (unsigned int)mode);
    // The handle has become invalid meanwhile: the sound has ended.
    if (result == SoLoud::INVALID_PARAMETER)
        return soundHandleNotFound;
    return fromSoLoudError(result);
}

bool Player::getPreservePitch(unsigned int handle)
{
    return soloud.getPreservePitch(handle);
}

// Whether a preservePitch argument of the plays is valid: PRESERVE_PITCH_OFF
// or a PreservePitchMode.
static bool validPreservePitch(int preservePitch)
{
    return preservePitch == PRESERVE_PITCH_OFF ||
           preservePitch == PRESERVE_PITCH_SPEECH ||
           preservePitch == PRESERVE_PITCH_MUSIC;
}

// The error of a play that made no voice: [outOfMemory] when its request for
// a voice born with its pitch kept could not be met (asked is the request,
// or null), [failedToStartPlayback] otherwise (no free voice, a bus that is
// not playing).
static PlayerErrors failedPlay(const SoLoud::PreservePitchRequest *asked)
{
    if (asked != nullptr && asked->mResult == SoLoud::OUT_OF_MEMORY)
        return PlayerErrors::outOfMemory;
    if (asked != nullptr && asked->mResult == SoLoud::INVALID_PARAMETER)
        return PlayerErrors::invalidParameter;
    return failedToStartPlayback;
}

float Player::getApproximateVolume(unsigned int channel)
{
    // SoLoud's own visualization, which this used to read, is never enabled:
    // the Analyzer replaced it.
    return Analyzer::instance().getChannelPeak(static_cast<int>(channel));
}

unsigned int Player::getActiveVoiceCount_internal()
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    // Asked by handle, after the lists are read: on the web
    // isValidVoiceHandle() takes the audio mutex, and releasing it can
    // dispatch a voice's end on this thread, whose removeHandle() erases
    // from a list (sounds_mutex is recursive).
    std::vector<SoLoud::handle> handles;
    for (auto &s : sounds)
        for (const auto &voice : s->handle)
            handles.push_back(voice.handle);
    // The engine releases the voice before dispatching its end. Until
    // removeHandle runs, that handle must not consume a playback slot.
    return static_cast<unsigned int>(
        std::count_if(handles.begin(), handles.end(),
                      [&](SoLoud::handle h)
                      { return soloud.isValidVoiceHandle(h); }));
}

/// A sound streamed from disk (LoadMode.disk) keeps only its file's path, and
/// each voice opens the file again. If the file has been deleted or moved since
/// the sound was loaded, report that instead of starting a voice that has
/// nothing to play: it would end as soon as it is mixed or, looping, stay
/// silent until stopped. A file that goes between this check and the voice
/// opening it only gives a voice that ends (see WavStreamInstance::hasEnded()).
static PlayerErrors checkStreamedFile(const ActiveSound &sound)
{
    if (sound.soundType != TYPE_WAVSTREAM)
        return PlayerErrors::noError;
    const char *path =
        static_cast<const SoLoud::WavStream *>(sound.sound.get())->mFilename;
    // Streamed from memory.
    if (path == nullptr)
        return PlayerErrors::noError;
    SoLoud::DiskFile file;
    return file.open(path) == SoLoud::SO_NO_ERROR ? PlayerErrors::noError
                                                  : PlayerErrors::fileNotFound;
}

size_t Player::voiceCount(ActiveSound &sound)
{
    // An ended voice waiting for removeHandle no longer consumes the
    // released stream. Only a live reader prevents a new play.
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    // By handle, as in getActiveVoiceCount_internal().
    std::vector<SoLoud::handle> handles;
    handles.reserve(sound.handle.size());
    for (const auto &voice : sound.handle)
        handles.push_back(voice.handle);
    return std::count_if(handles.begin(), handles.end(),
                         [&](SoLoud::handle h)
                         { return soloud.isValidVoiceHandle(h); });
}

bool Player::makeRoomForVoice(ActiveSound &sound)
{
    if (getActiveVoiceCount_internal() < getMaxActiveVoiceCount())
        return true;
    // Make room by stopping the oldest voice of this sound, as long as it is
    // not protected: a protected voice must survive the limit.
    std::vector<SoLoud::handle> handles;
    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        for (const auto &h : sound.handle)
            handles.push_back(h.handle);
    }
    // Asked without sounds_mutex: these take the audio mutex.
    for (const SoLoud::handle h : handles)
    {
        if (soloud.isValidVoiceHandle(h) && !soloud.getProtectVoice(h))
        {
            stop(h);
            return true;
        }
    }
    return false;
}

bool Player::registerVoice(ActiveSound &sound, SoLoud::handle handle)
{
    SOLOUD_TEST_BARRIER(voiceBeforeRegistration);
    try
    {
        std::unique_lock<std::recursive_mutex> lock(sounds_mutex);
        if (sound.disposed)
        {
            // Disposed since the caller looked it up: the disposal stopped
            // the voices it could see and is waiting for the caller's pin
            // to destroy the sound. This voice must not outlive it.
            lock.unlock();
            soloud.stop(handle);
            return false;
        }
        // A clocked or scheduled voice can finish before registration.
        // Check under the same lock as removeHandle: either the voice is
        // already gone, or its callback will see the entry we add here.
        if (!soloud.isValidVoiceHandle(handle))
            return true;
        sound.handle.push_back({handle, MAX_DOUBLE});
        mSoundByHandle[handle] = &sound;
        // A filter of the sound faded out or back in since the voice was
        // created missed it, not in the list until now.
        if (sound.filters)
            sound.filters->fadeNewVoice(handle);
    }
    catch (...)
    {
        // Out of memory: the voice must not keep playing untracked.
        {
            std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
            for (size_t i = 0; i < sound.handle.size(); ++i)
            {
                if (sound.handle[i].handle == handle)
                {
                    sound.handle.erase(sound.handle.begin() + i);
                    break;
                }
            }
        }
        soloud.stop(handle);
        throw;
    }
    return true;
}

PlayerErrors Player::play(
    unsigned int soundHash,
    unsigned int &handle,
    unsigned int busId,
    float volume,
    float pan,
    bool paused,
    bool looping,
    double loopingStartAt,
    double loopingEndAt,
    long long loopingStartOffsetAt,
    long long loopingEndOffsetAt,
    float scale,
    double fadeIn,
    int preservePitch,
    bool *preservesPitch)
{
    handle = 0;
    if (preservesPitch != nullptr)
        *preservesPitch = false;
    if (!validPreservePitch(preservePitch))
        return PlayerErrors::invalidParameter;
    scale = playScale(scale);

    // With the render-ahead ring, a voice that starts now goes through
    // playScheduled() at time 0, which clamps to the playhead: it inserts,
    // configures and starts the voice in one audio-mutex hold and re-mixes
    // the rendered-but-unplayed window, so the sound is heard about one
    // device period later instead of at the next mix quantum. The path below
    // creates the voice paused and unpauses it, and unpausing is never
    // placed retroactively.
    if (!paused && soloud.isRenderAheadEnabled())
        return playScheduled(soundHash, handle, 0.0, 0.0, busId, volume, pan,
                             scale, looping, loopingStartAt, loopingEndAt,
                             loopingStartOffsetAt, loopingEndOffsetAt, 0.0,
                             fadeIn, preservePitch, preservesPitch);

    // Pinned: a disposal on another thread waits for this play to be done
    // with the sound (see registerVoice()).
    const SoundUse sound = useSoundByHash(soundHash);

    if (sound == nullptr)
        return soundHashNotFound;

    BusData *targetBus = nullptr;
    if (busId != 0) {
        auto it = busMap.find(busId);
        if (it == busMap.end())
            return PlayerErrors::busIdNotFound;
        targetBus = &it->second;
    }

    // A BufferStream using `release` buffer type can only have one instance.
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED &&
        voiceCount(*sound) > 0)
    {
        return bufferStreamCanBePlayedOnlyOnce;
    }

    const PlayerErrors fileError = checkStreamedFile(*sound);
    if (fileError != PlayerErrors::noError)
        return fileError;

    // Refused here, before a voice of this sound is given up to make room for
    // one that would not start.
    const PlayerErrors reverseError =
        checkReverse(*sound, scale, 0.0, preservePitch);
    if (reverseError != PlayerErrors::noError)
        return reverseError;

    // Check if playing this sound will exceed the maximum number of voice counts. If true, then
    // check if [soudHash] has other instances playing. If true remove the first and play the new one.
    // If no other instances are playing, this sound cannot be played and return an error.
    // Issue https://github.com/alnitak/flutter_soloud/issues/204
    if (!makeRoomForVoice(*sound))
        return PlayerErrors::maxActiveVoiceCountReached;

    // A voice born with its pitch kept (see SoLoud::PreservePitchRequest).
    SoLoud::PreservePitchRequest request = {
        preservePitch == PRESERVE_PITCH_OFF ? 0u : (unsigned int)preservePitch,
        SoLoud::SO_NO_ERROR};
    SoLoud::PreservePitchRequest *asked =
        preservePitch == PRESERVE_PITCH_OFF ? nullptr : &request;

    // Create paused so the voice cannot render before its handle and initial
    // state have been registered, and so a voice requested `paused` (or a
    // looping voice whose loop region is not set up yet) never produces audio.
    // The requested pause state is applied only after creation succeeds; the
    // output device is started off the UI thread by `resumeEngine()` below.
    SoLoud::handle newHandle = 0;
    if (busId == 0)
    {
        newHandle = soloud.play(*sound->sound.get(), volume, pan, true, 0, asked);
    }
    else
    {
        newHandle = targetBus->bus.play(*sound->sound.get(), volume, pan, true, asked);
    }

    // `Soloud::play()` returns the invalid-handle sentinel 0 when it could not
    // allocate a voice. Testing the value with `isValidVoiceHandle()` would not
    // be safe: handles are `(voice + 1) | (playIndex << 12)`, so a failure code
    // can collide with the real handle of an existing voice.
    if (newHandle == 0)
        return failedPlay(asked);

    if (!registerVoice(*sound, newHandle))
        return soundHashNotFound;

    if (scale != 1.0f)
    {
        soloud.setRelativePlaySpeed(newHandle, fabsf(scale));
    }

    if (looping)
    {
        if (loopingStartOffsetAt >= 0 || loopingEndOffsetAt >= 0)
        {
            soloud.lockAudioMutex_internal();
            int ch = soloud.getVoiceFromHandle_internal(newHandle);
            if (ch >= 0)
            {
                if (loopingStartOffsetAt >= 0)
                    soloud.mVoice[ch]->mLoopStartFrame = loopingStartOffsetAt;
                if (loopingEndOffsetAt >= 0)
                    soloud.mVoice[ch]->mLoopEndFrame = loopingEndOffsetAt;
                // Not journaled: keep rollbacks from undoing it.
                soloud.voiceStateChanged_internal(ch);
            }
            soloud.unlockAudioMutex_internal();
        }
        else
        {
            setLoopPoint(newHandle, loopingStartAt);
            setLoopEndPoint(newHandle, loopingEndAt);
        }
        setLooping(newHandle, true);
    }

    // With its loop set: it starts from the end of the sound, or of the loop
    // region.
    if (scale < 0)
    {
        const PlayerErrors error = fromSoLoudError(soloud.startReversed(newHandle));
        if (error != PlayerErrors::noError)
        {
            soloud.stop(newHandle);
            return error;
        }
    }

    // The voice is still paused: it starts from silence and fades in when
    // it is mixed, now or when a voice asked to start paused is resumed (see
    // SoLoud::Soloud::fadeIn). The fade is not its volume.
    if (fadeIn > 0)
        soloud.fadeIn(newHandle, fadeIn);

    if (!paused)
    {
        soloud.setPause(newHandle, false);
        // Check if this buffer has enough data to be played. Buffer streams may
        // pause themselves again if they do not yet have enough data; in that
        // case no active voice requires device startup.
        if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
            static_cast<SoLoud::BufferStream *>(sound->sound.get())
                ->checkBuffering(0);
    }

    handle = newHandle;
    if (preservesPitch != nullptr)
        *preservesPitch = asked != nullptr && request.mResult == SoLoud::SO_NO_ERROR;

    if (soloud.isValidVoiceHandle(newHandle) &&
        !soloud.getPause(newHandle))
        resumeEngine();

    return PlayerErrors::noError;
}

PlayerErrors Player::checkReverse(ActiveSound &sound, float scale,
                                  double repeatEvery, int preservePitch)
{
    if (!(scale < 0))
        return PlayerErrors::noError;
    if (repeatEvery != 0.0 || preservePitch != PRESERVE_PITCH_OFF)
        return PlayerErrors::notImplemented;
    return fromSoLoudError(sound.sound->checkReverse());
}

PlayerErrors Player::checkRepeat(ActiveSound &sound, double repeatEvery,
                                 float scale)
{
    if (!(repeatEvery > 0))
        return PlayerErrors::invalidParameter;
    switch (sound.sound->checkRepeat(repeatEvery, scale))
    {
    case SoLoud::SO_NO_ERROR:
        return PlayerErrors::noError;
    case SoLoud::NOT_IMPLEMENTED:
        return PlayerErrors::notImplemented;
    default:
        return PlayerErrors::invalidParameter;
    }
}

PlayerErrors Player::playClocked(
    unsigned int soundHash,
    unsigned int &handle,
    double soundTime,
    unsigned int busId,
    float volume,
    float pan,
    float scale,
    bool looping,
    double loopingStartAt,
    double loopingEndAt,
    long long loopingStartOffsetAt,
    long long loopingEndOffsetAt,
    double repeatEvery,
    int preservePitch,
    bool *preservesPitch)
{
    handle = 0;
    if (preservesPitch != nullptr)
        *preservesPitch = false;
    if (!validPreservePitch(preservePitch))
        return PlayerErrors::invalidParameter;
    scale = playScale(scale);

    // Pinned: a disposal on another thread waits for this play to be done
    // with the sound (see registerVoice()).
    const SoundUse sound = useSoundByHash(soundHash);

    if (sound == nullptr)
        return soundHashNotFound;

    // A BufferStream using `release` buffer type can only have one instance.
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED &&
        voiceCount(*sound) > 0)
    {
        return bufferStreamCanBePlayedOnlyOnce;
    }

    const PlayerErrors fileError = checkStreamedFile(*sound);
    if (fileError != PlayerErrors::noError)
        return fileError;

    // Refused here, before a voice of this sound is given up to make room for
    // one that would not start.
    const PlayerErrors reverseError =
        checkReverse(*sound, scale, repeatEvery, preservePitch);
    if (reverseError != PlayerErrors::noError)
        return reverseError;
    if (repeatEvery != 0.0)
    {
        const PlayerErrors repeatError = checkRepeat(*sound, repeatEvery, scale);
        if (repeatError != PlayerErrors::noError)
            return repeatError;
    }

    // Check if playing this sound will exceed the maximum number of voice counts. If true, then
    // check if [soudHash] has other instances playing. If true remove the first and play the new one.
    // If no other instances are playing, this sound cannot be played and return an error.
    // Issue https://github.com/alnitak/flutter_soloud/issues/204
    if (!makeRoomForVoice(*sound))
        return PlayerErrors::maxActiveVoiceCountReached;

    // A voice born with its pitch kept (see SoLoud::PreservePitchRequest).
    SoLoud::PreservePitchRequest request = {
        preservePitch == PRESERVE_PITCH_OFF ? 0u : (unsigned int)preservePitch,
        SoLoud::SO_NO_ERROR};
    SoLoud::PreservePitchRequest *asked =
        preservePitch == PRESERVE_PITCH_OFF ? nullptr : &request;
    SoLoud::handle newHandle = 0;
    if (busId == 0)
    {
        newHandle = soloud.playClocked(
            soundTime, *sound->sound.get(), volume, pan, 0, scale, looping,
            loopingStartAt, loopingEndAt, loopingStartOffsetAt, loopingEndOffsetAt, repeatEvery, asked);
    }
    else
    {
        auto it = busMap.find(busId);
        if (it != busMap.end())
            newHandle = it->second.bus.playClocked(
                soundTime, *sound->sound.get(), volume, pan, scale, looping,
                loopingStartAt, loopingEndAt, loopingStartOffsetAt, loopingEndOffsetAt, repeatEvery, asked);
        else
            return PlayerErrors::busIdNotFound;
    }

    // 0 is the invalid-handle sentinel: no voice could be allocated.
    if (newHandle == 0)
        return failedPlay(asked);

    if (!registerVoice(*sound, newHandle))
        return soundHashNotFound;
    // Check if this buffer has enough data to be played
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
    {
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->checkBuffering(0);
    }
    handle = newHandle;
    if (preservesPitch != nullptr)
        *preservesPitch = asked != nullptr && request.mResult == SoLoud::SO_NO_ERROR;

    // Queue the device start rather than performing it inline. The scheduled
    // delay is expressed in *samples* against mStreamTime, which only advances
    // while the device is mixing, so a voice created against a stopped clock
    // keeps its exact sample offset and simply starts counting down once the
    // device runs. Blocking here to start the device first would only shift
    // every schedule by the device-start latency -- and put ma_device_start()
    // back on the calling isolate, which is the #481 stall.
    resumeEngine();

    return PlayerErrors::noError;
}

void Player::setDelaySamples(unsigned int handle, unsigned int samples)
{
    soloud.setDelaySamples(handle, samples);
}

double Player::getStreamTime(unsigned int handle)
{
    return soloud.getStreamTime(handle);
}

void Player::resetStreamTime()
{
    soloud.resetClockedAnchor();
}

double Player::getEngineTime()
{
    return soloud.getEngineTime();
}

double Player::getPlayheadTime()
{
    return soloud.getPlayheadTime();
}

double Player::getOutputLatency()
{
    return soloud.getOutputLatency();
}

double Player::getHardwareOutputLatency()
{
    return soloud.getHardwareOutputLatency();
}

bool Player::isRenderAheadEnabled()
{
    return soloud.isRenderAheadEnabled();
}

PlayerErrors Player::playScheduled(
    unsigned int soundHash,
    unsigned int &handle,
    double atTime,
    double duration,
    unsigned int busId,
    float volume,
    float pan,
    float scale,
    bool looping,
    double loopingStartAt,
    double loopingEndAt,
    long long loopingStartOffsetAt,
    long long loopingEndOffsetAt,
    double repeatEvery,
    double fadeIn,
    int preservePitch,
    bool *preservesPitch)
{
    handle = 0;
    if (preservesPitch != nullptr)
        *preservesPitch = false;
    if (!validPreservePitch(preservePitch))
        return PlayerErrors::invalidParameter;
    scale = playScale(scale);

    // Pinned: a disposal on another thread waits for this play to be done
    // with the sound (see registerVoice()).
    const SoundUse sound = useSoundByHash(soundHash);

    if (sound == nullptr)
        return soundHashNotFound;

    // A BufferStream using `release` buffer type can only have one instance.
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED &&
        voiceCount(*sound) > 0)
    {
        return bufferStreamCanBePlayedOnlyOnce;
    }

    const PlayerErrors fileError = checkStreamedFile(*sound);
    if (fileError != PlayerErrors::noError)
        return fileError;

    // Refused here, before a voice of this sound is given up to make room for
    // one that would not start.
    const PlayerErrors reverseError =
        checkReverse(*sound, scale, repeatEvery, preservePitch);
    if (reverseError != PlayerErrors::noError)
        return reverseError;
    if (repeatEvery != 0.0)
    {
        const PlayerErrors repeatError = checkRepeat(*sound, repeatEvery, scale);
        if (repeatError != PlayerErrors::noError)
            return repeatError;
    }

    // Check if playing this sound will exceed the maximum number of voice counts. If true, then
    // check if [soudHash] has other instances playing. If true remove the first and play the new one.
    // If no other instances are playing, this sound cannot be played and return an error.
    // Issue https://github.com/alnitak/flutter_soloud/issues/204
    if (!makeRoomForVoice(*sound))
        return PlayerErrors::maxActiveVoiceCountReached;

    // A voice born with its pitch kept (see SoLoud::PreservePitchRequest).
    SoLoud::PreservePitchRequest request = {
        preservePitch == PRESERVE_PITCH_OFF ? 0u : (unsigned int)preservePitch,
        SoLoud::SO_NO_ERROR};
    SoLoud::PreservePitchRequest *asked =
        preservePitch == PRESERVE_PITCH_OFF ? nullptr : &request;
    SoLoud::handle newHandle = 0;
    if (busId == 0)
    {
        newHandle = soloud.playScheduled(
            atTime, *sound->sound.get(), volume, pan, 0, scale, looping,
            loopingStartAt, loopingEndAt, loopingStartOffsetAt, loopingEndOffsetAt, repeatEvery,
                fadeIn, asked);
    }
    else
    {
        auto it = busMap.find(busId);
        if (it != busMap.end())
            newHandle = it->second.bus.playScheduled(
                atTime, *sound->sound.get(), volume, pan, scale, looping,
                loopingStartAt, loopingEndAt, loopingStartOffsetAt, loopingEndOffsetAt, repeatEvery,
                fadeIn, asked);
        else
            return PlayerErrors::busIdNotFound;
    }

    // 0 is the invalid-handle sentinel: no voice could be allocated.
    if (newHandle == 0)
        return failedPlay(asked);

    if (soloud.isValidVoiceHandle(newHandle))
    {
        if (!registerVoice(*sound, newHandle))
            return soundHashNotFound;
        if (duration > 0.0)
        {
            soloud.scheduleStopAt(newHandle, atTime + duration);
        }
    }
    // Check if this buffer has enough data to be played
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
    {
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->checkBuffering(0);
    }
    handle = newHandle;
    if (preservesPitch != nullptr)
        *preservesPitch = asked != nullptr && request.mResult == SoLoud::SO_NO_ERROR;

    // Queue the device start rather than performing it inline. The scheduled
    // delay is expressed in *samples* against mStreamTime, which only advances
    // while the device is mixing, so a voice created against a stopped clock
    // keeps its exact sample offset and simply starts counting down once the
    // device runs. Blocking here to start the device first would only shift
    // every schedule by the device-start latency -- and put ma_device_start()
    // back on the calling isolate, which is the #481 stall.
    resumeEngine();

    return PlayerErrors::noError;
}

void Player::stopRepeating(unsigned int handle)
{
    soloud.stopRepeating(handle);
}

void Player::stopScheduled(unsigned int handle, double atTime, double fadeTime)
{
    soloud.scheduleStopAt(handle, atTime, fadeTime);
}

void Player::fadeScheduled(unsigned int handle, double atTime, float to,
                           double fadeTime, bool thenStop)
{
    soloud.scheduleFadeAt(handle, atTime, to, fadeTime, thenStop);
}

PlayerErrors Player::stop(unsigned int handle, double fadeTime)
{
    if (!mInited.load(std::memory_order_acquire) ||
        !mLifecycleRequestsAccepted.load(std::memory_order_acquire))
    {
        return PlayerErrors::backendNotInited;
    }

    if (!isValidHandle(handle))
    {
        // The voice is already gone. Report it, but still re-evaluate whether
        // the device should idle: the previous `void` version ran this on
        // every call, and skipping it here would quietly change the
        // idle-device behaviour when a voice ends between Dart's validity
        // check and this call.
        evaluateAudioDeviceIdle();
        return soundHandleNotFound;
    }

    // A fade is the work of the mixer: while the audio device is not running
    // the volume does not move, and the stop at the end of the fade would
    // wait for the device. Nothing is heard then, so the voice can be cut.
    if (fadeTime > 0 && getAudioDeviceState() == audioDeviceStarted)
        soloud.stopWithFade(handle, fadeTime);
    else
        soloud.stop(handle);
    // After stopping, check if there are any remaining active voices. If no
    // voices are active, let the idle policy stop the audio device so the OS
    // can properly manage the audio session. A voice that is fading out is
    // still active: the check runs again when it ends.
    evaluateAudioDeviceIdle();

    return noError;
}

void Player::stopAll(double fadeTime)
{
    if (!mInited)
        return;

    // A fade is the work of the mixer (see stop()). The voices that fade
    // are still active: the idle policy runs again when they end.
    if (fadeTime > 0 && getAudioDeviceState() == audioDeviceStarted)
    {
        soloud.stopAllWithFade(fadeTime);
        evaluateAudioDeviceIdle();
        return;
    }

    // Stop every active voice. SoLoud dispatches the voice-ended callback
    // for each stopped voice (see Soloud::stopVoice_internal), which removes
    // the handle from the internal sounds list and notifies Dart. The loaded
    // sounds are left untouched.
    soloud.stopAll();

    // No voices remain active: pause the audio device to allow the OS
    // to properly manage the audio session.
    pauseEngine();
}

void Player::stopAudioSource(unsigned int soundHash, double fadeTime)
{
    if (!mInited)
        return;

    // A fade is the work of the mixer (see stop()). The voices that fade
    // are still active: the idle policy runs again when they end.
    if (fadeTime > 0 && getAudioDeviceState() == audioDeviceStarted)
    {
        {
            std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
            ActiveSound *sound = findByHashUnlocked(soundHash);
            if (sound == nullptr || sound->sound == nullptr)
                return;
            soloud.stopAudioSourceWithFade(*sound->sound, fadeTime);
        }
        evaluateAudioDeviceIdle();
        return;
    }

    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        ActiveSound *sound = findByHashUnlocked(soundHash);
        if (sound == nullptr || sound->sound == nullptr)
            return;

        // Stop every voice playing this source. SoLoud dispatches the
        // voice-ended callback for each stopped voice (see
        // Soloud::stopVoice_internal), which removes the handle from the
        // internal sounds list and notifies Dart. The sound itself stays
        // loaded.
        soloud.stopAudioSource(*sound->sound);
    }

    // If no voices remain active, pause the audio device to allow the OS
    // to properly manage the audio session.
    pauseEngine();
}

void Player::removeHandle(unsigned int handle)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    if (sounds.empty())
    {
        return;
    }

    auto hit = mSoundByHandle.find(handle);
    if (hit != mSoundByHandle.end())
    {
        ActiveSound *sound = hit->second;
        mSoundByHandle.erase(hit);
        if (sound != nullptr)
        {
            for (size_t n = 0; n < sound->handle.size(); ++n)
            {
                if (sound->handle[n].handle == handle)
                {
                    sound->handle.erase(sound->handle.begin() + n);
                    return;
                }
            }
        }
        return;
    }

    bool found = false;
    size_t i = 0;
    while (i < sounds.size() && !found)
    {
        auto const &sound = sounds[i];
        if (sound)
        { // Check if unique_ptr is valid
            size_t n = 0;
            while (n < sound->handle.size() && !found)
            {
                if (sound->handle[n].handle == handle)
                {
                    sound->handle.erase(sound->handle.begin() + n);
                    found = true;
                }
                ++n;
            }
        }
        ++i;
    }
}

void Player::waitForPinnedCalls(ActiveSound *sound)
{
    if (sound == nullptr)
        return;
#ifndef __EMSCRIPTEN__
    // Without sounds_mutex: a pinned delivery takes it for its buffering
    // check, and a pinned play to register its voice. On the web every call
    // that pins runs on the browser's main thread, as this does, so nothing
    // pinned can be running elsewhere.
    sound->waitUntilUnpinned();
    if (sound->soundType == SoundType::TYPE_PULL_BUFFER_STREAM)
        static_cast<SoLoud::PullBufferStream *>(sound->sound.get())
            ->waitUntilUnpinned();
#endif
}

void Player::disposeSound(unsigned int soundHash)
{
    std::unique_ptr<ActiveSound> soundToDestroy;

    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        if (sounds.empty())
        {
            return;
        }

        auto it = std::find_if(sounds.begin(), sounds.end(),
                               [soundHash](const std::unique_ptr<ActiveSound> &sound)
                               {
                                   return sound->soundHash == soundHash;
                               });

        if (it != sounds.end())
        {
            ActiveSound *const sound = it->get();
            // A play that looked the sound up before this registers its
            // voice after it, and stops the voice itself (registerVoice()).
            // Nothing from here on allocates, so nothing throws: a disposal
            // that failed after this would leave the sound loaded and
            // indexed, marked disposed, with its voices playing and every
            // later play of it refused.
            sound->disposed = true;
            // Stop all handles for this sound before destroying to prevent
            // the audio thread from accessing filters during destruction.
            // Each is taken off the list before it is stopped: stop() can
            // dispatch the voice-ended callback synchronously, and its
            // removeHandle() erases from this list (walking a copy instead
            // would allocate). stop() rather than stopAudioSource() for
            // these: with the render-ahead ring it cuts the voice at the
            // playhead, where stopAudioSource() lets the audio already
            // mixed ahead play out.
            while (!sound->handle.empty())
            {
                const SoLoud::handle handle = sound->handle.back().handle;
                sound->handle.pop_back();
                mSoundByHandle.erase(handle);
                soloud.stop(handle);
            }
            // Then every other voice of the source, by its id: one a play
            // has started and not registered yet (registerVoice() then stops
            // it again, harmlessly), and the instances the render-ahead ring
            // keeps of the voices stopped above, which read the source that
            // is destroyed below.
            if (sound->sound)
                soloud.stopAudioSource(*sound->sound);
            mSoundByHash.erase(soundHash);

            // Mark BufferStream for destruction before removing it
            if (it->get()->soundType == SoundType::TYPE_BUFFER_STREAM)
            {
                auto *bufferStream = static_cast<SoLoud::BufferStream *>(it->get()->sound.get());
                if (bufferStream != nullptr)
                {
                    bufferStream->markForDestruction();
                }
            }
            else if (it->get()->soundType == SoundType::TYPE_PULL_BUFFER_STREAM)
            {
                auto *pullStream = static_cast<SoLoud::PullBufferStream *>(it->get()->sound.get());
                if (pullStream != nullptr)
                {
                    pullStream->markForDestruction();
                }
            }

            // Clear all filters from this sound BEFORE moving it out.
            // This prevents the audio thread from accessing filter instances
            // when the sound is destroyed. Under the audio mutex: a play
            // that pinned the sound reads them under it when its voice
            // starts.
            if (it->get()->sound)
            {
                soloud.lockAudioMutex_internal();
                for (int i = 0; i < FILTERS_PER_STREAM; i++)
                {
                    it->get()->sound->setFilter(i, nullptr);
                }
                soloud.unlockAudioMutex_internal();
            }

            // Move the sound out of the vector before erasing
            soundToDestroy = std::move(*it);
            sounds.erase(it);
        }
    }
    waitForPinnedCalls(soundToDestroy.get());
    // Sound (and its filters) is destroyed here when soundToDestroy goes out of scope

    // After disposing a sound, check if there are any remaining active voices.
    // If no voices are active, pause the audio device.
    evaluateAudioDeviceIdle();
}

void Player::stopDeviceAndDestroyAllSounds()
{
    // Stop all voices first. This stops all active audio processing.
    soloud.stopAll();

    // Teardown is about to close the device anyway, so pause it BEFORE
    // destroying sounds as well, as a second guard against the audio thread
    // touching filter memory. Runtime disposal (disposeAllSound()) cannot
    // afford this: it would put a device stop, and a wait for any device
    // operation in flight, on the UI thread.
    soloud.pause();

    destroyAllSounds();
}

void Player::destroyAllSounds()
{
    std::vector<std::unique_ptr<ActiveSound>> soundsToDestroy;

    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);

        // First, remove all filters from the sounds. Their voices have been
        // stopped under the audio mutex, so the audio thread holds no filter
        // instance of theirs any more; this keeps it from creating one while
        // the sounds are destroyed.
        for (auto &sound : sounds)
        {
            // A play that looked the sound up before the voices were stopped
            // may have started a voice since: stop every voice of the
            // source, registered or not (a play that registers one later
            // stops it itself, registerVoice()). By the source rather than
            // by the handle list: walking a copy of the list (stop() can end
            // a voice and erase it from the list) allocates, and teardown,
            // which runs this, must not throw.
            sound->disposed = true;
            if (sound->sound)
                soloud.stopAudioSource(*sound->sound);
            if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
            {
                auto *bufferStream = static_cast<SoLoud::BufferStream *>(sound->sound.get());
                if (bufferStream != nullptr)
                {
                    bufferStream->markForDestruction();
                }
            }
            else if (sound->soundType == SoundType::TYPE_PULL_BUFFER_STREAM)
            {
                auto *pullStream = static_cast<SoLoud::PullBufferStream *>(sound->sound.get());
                if (pullStream != nullptr)
                {
                    pullStream->markForDestruction();
                }
            }
            // Clear all filters from this sound, under the audio mutex (see
            // disposeSound()).
            if (sound->sound)
            {
                soloud.lockAudioMutex_internal();
                for (int i = 0; i < FILTERS_PER_STREAM; i++)
                {
                    sound->sound->setFilter(i, nullptr);
                }
                soloud.unlockAudioMutex_internal();
            }
        }

        // Clear global filters
        for (int i = 0; i < FILTERS_PER_STREAM; i++)
        {
            soloud.setGlobalFilter(i, nullptr);
        }
        // and forget them, so they are no longer reported as active and can
        // be added again.
        mFilters.removeAllFilters();

        // Move all sounds out to destroy them after releasing the lock
        mSoundByHandle.clear();
        mSoundByHash.clear();
        soundsToDestroy = std::move(sounds);
        sounds.clear();
    }
    for (auto &sound : soundsToDestroy)
        waitForPinnedCalls(sound.get());
    // Sounds (and their filters) are destroyed here when soundsToDestroy goes out of scope
}

void Player::disposeAllSound()
{
    // Dart calls this synchronously on the UI thread, so it must not operate
    // the device: pausing it here meant taking mDeviceLifecycleOperationMutex
    // and the backend's device lock, i.e. waiting for whatever device start,
    // stop or rebuild was in flight (tens of seconds on some Android devices),
    // and then running ma_device_stop() on the UI thread.
    //
    // The device does not need to be stopped for the sounds to be destroyed
    // safely. stopAll() removes every voice under the audio mutex, which is
    // the same guarantee disposeSound() relies on, and the global filter
    // instances are swapped out under that mutex too.
    soloud.stopAll();
    destroyAllSounds();

    // The engine is idle now. As after disposeSound(), the idle policy decides
    // when the device stops, on the lifecycle scheduler; an indefinite
    // keep-alive simply leaves it running.
    evaluateAudioDeviceIdle();
}

void Player::clearDartCallbackRegistrations()
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    for (auto &sound : sounds)
    {
        if (sound != nullptr && sound->sound != nullptr)
        {
            if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
            {
                static_cast<SoLoud::BufferStream *>(sound->sound.get())
                    ->clearDartCallbacks();
            }
            else if (sound->soundType == SoundType::TYPE_PULL_BUFFER_STREAM)
            {
                static_cast<SoLoud::PullBufferStream *>(sound->sound.get())
                    ->clearDartCallbacks();
            }
        }
    }
}

bool Player::getLooping(unsigned int handle)
{
    return soloud.getLooping(handle);
}

void Player::setLooping(unsigned int handle, bool enable)
{
    soloud.setLooping(handle, enable);
}

double Player::getLoopPoint(unsigned int handle)
{
    return soloud.getLoopPoint(handle);
}

void Player::setLoopPoint(unsigned int handle, double time)
{
    soloud.setLoopPoint(handle, time);
}

double Player::getLoopEndPoint(unsigned int handle)
{
    return soloud.getLoopEndPoint(handle);
}

void Player::setLoopEndPoint(unsigned int handle, double time)
{
    soloud.setLoopEndPoint(handle, time);
}

double Player::getLoopFadeTime(unsigned int handle)
{
    return soloud.getLoopFadeTime(handle);
}

void Player::setLoopFadeTime(unsigned int handle, double time)
{
    soloud.setLoopFadeTime(handle, time);
}

PlayerErrors Player::textToSpeech(const std::string &textToSpeech, unsigned int &handle)
{
    handle = 0;

    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    // Each speech gets its own source, owned by its ActiveSound, so that
    // play() can replay it and a later speechText() doesn't stop it.
    auto speech = std::make_unique<SoLoud::Speech>();
    const SoLoud::result result = speech->setText(textToSpeech.c_str());
    if (result != SoLoud::SO_NO_ERROR)
        return fromSoLoudError(result);

    // Speech always begins unpaused, but create it paused until its handle is
    // known and registered.
    const SoLoud::handle newHandle = soloud.play(*speech, -1.0f, 0.0f, true);
    // 0 is the invalid-handle sentinel: no voice could be allocated. Don't
    // create any bookkeeping for a sound that is not playing.
    if (newHandle == 0)
        return failedToStartPlayback;

    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        auto activeSpeech = std::make_unique<ActiveSound>();
        activeSpeech->sound = std::move(speech);
        activeSpeech->completeFileName = std::string("");
        activeSpeech->soundHash = newHandle;
        activeSpeech->soundType = TYPE_TEXT_TO_SPEECH;
        activeSpeech->filters = std::make_unique<Filters>(
            &soloud, activeSpeech.get(), nullptr);
        activeSpeech->handle.push_back({newHandle, MAX_DOUBLE});
        mSoundByHash[newHandle] = activeSpeech.get();
        mSoundByHandle[newHandle] = activeSpeech.get();
        sounds.push_back(std::move(activeSpeech));
    }

    handle = newHandle;
    soloud.setPause(newHandle, false);
    // Start the output device off the UI thread now that the voice is live.
    resumeEngine();
    return noError;
}

void Player::setVisualizationEnabled(bool enabled)
{
    soloud.setVisualizationEnable(enabled);
}

bool Player::isVisualizationEnabled()
{
    return soloud.mFlags & SoLoud::Soloud::ENABLE_VISUALIZATION;
}

float *Player::calcFFT(bool *isTheSameAsBefore)
{
    float *currentWave = soloud.calcFFT();
    if (memcmp(mFftData, currentWave, sizeof(mFftData)) != 0)
    {
        *isTheSameAsBefore = false;
    }
    else
    {
        *isTheSameAsBefore = true;
    }
    memcpy(mFftData, currentWave, sizeof(mFftData));

    return mFftData;
}

float *Player::getWave(bool *isTheSameAsBefore)
{
    float *currentWave = soloud.getWave();
    if (memcmp(mWaveData, currentWave, sizeof(mWaveData)) != 0)
    {
        *isTheSameAsBefore = false;
    }
    else
    {
        *isTheSameAsBefore = true;
    }
    memcpy(mWaveData, currentWave, sizeof(mWaveData));

    return mWaveData;
}

// The length in seconds
double Player::getLength(unsigned int soundHash)
{
    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->soundType == TYPE_SYNTH || s->soundType == TYPE_TEXT_TO_SPEECH)
        return 0.0;
    if (s->soundType == TYPE_WAV)
        return static_cast<SoLoud::Wav *>(s->sound.get())->getLength();
    if (s->soundType == TYPE_BUFFER_STREAM)
        return static_cast<SoLoud::BufferStream *>(s->sound.get())->getLength();
    if (s->soundType == TYPE_WAVSTREAM)
        return static_cast<SoLoud::WavStream *>(s->sound.get())->getLength();
#if NATIVE_STREAM_SUPPORTED
    if (s->soundType == TYPE_NATIVE_STREAM)
        return static_cast<SoLoud::NativeStream *>(s->sound.get())->getLength();
#endif
    return 0.0;
}

// time in seconds
PlayerErrors Player::canSeek(SoLoud::handle handle)
{
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;

    const SoundUse sound = useSoundByHandle(handle);
    bool isGroupHandle = soloud.isVoiceGroup(handle);

    if ((sound == nullptr || sound->soundType == TYPE_SYNTH) && !isGroupHandle)
        return invalidParameter;

    // A BufferStream using `release` buffer type cannot use seek.
    if (sound != nullptr && sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED)
    {
        return bufferStreamWithReleasedBufferTypeCannotBeSeeked;
    }
    return noError;
}

PlayerErrors Player::seek(SoLoud::handle handle, float time)
{
    const PlayerErrors error = canSeek(handle);
    if (error != noError)
        return error;

    SoLoud::result result = soloud.seek(handle, time);
    return fromSoLoudError(result);
}

PlayerErrors Player::seekFadeOut(SoLoud::handle handle, double fadeTime)
{
    const PlayerErrors error = canSeek(handle);
    if (error != noError)
        return error;

    // The fade is the work of the mixer: while the audio device is not
    // running it would not advance, and nothing is heard anyway.
    if (fadeTime > 0 && getAudioDeviceState() == audioDeviceStarted)
        soloud.fadeOutAndHold(handle, fadeTime);
    return noError;
}

double Player::getFadeOutTimeLeft(SoLoud::handle handle)
{
    if (!mInited.load(std::memory_order_acquire))
        return 0;
    return soloud.getFadeOutTimeLeft(handle);
}

PlayerErrors Player::seekFadeIn(SoLoud::handle handle, double fadeTime)
{
    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;
    soloud.fadeIn(handle, fadeTime);
    return noError;
}

// returns time in seconds
double Player::getPosition(SoLoud::handle handle)
{
    return soloud.getStreamPosition(handle);
}

double Player::getPositionLocked(SoLoud::handle handle)
{
    return soloud.getStreamPositionLocked(handle);
}

float Player::getGlobalVolume()
{
    return soloud.getGlobalVolume();
}

void Player::setGlobalVolume(float volume)
{
    return soloud.setGlobalVolume(volume);
}

float Player::getVolume(SoLoud::handle handle)
{
    return soloud.getVolume(handle);
}

void Player::setVolume(SoLoud::handle handle, float volume)
{
    return soloud.setVolume(handle, volume);
}

float Player::getPan(SoLoud::handle handle)
{
    return soloud.getPan(handle);
}

void Player::setPan(SoLoud::handle handle, float pan)
{
    pan = std::clamp(pan, -1.0f, 1.0f);
    soloud.setPan(handle, pan);
}

void Player::setPanAbsolute(SoLoud::handle handle, float panLeft, float panRight)
{
    panLeft = std::clamp(panLeft, -1.0f, 1.0f);
    panRight = std::clamp(panRight, -1.0f, 1.0f);
    soloud.setPanAbsolute(handle, panLeft, panRight);
}

bool Player::isValidHandle(SoLoud::handle handle)
{
    return soloud.isValidVoiceHandle(handle) || soloud.isVoiceGroup(handle);
}

int Player::countAudioSource(unsigned int soundHash)
{
    auto const s = useSoundByHash(soundHash);

    if (s == nullptr || s->sound == nullptr)
        return 0;

    SoLoud::AudioSource *as;
    switch (s->soundType)
    {
    case TYPE_SYNTH:
    case TYPE_WAV:
    case TYPE_WAVSTREAM:
    case TYPE_BUFFER_STREAM:
    case TYPE_PULL_BUFFER_STREAM:
    case TYPE_REALTIME_STREAM:
    case TYPE_CUSTOM_SOURCE:
        as = s->sound.get();
        break;
    default:
        return 0;
    }
    return soloud.countAudioSource(*as);
}

unsigned int Player::getVoiceCount()
{
    return soloud.getVoiceCount();
}

bool Player::getProtectVoice(SoLoud::handle handle)
{
    return soloud.getProtectVoice(handle);
}

void Player::setProtectVoice(SoLoud::handle handle, bool protect)
{
    soloud.setProtectVoice(handle, protect);
}

void Player::setInaudibleBehavior(SoLoud::handle handle, bool mustTick, bool kill)
{
    soloud.setInaudibleBehavior(handle, mustTick, kill);
}

unsigned int Player::getMaxActiveVoiceCount()
{
    return soloud.getMaxActiveVoiceCount();
}

void Player::setMaxActiveVoiceCount(unsigned int maxVoiceCount)
{
    soloud.setMaxActiveVoiceCount(maxVoiceCount);
}

ActiveSound *Player::findByHandle(SoLoud::handle handle)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    auto it = mSoundByHandle.find(handle);
    if (it != mSoundByHandle.end())
        return it->second;

    int i = 0;
    while (i < (int)sounds.size())
    {
        int index = 0;
        while (sounds[i].get() && index < (int)sounds[i].get()->handle.size())
        {
            if (sounds[i].get()->handle[index].handle == handle)
            {
                return sounds[i].get();
            }
            ++index;
        }
        ++i;
    }

    return nullptr;
}

ActiveSound *Player::findByHashUnlocked(unsigned int soundHash)
{
    auto it = mSoundByHash.find(soundHash);
    if (it != mSoundByHash.end())
        return it->second;

    auto const &s = std::find_if(sounds.begin(), sounds.end(),
                                 [&](std::unique_ptr<ActiveSound> const &f)
                                 { return f->soundHash == soundHash; });
    if (s == sounds.end())
        return nullptr;

    return s->get();
}

ActiveSound *Player::findByHash(unsigned int soundHash)
{
    std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
    return findByHashUnlocked(soundHash);
}

Player::SoundUse Player::useSoundByHash(unsigned int soundHash)
{
    SoundUse use;
    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        use = SoundUse(findByHashUnlocked(soundHash));
    }
    if (use != nullptr)
        SOLOUD_TEST_BARRIER(soundUseLookedUp);
    return use;
}

Player::SoundUse Player::useSoundByHandle(SoLoud::handle handle)
{
    SoundUse use;
    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        use = SoundUse(findByHandle(handle));
    }
    if (use != nullptr)
        SOLOUD_TEST_BARRIER(soundUseLookedUp);
    return use;
}

SoLoud::RealtimeStream *Player::findRealtimeStreamUnlocked(unsigned int hash)
{
    auto const s = findByHashUnlocked(hash);
    if (s == nullptr || s->soundType != SoundType::TYPE_REALTIME_STREAM)
        return nullptr;
    return static_cast<SoLoud::RealtimeStream *>(s->sound.get());
}

/////////////////////////////////////////
/// voice groups
/////////////////////////////////////////

unsigned int Player::createVoiceGroup()
{
    unsigned int ret = soloud.createVoiceGroup();
    return ret;
}

void Player::destroyVoiceGroup(SoLoud::handle handle)
{
    soloud.destroyVoiceGroup(handle);
}

void Player::addVoiceToGroup(SoLoud::handle voiceGroupHandle, SoLoud::handle voiceHandle)
{
    soloud.addVoiceToGroup(voiceGroupHandle, voiceHandle);
}

bool Player::isVoiceGroup(SoLoud::handle handle)
{
    return soloud.isVoiceGroup(handle);
}

bool Player::isVoiceGroupEmpty(SoLoud::handle handle)
{
    return soloud.isVoiceGroupEmpty(handle);
}

/////////////////////////////////////////
/// faders
/////////////////////////////////////////

void Player::fadeGlobalVolume(float to, float time)
{
    soloud.fadeGlobalVolume(to, time);
}

void Player::fadeVolume(SoLoud::handle handle, float to, float time)
{
    soloud.fadeVolume(handle, to, time);
}

void Player::fadePan(SoLoud::handle handle, float to, float time)
{
    soloud.fadePan(handle, to, time);
}

PlayerErrors Player::fadeRelativePlaySpeed(SoLoud::handle handle, float to, float time)
{
    const PlayerErrors error =
        fromSoLoudError(soloud.fadeRelativePlaySpeed(handle, playSpeed(to), time));
    // Without a time it is set at once.
    resumeReversed(handle);
    return error;
}

void Player::schedulePause(SoLoud::handle handle, float time)
{
    changePause(
        handle,
        [&] { soloud.schedulePause(handle, time); },
        [&](ActiveHandle &voice, ActiveSound &sound)
        {
            // Without a time it pauses the voice now, as setPause() does.
            if (!(time > 0))
            {
                takeOverPause(voice, sound);
                return;
            }
            // Where the engine has set it: from what is heard now, which with
            // the render-ahead ring is behind the time of the voice. When the
            // mixer has met it already, the voice is paused, and stays so
            // until the user resumes it; when the voice has just run out of
            // data, the engine has forgotten it.
            soloud.lockAudioMutex_internal();
            const int slot = soloud.getVoiceFromHandle_internal(voice.handle);
            if (slot >= 0)
            {
                const SoLoud::AudioSourceInstance *v = soloud.mVoice[slot];
                voice.pauseDueAt = v->mPauseScheduler.mActive != 0
                                       ? v->mPauseScheduler.mEndTime
                                       : v->mStreamTime + time;
            }
            soloud.unlockAudioMutex_internal();
        });
}

void Player::scheduleStop(SoLoud::handle handle, double time, double fadeTime)
{
    soloud.scheduleStop(handle, time, fadeTime);
}

void Player::oscillateVolume(SoLoud::handle handle, float from, float to, float time)
{
    soloud.oscillateVolume(handle, from, to, time);
}

void Player::oscillatePan(SoLoud::handle handle, float from, float to, float time)
{
    soloud.oscillatePan(handle, from, to, time);
}

PlayerErrors Player::oscillateRelativePlaySpeed(SoLoud::handle handle, float from, float to, float time)
{
    const PlayerErrors error = fromSoLoudError(
        soloud.oscillateRelativePlaySpeed(handle, playSpeed(from), playSpeed(to), time));
    // Without a time it is set at once.
    resumeReversed(handle);
    return error;
}

void Player::oscillateGlobalVolume(float from, float to, float time)
{
    soloud.oscillateGlobalVolume(from, to, time);
}

/////////////////////////////////////////
/// 3D audio methods
/////////////////////////////////////////

void Player::update3dAudio()
{
    soloud.update3dAudio();
}

void Player::autoUpdate3dAudio()
{
    if (m3dAutoUpdate.load(std::memory_order_relaxed))
        soloud.update3dAudio();
}

void Player::set3dAutoUpdate(bool enabled)
{
    const bool wasEnabled =
        m3dAutoUpdate.exchange(enabled, std::memory_order_relaxed);
    // Values stored while the update was deferred must not wait for the next
    // setter call.
    if (enabled && !wasEnabled)
        soloud.update3dAudio();
}

bool Player::get3dAutoUpdate()
{
    return m3dAutoUpdate.load(std::memory_order_relaxed);
}

PlayerErrors Player::play3d(
    unsigned int soundHash,
    unsigned int &handle,
    unsigned int busId,
    float posX,
    float posY,
    float posZ,
    float velX,
    float velY,
    float velZ,
    float volume,
    bool paused,
    bool looping,
    double loopingStartAt,
    double loopingEndAt,
    long long loopingStartOffsetAt,
    long long loopingEndOffsetAt,
    float scale,
    double fadeIn,
    int preservePitch,
    bool *preservesPitch)
{
    handle = 0;
    if (preservesPitch != nullptr)
        *preservesPitch = false;
    if (!validPreservePitch(preservePitch))
        return PlayerErrors::invalidParameter;
    scale = playScale(scale);

    // As in play(): with the render-ahead ring, a voice that starts now goes
    // through play3dScheduled() at time 0, so it is placed at the playhead.
    if (!paused && soloud.isRenderAheadEnabled())
        return play3dScheduled(soundHash, handle, 0.0, 0.0, busId, posX, posY,
                               posZ, velX, velY, velZ, volume, scale, looping,
                               loopingStartAt, loopingEndAt,
                               loopingStartOffsetAt, loopingEndOffsetAt, 0.0,
                               fadeIn, preservePitch, preservesPitch);

    // Pinned: a disposal on another thread waits for this play to be done
    // with the sound (see registerVoice()).
    const SoundUse sound = useSoundByHash(soundHash);
    if (sound == 0)
        return soundHashNotFound;

    BusData *targetBus = nullptr;
    if (busId != 0) {
        auto it = busMap.find(busId);
        if (it == busMap.end())
            return PlayerErrors::busIdNotFound;
        targetBus = &it->second;
    }

    // A BufferStream using `release` buffer type can only have one instance.
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED &&
        voiceCount(*sound) > 0)
    {
        return bufferStreamCanBePlayedOnlyOnce;
    }

    const PlayerErrors fileError = checkStreamedFile(*sound);
    if (fileError != PlayerErrors::noError)
        return fileError;

    // Refused here, before a voice of this sound is given up to make room for
    // one that would not start.
    const PlayerErrors reverseError =
        checkReverse(*sound, scale, 0.0, preservePitch);
    if (reverseError != PlayerErrors::noError)
        return reverseError;

    // Check if by playing this sound will exceed the maximum number of voice count. If true, then
    // check if [soudHash] has other instances playing. If true remove the first and play the new one.
    // If there are no other instances playing, this sound cannot be played and return an error.
    // Issue https://github.com/alnitak/flutter_soloud/issues/204
    if (!makeRoomForVoice(*sound))
        return PlayerErrors::maxActiveVoiceCountReached;

    // A voice born with its pitch kept (see SoLoud::PreservePitchRequest).
    SoLoud::PreservePitchRequest request = {
        preservePitch == PRESERVE_PITCH_OFF ? 0u : (unsigned int)preservePitch,
        SoLoud::SO_NO_ERROR};
    SoLoud::PreservePitchRequest *asked =
        preservePitch == PRESERVE_PITCH_OFF ? nullptr : &request;

    // Create paused so the 3D voice and its initial state are fully registered
    // before it can render or request device startup, and so a voice requested
    // `paused` (or a looping voice whose loop region is not set up yet) never
    // produces audio. The output device is started off the UI thread by
    // `resumeEngine()` below.
    SoLoud::handle newHandle = 0;
    if (busId == 0)
    {
        newHandle = soloud.play3d(
            *sound->sound.get(),
            posX, posY, posZ,
            velX, velY, velZ,
            volume,
            true,
            0, 1.0f, false, 0.0, 0.0, -1, -1, asked);
    }
    else
    {
        newHandle = targetBus->bus.play3d(
            *sound->sound.get(),
            posX, posY, posZ,
            velX, velY, velZ,
            volume,
            true, 1.0f, false, 0.0, 0.0, -1, -1, asked);
    }

    // 0 is the invalid-handle sentinel: no voice could be allocated.
    if (newHandle == 0)
        return failedPlay(asked);

    if (!registerVoice(*sound, newHandle))
        return soundHashNotFound;

    if (scale != 1.0f)
    {
        soloud.setRelativePlaySpeed(newHandle, fabsf(scale));
    }

    if (looping)
    {
        if (loopingStartOffsetAt >= 0 || loopingEndOffsetAt >= 0)
        {
            soloud.lockAudioMutex_internal();
            int ch = soloud.getVoiceFromHandle_internal(newHandle);
            if (ch >= 0)
            {
                if (loopingStartOffsetAt >= 0)
                    soloud.mVoice[ch]->mLoopStartFrame = loopingStartOffsetAt;
                if (loopingEndOffsetAt >= 0)
                    soloud.mVoice[ch]->mLoopEndFrame = loopingEndOffsetAt;
                // Not journaled: keep rollbacks from undoing it.
                soloud.voiceStateChanged_internal(ch);
            }
            soloud.unlockAudioMutex_internal();
        }
        else
        {
            setLoopPoint(newHandle, loopingStartAt);
            setLoopEndPoint(newHandle, loopingEndAt);
        }
        setLooping(newHandle, true);
    }

    // With its loop set: it starts from the end of the sound, or of the loop
    // region.
    if (scale < 0)
    {
        const PlayerErrors error = fromSoLoudError(soloud.startReversed(newHandle));
        if (error != PlayerErrors::noError)
        {
            soloud.stop(newHandle);
            return error;
        }
    }

    // The voice is still paused: it starts from silence and fades in when
    // it is mixed, now or when a voice asked to start paused is resumed (see
    // SoLoud::Soloud::fadeIn). The fade is not its volume.
    if (fadeIn > 0)
        soloud.fadeIn(newHandle, fadeIn);

    if (!paused)
    {
        soloud.setPause(newHandle, false);
        // Check if this buffer has enough data to be played. Buffer streams may
        // pause themselves again if they do not yet have enough data; in that
        // case no active voice requires device startup.
        if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
            static_cast<SoLoud::BufferStream *>(sound->sound.get())
                ->checkBuffering(0);
    }

    handle = newHandle;
    if (preservesPitch != nullptr)
        *preservesPitch = asked != nullptr && request.mResult == SoLoud::SO_NO_ERROR;

    if (soloud.isValidVoiceHandle(newHandle) &&
        !soloud.getPause(newHandle))
        resumeEngine();

    return PlayerErrors::noError;
}

PlayerErrors Player::play3dClocked(
    unsigned int soundHash,
    unsigned int &handle,
    double soundTime,
    unsigned int busId,
    float posX,
    float posY,
    float posZ,
    float velX,
    float velY,
    float velZ,
    float volume,
    float scale,
    bool looping,
    double loopingStartAt,
    double loopingEndAt,
    long long loopingStartOffsetAt,
    long long loopingEndOffsetAt,
    double repeatEvery,
    int preservePitch,
    bool *preservesPitch)
{
    handle = 0;
    if (preservesPitch != nullptr)
        *preservesPitch = false;
    if (!validPreservePitch(preservePitch))
        return PlayerErrors::invalidParameter;
    scale = playScale(scale);

    // Pinned: a disposal on another thread waits for this play to be done
    // with the sound (see registerVoice()).
    const SoundUse sound = useSoundByHash(soundHash);
    if (sound == 0)
        return soundHashNotFound;

    // A BufferStream using `release` buffer type can only have one instance.
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED &&
        voiceCount(*sound) > 0)
    {
        return bufferStreamCanBePlayedOnlyOnce;
    }

    const PlayerErrors fileError = checkStreamedFile(*sound);
    if (fileError != PlayerErrors::noError)
        return fileError;

    // Refused here, before a voice of this sound is given up to make room for
    // one that would not start.
    const PlayerErrors reverseError =
        checkReverse(*sound, scale, repeatEvery, preservePitch);
    if (reverseError != PlayerErrors::noError)
        return reverseError;
    if (repeatEvery != 0.0)
    {
        const PlayerErrors repeatError = checkRepeat(*sound, repeatEvery, scale);
        if (repeatError != PlayerErrors::noError)
            return repeatError;
    }

    // Check if by playing this sound will exceed the maximum number of voice count. If true, then
    // check if [soudHash] has other instances playing. If true remove the first and play the new one.
    // If there are no other instances playing, this sound cannot be played and return an error.
    // Issue https://github.com/alnitak/flutter_soloud/issues/204
    if (!makeRoomForVoice(*sound))
        return PlayerErrors::maxActiveVoiceCountReached;

    // A voice born with its pitch kept (see SoLoud::PreservePitchRequest).
    SoLoud::PreservePitchRequest request = {
        preservePitch == PRESERVE_PITCH_OFF ? 0u : (unsigned int)preservePitch,
        SoLoud::SO_NO_ERROR};
    SoLoud::PreservePitchRequest *asked =
        preservePitch == PRESERVE_PITCH_OFF ? nullptr : &request;
    SoLoud::handle newHandle = 0;
    if (busId == 0)
    {
        newHandle = soloud.play3dClocked(
            soundTime,
            *sound->sound.get(),
            posX, posY, posZ,
            velX, velY, velZ,
            volume,
            0,
            scale,
            looping,
            loopingStartAt,
            loopingEndAt,
            loopingStartOffsetAt,
            loopingEndOffsetAt, repeatEvery, asked);
    }
    else
    {
        auto it = busMap.find(busId);
        if (it != busMap.end())
            newHandle = it->second.bus.play3dClocked(
                soundTime,
                *sound->sound.get(),
                posX, posY, posZ,
                velX, velY, velZ,
                volume,
                scale,
                looping,
                loopingStartAt,
                loopingEndAt,
                loopingStartOffsetAt,
                loopingEndOffsetAt, repeatEvery, asked);
        else
            return PlayerErrors::busIdNotFound;
    }

    // 0 is the invalid-handle sentinel: no voice could be allocated.
    if (newHandle == 0)
        return failedPlay(asked);

    if (!registerVoice(*sound, newHandle))
        return soundHashNotFound;
    // Check if this buffer has enough data to be played
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
    {
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->checkBuffering(0);
    }
    handle = newHandle;
    if (preservesPitch != nullptr)
        *preservesPitch = asked != nullptr && request.mResult == SoLoud::SO_NO_ERROR;

    // Queue the device start rather than performing it inline. The scheduled
    // delay is expressed in *samples* against mStreamTime, which only advances
    // while the device is mixing, so a voice created against a stopped clock
    // keeps its exact sample offset and simply starts counting down once the
    // device runs. Blocking here to start the device first would only shift
    // every schedule by the device-start latency -- and put ma_device_start()
    // back on the calling isolate, which is the #481 stall.
    resumeEngine();

    return PlayerErrors::noError;
}

PlayerErrors Player::play3dScheduled(
    unsigned int soundHash,
    unsigned int &handle,
    double atTime,
    double duration,
    unsigned int busId,
    float posX,
    float posY,
    float posZ,
    float velX,
    float velY,
    float velZ,
    float volume,
    float scale,
    bool looping,
    double loopingStartAt,
    double loopingEndAt,
    long long loopingStartOffsetAt,
    long long loopingEndOffsetAt,
    double repeatEvery,
    double fadeIn,
    int preservePitch,
    bool *preservesPitch)
{
    handle = 0;
    if (preservesPitch != nullptr)
        *preservesPitch = false;
    if (!validPreservePitch(preservePitch))
        return PlayerErrors::invalidParameter;
    scale = playScale(scale);

    // Pinned: a disposal on another thread waits for this play to be done
    // with the sound (see registerVoice()).
    const SoundUse sound = useSoundByHash(soundHash);
    if (sound == 0)
        return soundHashNotFound;

    // A BufferStream using `release` buffer type can only have one instance.
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM &&
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->getBufferingType() == BufferingType::RELEASED &&
        voiceCount(*sound) > 0)
    {
        return bufferStreamCanBePlayedOnlyOnce;
    }

    const PlayerErrors fileError = checkStreamedFile(*sound);
    if (fileError != PlayerErrors::noError)
        return fileError;

    // Refused here, before a voice of this sound is given up to make room for
    // one that would not start.
    const PlayerErrors reverseError =
        checkReverse(*sound, scale, repeatEvery, preservePitch);
    if (reverseError != PlayerErrors::noError)
        return reverseError;
    if (repeatEvery != 0.0)
    {
        const PlayerErrors repeatError = checkRepeat(*sound, repeatEvery, scale);
        if (repeatError != PlayerErrors::noError)
            return repeatError;
    }

    // Check if by playing this sound will exceed the maximum number of voice count. If true, then
    // check if [soudHash] has other instances playing. If true remove the first and play the new one.
    // If there are no other instances playing, this sound cannot be played and return an error.
    // Issue https://github.com/alnitak/flutter_soloud/issues/204
    if (!makeRoomForVoice(*sound))
        return PlayerErrors::maxActiveVoiceCountReached;

    // A voice born with its pitch kept (see SoLoud::PreservePitchRequest).
    SoLoud::PreservePitchRequest request = {
        preservePitch == PRESERVE_PITCH_OFF ? 0u : (unsigned int)preservePitch,
        SoLoud::SO_NO_ERROR};
    SoLoud::PreservePitchRequest *asked =
        preservePitch == PRESERVE_PITCH_OFF ? nullptr : &request;
    SoLoud::handle newHandle = 0;
    if (busId == 0)
    {
        newHandle = soloud.play3dScheduled(
            atTime,
            *sound->sound.get(),
            posX, posY, posZ,
            velX, velY, velZ,
            volume,
            0,
            scale,
            looping,
            loopingStartAt,
            loopingEndAt,
            loopingStartOffsetAt,
            loopingEndOffsetAt, repeatEvery, fadeIn, asked);
    }
    else
    {
        auto it = busMap.find(busId);
        if (it != busMap.end())
            newHandle = it->second.bus.play3dScheduled(
                atTime,
                *sound->sound.get(),
                posX, posY, posZ,
                velX, velY, velZ,
                volume,
                scale,
                looping,
                loopingStartAt,
                loopingEndAt,
                loopingStartOffsetAt,
                loopingEndOffsetAt, repeatEvery, fadeIn, asked);
        else
            return PlayerErrors::busIdNotFound;
    }

    // 0 is the invalid-handle sentinel: no voice could be allocated.
    if (newHandle == 0)
        return failedPlay(asked);

    if (soloud.isValidVoiceHandle(newHandle))
    {
        std::lock_guard<std::recursive_mutex> lock(sounds_mutex);
        if (!registerVoice(*sound, newHandle))
            return soundHashNotFound;
        if (duration > 0.0)
        {
            soloud.scheduleStopAt(newHandle, atTime + duration);
        }
    }
    // Check if this buffer has enough data to be played
    if (sound->soundType == SoundType::TYPE_BUFFER_STREAM)
    {
        static_cast<SoLoud::BufferStream *>(sound->sound.get())->checkBuffering(0);
    }
    handle = newHandle;
    if (preservesPitch != nullptr)
        *preservesPitch = asked != nullptr && request.mResult == SoLoud::SO_NO_ERROR;

    // Queue the device start rather than performing it inline. The scheduled
    // delay is expressed in *samples* against mStreamTime, which only advances
    // while the device is mixing, so a voice created against a stopped clock
    // keeps its exact sample offset and simply starts counting down once the
    // device runs. Blocking here to start the device first would only shift
    // every schedule by the device-start latency -- and put ma_device_start()
    // back on the calling isolate, which is the #481 stall.
    resumeEngine();

    return PlayerErrors::noError;
}

void Player::set3dSoundSpeed(float speed)
{
    soloud.set3dSoundSpeed(speed);
}

float Player::get3dSoundSpeed()
{
    return soloud.get3dSoundSpeed();
}

void Player::set3dListenerParameters(
    float aPosX, float aPosY, float aPosZ,
    float aAtX, float aAtY, float aAtZ,
    float aUpX, float aUpY, float aUpZ,
    float aVelocityX, float aVelocityY, float aVelocityZ)
{
    soloud.set3dListenerParameters(
        aPosX, aPosY, aPosZ,
        aAtX, aAtY, aAtZ,
        aUpX, aUpY, aUpZ,
        aVelocityX, aVelocityY, aVelocityZ);
}

void Player::set3dListenerPosition(float aPosX,
                                   float aPosY,
                                   float aPosZ)
{
    soloud.set3dListenerPosition(aPosX, aPosY, aPosZ);
}

void Player::set3dListenerAt(float aAtX,
                             float aAtY,
                             float aAtZ)
{
    soloud.set3dListenerAt(aAtX, aAtY, aAtZ);
}

void Player::set3dListenerUp(float aUpX,
                             float aUpY,
                             float aUpZ)
{
    soloud.set3dListenerUp(aUpX, aUpY, aUpZ);
}

void Player::set3dListenerVelocity(float aVelocityX,
                                   float aVelocityY,
                                   float aVelocityZ)
{
    soloud.set3dListenerVelocity(aVelocityX, aVelocityY, aVelocityZ);
}

void Player::set3dSourceParameters(
    unsigned int aVoiceHandle,
    float aPosX, float aPosY, float aPosZ,
    float aVelocityX, float aVelocityY, float aVelocityZ)
{
    soloud.set3dSourceParameters(aVoiceHandle,
                                 aPosX, aPosY, aPosZ,
                                 aVelocityX, aVelocityY, aVelocityZ);
}

void Player::set3dSourcePosition(
    unsigned int aVoiceHandle,
    float aPosX,
    float aPosY,
    float aPosZ)
{
    soloud.set3dSourcePosition(aVoiceHandle, aPosX, aPosY, aPosZ);
}

void Player::set3dSourceVelocity(
    unsigned int aVoiceHandle,
    float aVelocityX,
    float aVelocityY,
    float aVelocityZ)
{
    soloud.set3dSourceVelocity(aVoiceHandle, aVelocityX, aVelocityY, aVelocityZ);
}

void Player::set3dSourceMinMaxDistance(
    unsigned int aVoiceHandle,
    float aMinDistance,
    float aMaxDistance)
{
    soloud.set3dSourceMinMaxDistance(aVoiceHandle, aMinDistance, aMaxDistance);
}

void Player::set3dSourceAttenuation(
    unsigned int aVoiceHandle,
    unsigned int aAttenuationModel,
    float aAttenuationRolloffFactor)
{
    soloud.set3dSourceAttenuation(aVoiceHandle, aAttenuationModel, aAttenuationRolloffFactor);
}

void Player::set3dSourceDopplerFactor(
    unsigned int aVoiceHandle,
    float aDopplerFactor)
{
    soloud.set3dSourceDopplerFactor(aVoiceHandle, aDopplerFactor);
}

// The 3D defaults live in the SoLoud::AudioSource. A voice copies them when
// it is created (AudioSourceInstance3dData::init, under the audio mutex), so
// they are in place before its first 3D computation.

void Player::set3dDefaultMinMaxDistance(
    unsigned int soundHash,
    float aMinDistance,
    float aMaxDistance)
{
    auto const s = useSoundByHash(soundHash);
    if (s == nullptr || s->sound == nullptr)
        return;
    s->sound->set3dMinMaxDistance(aMinDistance, aMaxDistance);
}

void Player::set3dDefaultAttenuation(
    unsigned int soundHash,
    unsigned int aAttenuationModel,
    float aAttenuationRolloffFactor)
{
    auto const s = useSoundByHash(soundHash);
    if (s == nullptr || s->sound == nullptr)
        return;
    s->sound->set3dAttenuation(aAttenuationModel, aAttenuationRolloffFactor);
}

void Player::set3dDefaultDopplerFactor(
    unsigned int soundHash,
    float aDopplerFactor)
{
    auto const s = useSoundByHash(soundHash);
    if (s == nullptr || s->sound == nullptr)
        return;
    s->sound->set3dDopplerFactor(aDopplerFactor);
}

/////////////////////////////////////////
/// Mixing Bus
/////////////////////////////////////////

unsigned int Player::createBus()
{
    unsigned int id = ++busIdCounter;
    busMap.try_emplace(id, id, &soloud);
    return id;
}

void Player::destroyBus(unsigned int busId)
{
    busMap.erase(busId);
    evaluateAudioDeviceIdle();
}

PlayerErrors Player::busPlayOnEngine(unsigned int busId, float volume,
                                     bool paused, unsigned int &handle)
{
    handle = 0;

    if (!mInited.load(std::memory_order_acquire))
        return backendNotInited;
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return busIdNotFound;

    // A bus mixes its voices at its own rate, 44.1 kHz by default, and the
    // engine then resamples that mix to its own rate. Mix it at the engine's
    // rate instead: a delay the engine counts in its own samples (a scheduled
    // or clocked start) then runs as long inside the bus as outside it, and
    // the bus's voices are resampled once rather than twice.
    it->second.bus.mBaseSamplerate = (float)soloud.getBackendSamplerate();

    // Create paused so the bus handle and initial pan are committed before the
    // bus can render or request device startup.
    SoLoud::handle newHandle = soloud.play(it->second.bus, volume, 0.0f, true);
    // 0 is the invalid-handle sentinel: no voice could be allocated. Never
    // store or configure that value.
    if (newHandle == 0)
        return failedToStartPlayback;

    it->second.handle = newHandle;
    // Playing a sound inside a bus decreases the volume compared to playing it directly.
    // https://github.com/jarikomppa/soloud/issues/395#issuecomment-4148675275
    soloud.setPanAbsolute(newHandle, 1.0f, 1.0f);

    if (!paused)
    {
        soloud.setPause(newHandle, false);
        // Start the output device off the UI thread now that the bus is live.
        resumeEngine();
    }

    handle = newHandle;
    return noError;
}

int Player::busSetChannels(unsigned int busId, unsigned int channels)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return -1; // bus not found
    BusData &busData = it->second;
    const SoLoud::result res = busData.bus.setChannels(channels);
    // The visualization stores every channel of the bus: restart it for the
    // new count, with the same settings. That fails if the selected channel
    // is gone, which disables it.
    if (res == SoLoud::SO_NO_ERROR && busData.analyzer &&
        busData.analyzer->isVisualizationEnabled())
    {
        Analyzer &analyzer = *busData.analyzer;
        if (analyzer.setVisualizationEnabled(
                true, analyzer.windowSize(), analyzer.kind(),
                analyzer.channelSelection(),
                static_cast<int>(channels)) != noError)
            busData.releaseAnalyzer();
    }
    return static_cast<int>(res);
}

PlayerErrors Player::busSetVisualizationEnabled(unsigned int busId,
                                                bool enabled, int windowSize,
                                                VisualizationKind kind,
                                                int channel)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return busIdNotFound;
    BusData &busData = it->second;

    if (!enabled)
    {
        busData.releaseAnalyzer();
        return noError;
    }

    if (!busData.analyzer)
    {
        // How far ahead of the playhead a bus is mixed: the render-ahead
        // ring, or one mix buffer without it.
        const unsigned int ahead =
            soloud.isRenderAheadEnabled()
                ? soloud.mRenderRing.getCapacity() + soloud.mBufferSize
                : soloud.mBufferSize;
        busData.analyzer = std::make_unique<Analyzer>(
            static_cast<int32_t>(busId), ahead);
        if (busData.hasFftSmoothing)
            busData.analyzer->setOwnSmoothing(busData.fftDecay,
                                              busData.fftAttack);
    }
    const PlayerErrors error = busData.analyzer->setVisualizationEnabled(
        true, windowSize, kind, channel,
        static_cast<int>(busData.bus.mChannels));
    if (error != noError)
    {
        // Invalid settings leave a running visualization as it was.
        if (!busData.analyzer->isVisualizationEnabled())
            busData.releaseAnalyzer();
        return error;
    }
    busData.bus.setAudioTap(busData.analyzer.get());
    return noError;
}

void Player::busSetFftSmoothing(unsigned int busId, float decay, float attack)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return;
    BusData &busData = it->second;
    busData.hasFftSmoothing = true;
    busData.fftDecay = decay;
    busData.fftAttack = attack;
    if (busData.analyzer)
        busData.analyzer->setOwnSmoothing(decay, attack);
}

void Player::busResetFftSmoothing(unsigned int busId)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return;
    BusData &busData = it->second;
    busData.hasFftSmoothing = false;
    if (busData.analyzer)
        busData.analyzer->clearOwnSmoothing();
}

bool Player::busIsVisualizationEnabled(unsigned int busId)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return false;
    return it->second.analyzer &&
           it->second.analyzer->isVisualizationEnabled();
}

float Player::busGetApproximateVolume(unsigned int busId,
                                      unsigned int channel)
{
    auto it = busMap.find(busId);
    if (it == busMap.end() || !it->second.analyzer)
        return 0.0f;
    return it->second.analyzer->getChannelPeak(static_cast<int>(channel));
}

void Player::busAnnexSound(unsigned int busId, unsigned int voiceHandle)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return;
    it->second.bus.annexSound(voiceHandle);
}

unsigned int Player::busGetActiveVoiceCount(unsigned int busId)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return 0;
    unsigned int ret = it->second.bus.getActiveVoiceCount();
    return ret;
}

BusData *Player::findBusData(unsigned int busId)
{
    auto it = busMap.find(busId);
    if (it == busMap.end())
        return nullptr;
    return &it->second;
}
