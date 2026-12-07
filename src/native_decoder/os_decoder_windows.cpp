#if defined(_WIN32) || defined(_WIN64)

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "native_audio_decoder.h"
#include "media_foundation_windows.h"
#include "../audiobuffer/aac_stream_decoder.h"
#include "../native_stream/m4a_gapless.h"
#include <shlwapi.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <new>
#include <vector>
#include <string>
#include <fstream>

// mfplat and mfreadwrite are not linked: see media_foundation_windows.h.
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "shlwapi.lib")

namespace {

/// The result of a decode on a system without Media Foundation.
DecodedAudioData mediaFoundationMissing() {
    DecodedAudioData result;
    result.errorMessage = mediaFoundationMissingMessage();
    result.formatNotSupported = true;
    return result;
}

struct MFInitScope {
    const MediaFoundation *mf = mediaFoundation();
    bool comInitialized = false;
    bool initialized = false;
    MFInitScope() {
        if (!mf) return;
        HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            comInitialized = true;
        }
        if (comInitialized || hr == RPC_E_CHANGED_MODE) {
            hr = mf->Startup(MF_VERSION, MFSTARTUP_FULL);
            initialized = SUCCEEDED(hr);
        }
    }
    ~MFInitScope() {
        if (initialized) {
            mf->Shutdown();
        }
        if (comInitialized) {
            CoUninitialize();
        }
    }
};

DecodedAudioData decodeFromReader(const MediaFoundation *mf, IMFSourceReader *pReader) {
    DecodedAudioData result;
    if (!mf || !pReader) {
        result.errorMessage = "Invalid IMFSourceReader";
        return result;
    }

    // Configure reader to select only the first audio stream
    HRESULT hr = pReader->SetStreamSelection(MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = pReader->SetStreamSelection(MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) {
        result.errorMessage = "Failed to select first audio stream";
        return result;
    }

    // Request uncompressed 32-bit floating-point PCM
    IMFMediaType *pPartialType = nullptr;
    hr = mf->CreateMediaType(&pPartialType);
    if (FAILED(hr)) {
        result.errorMessage = "Failed to create partial media type";
        return result;
    }

    pPartialType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
    pPartialType->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_Float);
    pPartialType->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 32);

    hr = pReader->SetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, nullptr, pPartialType);
    pPartialType->Release();
    if (FAILED(hr)) {
        result.errorMessage = "Failed to set audio output media type to Float32";
        return result;
    }

    // Query the actual negotiated audio parameters
    IMFMediaType *pActualType = nullptr;
    hr = pReader->GetCurrentMediaType(MF_SOURCE_READER_FIRST_AUDIO_STREAM, &pActualType);
    if (FAILED(hr)) {
        result.errorMessage = "Failed to get negotiated media type";
        return result;
    }

    UINT32 channels = 2;
    UINT32 sampleRate = 44100;
    pActualType->GetUINT32(MF_MT_AUDIO_NUM_CHANNELS, &channels);
    pActualType->GetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, &sampleRate);
    pActualType->Release();

    if (channels == 0) channels = 2;
    if (sampleRate == 0) sampleRate = 44100;

    std::vector<float> interleavedBuffer;

    while (true) {
        DWORD flags = 0;
        IMFSample *pSample = nullptr;
        LONGLONG timestamp = 0;

        hr = pReader->ReadSample(MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, nullptr, &flags, &timestamp, &pSample);
        if (FAILED(hr)) {
            result.errorMessage = "Error reading sample from Media Foundation";
            return result;
        }

        if (flags & MF_SOURCE_READERF_ERROR) {
            if (pSample) pSample->Release();
            result.errorMessage = "Media Foundation reader encountered a decode error";
            return result;
        }

        if (pSample) {
            IMFMediaBuffer *pBuffer = nullptr;
            hr = pSample->ConvertToContiguousBuffer(&pBuffer);
            if (SUCCEEDED(hr)) {
                BYTE *pAudioData = nullptr;
                DWORD currentLength = 0;
                hr = pBuffer->Lock(&pAudioData, nullptr, &currentLength);
                if (SUCCEEDED(hr)) {
                    size_t floatCount = currentLength / sizeof(float);
                    const float *srcFloats = reinterpret_cast<const float *>(pAudioData);
                    interleavedBuffer.insert(interleavedBuffer.end(), srcFloats, srcFloats + floatCount);
                    pBuffer->Unlock();
                }
                pBuffer->Release();
            }
            pSample->Release();
        }

        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            break;
        }
    }

    size_t totalFrames = interleavedBuffer.size() / channels;
    if (totalFrames == 0) {
        result.errorMessage = "No audio frames decoded";
        return result;
    }

    float *planarBuffer = new (std::nothrow) float[totalFrames * channels];
    if (!planarBuffer) {
        result.errorMessage = "Out of memory allocating planar buffer";
        return result;
    }

    NativeAudioDecoder::interleavedToPlanar(interleavedBuffer.data(), planarBuffer, totalFrames, channels);

    result.samples = planarBuffer;
    result.sampleCount = totalFrames;
    result.channels = channels;
    result.sampleRate = static_cast<float>(sampleRate);
    result.success = true;
    return result;
}

