#include "stream_decoder.h"
#include "mp3_stream_decoder.h"
#include "wav_stream_decoder.h"
#include "aac_stream_decoder.h"
#if !defined(NO_XIPH_LIBS)
#   include "opus_stream_decoder.h"
#   include "vorbis_stream_decoder.h"
#   include "flac_stream_decoder.h"
#   include "ogg_flac_stream_decoder.h"
#endif
#include "../native_decoder/native_audio_decoder.h"
#include "icy_metadata.h"
#include <cstring>

void StreamDecoder::setBufferIcyMetaInt(int icyMetaInt) {
    mIcyMetaInt = icyMetaInt;
    if (mWrapper) {
        if (mWrapper->detectedType == DetectedType::BUFFER_MP3_STREAM || mWrapper->detectedType == DetectedType::BUFFER_MP3_WITH_ID3) {
            static_cast<MP3DecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
        } else if (mWrapper->detectedType == DetectedType::BUFFER_AAC) {
            static_cast<AACDecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
        }
#if !defined(NO_XIPH_LIBS)
        else if (mWrapper->detectedType == DetectedType::BUFFER_FLAC) {
            static_cast<FlacDecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
        } else if (mWrapper->detectedType == DetectedType::BUFFER_OGG_FLAC) {
            static_cast<OggFlacDecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
        }
#endif
    }
}

// Helper to get the total size of all consecutive ID3v2 tags. Returns 0 if none.
// [incomplete] is set when the buffer ends inside a tag (or inside the header
// of one): the tags' size is then not known yet and the caller must wait.
static size_t getID3TagSize(const std::vector<unsigned char>& buffer,
                            bool* incomplete = nullptr) {
    if (incomplete) *incomplete = false;
    size_t offset = 0;
    while (offset < buffer.size()) {
        const size_t left = buffer.size() - offset;
        if (memcmp(buffer.data() + offset, "ID3", left < 3 ? left : 3) != 0)
            break;
        if (left < 10) {
            // The start of a tag header ("ID3" or a prefix of it).
            if (incomplete) *incomplete = true;
            break;
        }
        const unsigned char* h = buffer.data() + offset;
        // A real ID3v2 header: version bytes below 0xFF, synchsafe size.
        if (h[3] == 0xFF || h[4] == 0xFF ||
            ((h[6] | h[7] | h[8] | h[9]) & 0x80) != 0)
            break;
        uint32_t size = ((h[6] & 0x7f) << 21) |
                       ((h[7] & 0x7f) << 14) |
                       ((h[8] & 0x7f) << 7) |
                       (h[9] & 0x7f);
        size_t total = 10 + size;
        if ((h[5] & 0x10) != 0) {
            total += 10;
        }
        if (total > left) {
            if (incomplete) *incomplete = true;
            break;
        }
        offset += total;
    }
    return offset;
}

// True when the buffer starts with an MPEG audio frame header, but is too
// short to hold that frame and the next header: checkForValidFrames() cannot
// confirm such a frame yet. A free-format header (no frame size) waits for
// up to 4 KB, like BufferStream's first delivery.
static bool isPartialMpegFrame(const std::vector<unsigned char>& buffer) {
    if (buffer.size() < 4) return false;
    const unsigned char* h = buffer.data();
    size_t frameBytes = MP3DecoderWrapper::mpegFrameBytes(h);
    if (frameBytes == 0) {
        const bool freeFormat = h[0] == 0xFF && (h[1] & 0xE0) == 0xE0 &&
                                ((h[1] >> 3) & 3) != 1 && ((h[1] >> 1) & 3) != 0 &&
                                (h[2] >> 4) == 0 && ((h[2] >> 2) & 3) != 3;
        if (!freeFormat) return false;
        frameBytes = 4096;
    }
    return buffer.size() < frameBytes + 4;
}