DecodedAudioData decodeElementaryStream(const unsigned char *bytes, size_t length, DetectedType type) {
    DecodedAudioData result;
    AACDecoderWrapper wrapper(type);
    if (!wrapper.initializeDecoder(0, 0)) {
        result.errorMessage = "Failed to initialize elementary stream decoder on Windows";
        return result;
    }

    std::vector<unsigned char> buffer(bytes, bytes + length);
    int sampleRate = 0;
    int channels = 0;

    std::vector<float> allSamples;
    while (!buffer.empty()) {
        size_t prevSize = buffer.size();
        auto [samples, err] = wrapper.decode(buffer, &sampleRate, &channels, 0);
        if (!samples.empty()) {
            allSamples.insert(allSamples.end(), samples.begin(), samples.end());
        }
        if (buffer.size() == prevSize) {
            break;
        }
        if (err != DecoderError::NoError && samples.empty()) {
            break;
        }
    }

    wrapper.setDataEnded();
    while (wrapper.hasPendingData()) {
        std::vector<unsigned char> emptyBuf;
        auto [samples, err] = wrapper.decode(emptyBuf, &sampleRate, &channels, 0);
        if (!samples.empty()) {
            allSamples.insert(allSamples.end(), samples.begin(), samples.end());
        } else {
            break;
        }
    }

    if (channels <= 0) channels = 2;
    if (sampleRate <= 0) sampleRate = 44100;

    size_t totalFrames = allSamples.size() / channels;
    if (totalFrames == 0) {
        result.errorMessage = "No audio frames decoded from elementary stream";
        return result;
    }

    float *planarBuffer = new (std::nothrow) float[totalFrames * channels];
    if (!planarBuffer) {
        result.errorMessage = "Out of memory allocating planar buffer";
        return result;
    }

    NativeAudioDecoder::interleavedToPlanar(allSamples.data(), planarBuffer, totalFrames, channels);

    result.samples = planarBuffer;
    result.sampleCount = totalFrames;
    result.channels = static_cast<unsigned int>(channels);
    result.sampleRate = static_cast<float>(sampleRate);
    result.success = true;
    return result;
}

/// Media Foundation's MPEG-4 source returns every decoded AAC frame: the
/// encoder delay (edit list or iTunSMPB) and the end padding stay in. Trim
/// them as the other platforms do. When the output is already shorter than
/// delay + valid length, the delay was dropped already and only the length
/// is bounded.
void applyM4aGapless(DecodedAudioData &d, const M4aGaplessInfo &info) {
    if (!d.success || !d.samples || d.sampleCount == 0 || d.channels == 0) return;
    uint64_t delay = 0, valid = 0;
    if (!info.resolve(static_cast<double>(d.sampleRate), delay, valid) || valid == 0) return;
    const uint64_t total = d.sampleCount;
    const uint64_t start = total >= delay + valid ? delay : 0;
    const uint64_t count = std::min<uint64_t>(valid, total - start);
    if (start == 0 && count == total) return;
    float *trimmed = new (std::nothrow) float[static_cast<size_t>(count) * d.channels];
    if (!trimmed) return;
    for (unsigned int c = 0; c < d.channels; ++c)
        std::memcpy(trimmed + c * count, d.samples + c * total + start, static_cast<size_t>(count) * sizeof(float));
    delete[] d.samples;
    d.samples = trimmed;
    d.sampleCount = static_cast<size_t>(count);
}

/// [applyM4aGapless] for an MP4 file on disk (wide path, also \\?\).
void trimM4aFile(DecodedAudioData &d, const wchar_t *path) {
    if (!d.success) return;
    FILE *f = _wfopen(path, L"rb");
    if (!f) return;
    unsigned char head[12] = {0};
    const size_t n = fread(head, 1, sizeof(head), f);
    M4aGaplessInfo info;
    const bool ok = NativeAudioDecoder::isM4aOrMp4(head, n) && parseM4aGapless(f, info);
    fclose(f);
    if (ok) applyM4aGapless(d, info);
}

} // anonymous namespace

DecodedAudioData NativeAudioDecoder::decodeFile(const char *filePath) {
    DecodedAudioData result;
    if (!filePath || std::strlen(filePath) == 0) {
        result.errorMessage = "Empty file path";
        return result;
    }

    int wideLen = MultiByteToWideChar(CP_UTF8, 0, filePath, -1, nullptr, 0);
    if (wideLen <= 0) {
        result.errorMessage = "Invalid UTF-8 file path";
        return result;
    }
    if (!mediaFoundation()) return mediaFoundationMissing();

    std::vector<wchar_t> wPath(wideLen);
    MultiByteToWideChar(CP_UTF8, 0, filePath, -1, wPath.data(), wideLen);

    // Check if the file is a raw AC-3 or E-AC-3 elementary stream (which IMFSourceReader has no ByteStreamHandler for)
    std::ifstream file(wPath.data(), std::ios::binary);
    if (file.is_open()) {
        unsigned char header[128] = {0};
        file.read(reinterpret_cast<char*>(header), sizeof(header));
        const size_t bytesRead = file.gcount() > 0 ? static_cast<size_t>(file.gcount()) : 0;
        file.seekg(0, std::ios::beg);

        if (bytesRead >= 6 && !NativeAudioDecoder::isM4aOrMp4(header, bytesRead)) {
            size_t id3Skip = NativeAudioDecoder::skipId3Header(header, bytesRead);
            const unsigned char *payload = header + id3Skip;
            const size_t payloadLen = bytesRead - id3Skip;
            if (!NativeAudioDecoder::isAacAdts(payload, payloadLen)) {
                int syncIdx = NativeAudioDecoder::findAc3Syncword(payload, payloadLen);
                if (syncIdx >= 0 && static_cast<size_t>(syncIdx) + 6 <= payloadLen) {
                    std::vector<unsigned char> fileData((std::istreambuf_iterator<char>(file)),
                                                         std::istreambuf_iterator<char>());
                    DetectedType type = NativeAudioDecoder::isEac3(payload + syncIdx, payloadLen - syncIdx)
                                            ? DetectedType::BUFFER_EAC3
                                            : DetectedType::BUFFER_AC3;
                    return decodeElementaryStream(fileData.data(), fileData.size(), type);
                }
            }
        }
    }

    MFInitScope mfScope;
    if (!mfScope.initialized) {
        result.errorMessage = "Failed to initialize Media Foundation";
        return result;
    }

    IMFSourceReader *pReader = nullptr;
    HRESULT hr = mfScope.mf->CreateSourceReaderFromURL(wPath.data(), nullptr, &pReader);
    if ((FAILED(hr) || !pReader) && wcsncmp(wPath.data(), L"\\\\?\\", 4) == 0) {
        // Media Foundation treats the argument as a URL and does not accept
        // the \\?\ (long path) prefix: decode a copy under a short temporary
        // path with the same extension.
        wchar_t tempPath[MAX_PATH];
        wchar_t tempFile[MAX_PATH];
        if (GetTempPathW(MAX_PATH, tempPath) > 0 && GetTempFileNameW(tempPath, L"sld", 0, tempFile) > 0) {
            const wchar_t *dot = wcsrchr(wPath.data(), L'.');
            const wchar_t *sep = wcsrchr(wPath.data(), L'\\');
            std::wstring copy = tempFile;
            if (dot && (!sep || dot > sep)) copy += dot;
            DeleteFileW(tempFile);
            if (CopyFileW(wPath.data(), copy.c_str(), FALSE)) {
                pReader = nullptr;
                hr = mfScope.mf->CreateSourceReaderFromURL(copy.c_str(), nullptr, &pReader);
                if (SUCCEEDED(hr) && pReader) {
                    result = decodeFromReader(mfScope.mf, pReader);
                    pReader->Release();
                    trimM4aFile(result, wPath.data());
                }
                DeleteFileW(copy.c_str());
                if (SUCCEEDED(hr)) return result;
            }
        }
    }
    if (FAILED(hr) || !pReader) {
        result.errorMessage = "MFCreateSourceReaderFromURL failed with HRESULT: " + std::to_string(hr);
        return result;
    }

    result = decodeFromReader(mfScope.mf, pReader);
    pReader->Release();
    trimM4aFile(result, wPath.data());
    return result;
}