DetectedType StreamDecoder::detectAudioFormat(const std::vector<unsigned char>& inBuffer) {
    std::vector<unsigned char> cleanBuffer;
    const std::vector<unsigned char>* pBuffer = &inBuffer;
    if (mIcyMetaInt > 0 && inBuffer.size() > static_cast<size_t>(mIcyMetaInt)) {
        IcyStripState tempIcy{};
        stripIcyMetadataEx(inBuffer, mIcyMetaInt, tempIcy, cleanBuffer,
                           [](const std::string&, const std::string&) {});
        if (!cleanBuffer.empty()) {
            pBuffer = &cleanBuffer;
        }
    }
    const std::vector<unsigned char>& buffer = *pBuffer;
    size_t size = buffer.size();
    if (size < 4) return DetectedType::BUFFER_NO_ENOUGH_DATA;
    
    // --- Detect OGG, OPUS and VORBIS containers ---
    else if (size >= 4 && std::memcmp(buffer.data(), "OggS", 4) == 0) {
        // Scan through multiple Ogg pages to find the format
        size_t scan_offset = 0;
        
        while (scan_offset + 27 < size) {  // 27 is minimum Ogg page header size
            // Check for Ogg page signature
            if (std::memcmp(buffer.data() + scan_offset, "OggS", 4) != 0) {
                scan_offset++;
                continue;
            }
            
            // Get segment count for this page
            uint8_t seg_count = buffer[scan_offset + 26];
            size_t page_offset = scan_offset + 27;  // Start of segment table
            
            // Check if we have enough data to read segment table
            if (page_offset + seg_count >= size) {
                return DetectedType::BUFFER_NO_ENOUGH_DATA;
            }
            
            // Calculate payload size for this page
            size_t payload_size = 0;
            for (int i = 0; i < seg_count; i++) {
                payload_size += buffer[page_offset + i];
            }
            
            // Move to payload start
            size_t payload_offset = page_offset + seg_count;
            
            // Check if we have enough data for the payload
            if (payload_offset + payload_size > size) {
                return DetectedType::BUFFER_NO_ENOUGH_DATA;
            }
            
            // Check for Opus in this page
            if (payload_size >= 8 && 
                std::memcmp(buffer.data() + payload_offset, "OpusHead", 8) == 0) {
                return DetectedType::BUFFER_OGG_OPUS;
            }

            // Check for FLAC in this page
            if (payload_size >= 13 &&
                buffer[payload_offset] == 0x7F &&
                std::memcmp(buffer.data() + payload_offset + 1, "FLAC", 4) == 0 &&
                std::memcmp(buffer.data() + payload_offset + 9, "fLaC", 4) == 0) {
                return DetectedType::BUFFER_OGG_FLAC;
            }
            
            // Check for Vorbis in this page
            // Look through the entire payload for the Vorbis pattern.
            // The loop bound stays unsigned-safe for payloads shorter than
            // the 7-byte pattern.
            for (size_t i = 0; i + 7 <= payload_size; i++) {
                if (buffer[payload_offset + i] == 0x01 && 
                    std::memcmp(buffer.data() + payload_offset + i + 1, "vorbis", 6) == 0) {
                    return DetectedType::BUFFER_OGG_VORBIS;
                }
            }
            
            // Move to next potential page
            scan_offset = payload_offset + payload_size;
        }

        // The data ends with the start of a page whose header is not complete
        // yet (fewer than 28 bytes): wait for it.
        if (scan_offset < size) {
            const size_t left = size - scan_offset;
            if (std::memcmp(buffer.data() + scan_offset, "OggS", left < 4 ? left : 4) == 0)
                return DetectedType::BUFFER_NO_ENOUGH_DATA;
        }

        // If we've checked all available data and found nothing, consider it unknown
        return DetectedType::BUFFER_UNKNOWN;
    }

    // --- Detect FLAC ---
    else if (size >= 4 && std::memcmp(buffer.data(), "fLaC", 4) == 0) {
        return DetectedType::BUFFER_FLAC;
    }
    
    // --- Detect WAV ---
    else if (WavDecoderWrapper::checkForValidWavHeader(buffer)) {
        return DetectedType::BUFFER_WAV;
    }

    // --- Detect ID3 (MP3 or AAC) ---
    // A tag that is not complete yet: its size, and what follows it, are not
    // known. Probing the tag bytes (cover art...) as audio could match
    // another format, so wait for the whole tag.
    bool id3Incomplete = false;
    const size_t id3Size = getID3TagSize(buffer, &id3Incomplete);
    if (id3Incomplete) {
        return DetectedType::BUFFER_NO_ENOUGH_DATA;
    }
    if (id3Size != 0) {
        if (size < id3Size + 4) {
            return DetectedType::BUFFER_NO_ENOUGH_DATA;
        }
        const unsigned char *payload = buffer.data() + id3Size;
        size_t payloadSize = size - id3Size;
        std::vector<unsigned char> payloadVec(payload, payload + payloadSize);

        // An ID3 tag can precede an AAC stream (e.g. HLS or radio) or an MP3 stream.
        // Check if AAC ADTS frames start right after the ID3 tag.
        if (AACDecoderWrapper::checkForValidFrames(payloadVec)) {
            return DetectedType::BUFFER_AAC;
        }

        // Check for valid MP3 frames
        if (MP3DecoderWrapper::checkForValidFrames(buffer) ||
            MP3DecoderWrapper::checkForValidFrames(payloadVec)) {
            return DetectedType::BUFFER_MP3_WITH_ID3;
        }

        // If we don't have enough payload data to confirm yet, wait for more data
        if (payloadSize < 512) {
            return DetectedType::BUFFER_NO_ENOUGH_DATA;
        }

        return DetectedType::BUFFER_MP3_WITH_ID3; // Default for ID3
    } 
    else if (MP3DecoderWrapper::checkForValidFrames(buffer)) {
        return DetectedType::BUFFER_MP3_STREAM;
    }

    // An MPEG audio frame header whose frame is not complete yet: wait.
    else if (isPartialMpegFrame(buffer)) {
        return DetectedType::BUFFER_NO_ENOUGH_DATA;
    }

    // --- Detect M4A / MP4 ---
    else if (NativeAudioDecoder::isM4aOrMp4(buffer.data(), size)) {
        return DetectedType::BUFFER_M4A;
    }

    // --- Detect AAC ADTS ---
    else if (AACDecoderWrapper::checkForValidFrames(buffer)) {
        return DetectedType::BUFFER_AAC;
    }

    // --- Detect AC-3 / E-AC-3 ---
    else if (NativeAudioDecoder::isAc3OrEac3(buffer.data(), size) ||
             AACDecoderWrapper::checkForValidAc3Frames(buffer)) {
        int syncIdx = NativeAudioDecoder::findAc3Syncword(buffer.data(), size);
        if (syncIdx >= 0) {
            if (NativeAudioDecoder::isEac3(buffer.data() + syncIdx, size - syncIdx)) {
                return DetectedType::BUFFER_EAC3;
            }
            return DetectedType::BUFFER_AC3;
        }
        if (NativeAudioDecoder::isEac3(buffer.data(), size)) {
            return DetectedType::BUFFER_EAC3;
        }
        return DetectedType::BUFFER_AC3;
    }

    return DetectedType::BUFFER_UNKNOWN;
}