DecodedAudioData NativeAudioDecoder::decodeMemory(const unsigned char *bytes, size_t length) {
    DecodedAudioData result;
    if (!bytes || length == 0) {
        result.errorMessage = "Empty memory buffer";
        return result;
    }
    if (!mediaFoundation()) return mediaFoundationMissing();

    const bool isM4a = NativeAudioDecoder::isM4aOrMp4(bytes, length);
    const size_t id3Skip = NativeAudioDecoder::skipId3Header(bytes, length);
    const unsigned char *payload = bytes + id3Skip;
    const size_t payloadLen = length - id3Skip;
    const bool isAdts = NativeAudioDecoder::isAacAdts(payload, payloadLen);

    // Raw AC-3 and E-AC-3 elementary streams lack a Media Foundation container ByteStreamHandler.
    // Decode them via the Windows MFT stream decoder. Check M4A/MP4 and AAC ADTS first because
    // compressed AAC payload data can naturally contain 0x0B77.
    if (!isM4a && !isAdts) {
        int syncIdx = NativeAudioDecoder::findAc3Syncword(payload, payloadLen);
        if (syncIdx >= 0 && static_cast<size_t>(syncIdx) + 6 <= payloadLen) {
            const unsigned char *h = payload + syncIdx;
            size_t rem = payloadLen - syncIdx;
            if (NativeAudioDecoder::isEac3(h, rem)) {
                return decodeElementaryStream(bytes, length, DetectedType::BUFFER_EAC3);
            } else if (NativeAudioDecoder::isAc3(h, rem)) {
                return decodeElementaryStream(bytes, length, DetectedType::BUFFER_AC3);
            }
        }
    }

    MFInitScope mfScope;
    if (!mfScope.initialized) {
        result.errorMessage = "Failed to initialize Media Foundation";
        return result;
    }

    IStream *pStream = SHCreateMemStream(reinterpret_cast<const BYTE *>(bytes), static_cast<UINT>(length));
    if (!pStream) {
        result.errorMessage = "SHCreateMemStream failed";
        return result;
    }

    IMFByteStream *pByteStream = nullptr;
    HRESULT hr = mfScope.mf->CreateMFByteStreamOnStream(pStream, &pByteStream);
    pStream->Release();

    if (FAILED(hr) || !pByteStream) {
        result.errorMessage = "MFCreateMFByteStreamOnStream failed: " + std::to_string(hr);
        return result;
    }

    // Set byte stream attributes so Media Foundation can resolve MP4 / M4A / AAC container handlers
    IMFAttributes *pAttributes = nullptr;
    if (SUCCEEDED(pByteStream->QueryInterface(IID_PPV_ARGS(&pAttributes))) && pAttributes) {
        if (isM4a) {
            pAttributes->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"audio/mp4");
            pAttributes->SetString(MF_BYTESTREAM_ORIGIN_NAME, L"audio.m4a");
        } else if (isAdts) {
            pAttributes->SetString(MF_BYTESTREAM_CONTENT_TYPE, L"audio/aac");
            pAttributes->SetString(MF_BYTESTREAM_ORIGIN_NAME, L"audio.aac");
        }
        pAttributes->Release();
    }

    IMFSourceReader *pReader = nullptr;
    hr = mfScope.mf->CreateSourceReaderFromByteStream(pByteStream, nullptr, &pReader);
    pByteStream->Release();

    if (FAILED(hr) || !pReader) {
        // Fallback: write to temporary file with appropriate extension in %TEMP%
        wchar_t tempPath[MAX_PATH];
        wchar_t tempFile[MAX_PATH];
        if (GetTempPathW(MAX_PATH, tempPath) > 0 && GetTempFileNameW(tempPath, L"sld", 0, tempFile) > 0) {
            const wchar_t *ext = isAdts ? L".aac" : L".m4a";
            std::wstring customTempFile = std::wstring(tempFile) + ext;
            const bool moved = (MoveFileW(tempFile, customTempFile.c_str()) != 0);
            const std::wstring &targetTempFile = moved ? customTempFile : std::wstring(tempFile);

            FILE *fp = _wfopen(targetTempFile.c_str(), L"wb");
            if (fp) {
                const size_t written = fwrite(bytes, 1, length, fp);
                fclose(fp);

                if (written == length) {
                    int utf8Len = WideCharToMultiByte(CP_UTF8, 0, targetTempFile.c_str(), -1, nullptr, 0, nullptr, nullptr);
                    if (utf8Len > 0) {
                        std::vector<char> utf8Path(utf8Len);
                        WideCharToMultiByte(CP_UTF8, 0, targetTempFile.c_str(), -1, utf8Path.data(), utf8Len, nullptr, nullptr);
                        result = decodeFile(utf8Path.data());
                    }
                }
                DeleteFileW(targetTempFile.c_str());
                return result;
            }
            DeleteFileW(targetTempFile.c_str());
        }

        result.errorMessage = "MFCreateSourceReaderFromByteStream failed: " + std::to_string(hr);
        return result;
    }

    result = decodeFromReader(mfScope.mf, pReader);
    pReader->Release();
    if (isM4a) {
        M4aGaplessInfo info;
        if (parseM4aGaplessMemory(bytes, length, info)) applyM4aGapless(result, info);
    }
    return result;
}

#endif // defined(_WIN32) || defined(_WIN64)