std::pair<std::vector<float>, DecoderError> StreamDecoder::decode(
    std::vector<unsigned char>& buffer,
    int* samplerate,
    int* channels,
    TrackChangeCallback metadataChangeCallback,
    size_t maxOutputSamples)
{

    if (!isFormatDetected) {
        DetectedType detectedType = detectAudioFormat(buffer);
        if (detectedType == DetectedType::BUFFER_NO_ENOUGH_DATA)
            return {{}, DecoderError::NoError};

        if (detectedType == DetectedType::BUFFER_UNKNOWN) {
            return {{}, DecoderError::FormatNotSupported};
        }
        
        if (detectedType == DetectedType::BUFFER_OGG_OPUS
            || detectedType == DetectedType::BUFFER_OGG_VORBIS
            || detectedType == DetectedType::BUFFER_OGG_FLAC
            || detectedType == DetectedType::BUFFER_FLAC) {
            #if defined(NO_XIPH_LIBS)
                return {{}, DecoderError::NoXiphLibs};
            #else
                if (detectedType == DetectedType::BUFFER_OGG_VORBIS) {
                    mWrapper = std::make_unique<VorbisDecoderWrapper>();
                    isFormatDetected = static_cast<VorbisDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
                    if (!isFormatDetected) {
                        return {{}, DecoderError::FailedToCreateDecoder};
                    }
                } else if (detectedType == DetectedType::BUFFER_OGG_FLAC) {
                    mWrapper = std::make_unique<OggFlacDecoderWrapper>();
                    isFormatDetected = static_cast<OggFlacDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
                    if (!isFormatDetected) {
                        return {{}, DecoderError::FailedToCreateDecoder};
                    }
                    static_cast<OggFlacDecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
                } else if (detectedType == DetectedType::BUFFER_FLAC) {
                    mWrapper = std::make_unique<FlacDecoderWrapper>();
                    isFormatDetected = static_cast<FlacDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
                    if (!isFormatDetected) {
                        return {{}, DecoderError::FailedToCreateDecoder};
                    }
                    static_cast<FlacDecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
                } else {
                    mWrapper = std::make_unique<OpusDecoderWrapper>();
                    isFormatDetected = static_cast<OpusDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
                    if (!isFormatDetected) {
                        return {{}, DecoderError::FailedToCreateDecoder};
                    }
                }
            #endif
        } else if (detectedType == DetectedType::BUFFER_MP3_WITH_ID3 || detectedType == DetectedType::BUFFER_MP3_STREAM) {
            mWrapper = std::make_unique<MP3DecoderWrapper>();
            isFormatDetected = static_cast<MP3DecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
            if (!isFormatDetected) {
                return {{}, DecoderError::FailedToCreateDecoder};
            }
            static_cast<MP3DecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
        } else if (detectedType == DetectedType::BUFFER_WAV) {
            mWrapper = std::make_unique<WavDecoderWrapper>();
            isFormatDetected = static_cast<WavDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
            if (!isFormatDetected) {
                return {{}, DecoderError::FailedToCreateDecoder};
            }
        } else if (detectedType == DetectedType::BUFFER_AAC) {
            mWrapper = std::make_unique<AACDecoderWrapper>(DetectedType::BUFFER_AAC);
            mWrapper->setSoundHash(mSoundHash);
            isFormatDetected = static_cast<AACDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
            if (!isFormatDetected) {
                fprintf(stderr, "[flutter_soloud] Failed to initialize AAC stream decoder (not supported or invalid format).\n");
                return {{}, DecoderError::FormatNotSupported};
            }
            static_cast<AACDecoderWrapper*>(mWrapper.get())->setIcyMetaInt(mIcyMetaInt);
        } else if (detectedType == DetectedType::BUFFER_AC3 || detectedType == DetectedType::BUFFER_EAC3) {
            mWrapper = std::make_unique<AACDecoderWrapper>(detectedType);
            mWrapper->setSoundHash(mSoundHash);
            isFormatDetected = static_cast<AACDecoderWrapper*>(mWrapper.get())->initializeDecoder(*samplerate, *channels);
            if (!isFormatDetected) {
                fprintf(stderr, "[flutter_soloud] Failed to initialize %s stream decoder (format not supported on this device).\n",
                        detectedType == DetectedType::BUFFER_AC3 ? "AC-3" : "E-AC-3");
                return {{}, DecoderError::FormatNotSupported};
            }
        } else if (detectedType == DetectedType::BUFFER_M4A) {
            AudioMetadata meta;
            meta.type = DetectedType::BUFFER_M4A;
            if (parseM4aMetadata(buffer.data(), buffer.size(), meta.m4aMetadata)) {
                if (metadataChangeCallback) {
                    metadataChangeCallback(meta);
                }
            }
            fprintf(stderr, "[flutter_soloud] MP4/M4A containers require random-access atom parsing and are not supported for chunk streaming. Use loadFile, loadAsset, or loadMem instead.\n");
            return {{}, DecoderError::FormatNotSupported};
        }

        // Safety guard: ensure wrapper exists and format was initialized
        if (!mWrapper || !isFormatDetected) {
            return {{}, DecoderError::FormatNotSupported};
        }

        if (metadataChangeCallback) {
            mWrapper->setTrackChangeCallback(metadataChangeCallback);
        }
        mWrapper->detectedType = detectedType;
        mWrapper->setTotalAudioSizeBytes(mTotalAudioSizeBytes);

        // Forward deferred end-of-stream signal. When total data is below the
        // 32 KB addData threshold, setDataEnded() is called before the wrapper
        // exists and the signal is stored in mDataEndedPending. Deliver it now.
        if (mDataEndedPending) {
            mWrapper->setDataEnded();
        }
    }
    
    if (mWrapper) {
        return mWrapper->decode(buffer, samplerate, channels, maxOutputSamples);
    }
    return {};
}

DetectedType StreamDecoder::getWrapperType()
{
    if (mWrapper)
        return mWrapper->detectedType;
    return DetectedType::BUFFER_UNKNOWN;
}

bool StreamDecoder::canSeekToTime(double seconds) const
{
    if (mWrapper)
        return mWrapper->canSeekToTime(seconds);
    return false;
}

uint64_t StreamDecoder::timeToByteOffset(double seconds)
{
    if (mWrapper)
        return mWrapper->timeToByteOffset(seconds);
    return 0;
}

double StreamDecoder::getDuration() const
{
    if (mWrapper)
        return mWrapper->getDuration();
    return -1.0;
}

int StreamDecoder::preSkip() const
{
    if (mWrapper)
        return mWrapper->preSkip();
    return 0;
}

int StreamDecoder::granuleSampleRate() const
{
    if (mWrapper)
        return mWrapper->granuleSampleRate();
    return 0;
}

double StreamDecoder::seekPreRoll() const
{
    if (mWrapper)
        return mWrapper->seekPreRoll();
    return 0.0;
}

void StreamDecoder::prepareForSeek(uint64_t targetSample, uint64_t byteOffset)
{
    if (mWrapper)
        mWrapper->prepareForSeek(targetSample, byteOffset);
}
