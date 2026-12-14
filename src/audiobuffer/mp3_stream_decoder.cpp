#include "id3_text.h"
#include "metadata_bounds.h"
#define DR_MP3_IMPLEMENTATION
#define DR_MP3_NO_STDIO
#define DR_MP3_FLOAT_OUTPUT
#include "../soloud/src/audiosource/wav/dr_mp3.h"

#include "../soloud_common.h"
#include "mp3_stream_decoder.h"
#include <algorithm>
#include <cmath>
#include <fstream>

size_t MP3DecoderWrapper::on_read(void *pUserData, void *pBufferOut,
                                  size_t bytesToRead) {
  MP3DecoderWrapper *decoder = (MP3DecoderWrapper *)pUserData;
  size_t bytes_remaining = decoder->audioData.size() - decoder->m_read_pos;
  size_t bytes_to_copy = MIN(bytesToRead, bytes_remaining);

  if (bytes_to_copy > 0) {
    memcpy(pBufferOut, decoder->audioData.data() + decoder->m_read_pos,
           bytes_to_copy);
    decoder->m_read_pos += bytes_to_copy;
  }

  return bytes_to_copy;
}

drmp3_bool32 MP3DecoderWrapper::on_seek(void *pUserData, int offset,
                                        drmp3_seek_origin origin) {
  // This is a streaming decoder, seeking is not practical.
  // However, dr_mp3 might use it internally for skipping tags, so here a basic
  // implementation.
  MP3DecoderWrapper *decoder = (MP3DecoderWrapper *)pUserData;
  size_t new_pos;

  if (origin == DRMP3_SEEK_SET) {
    new_pos = offset;
  } else { // DRMP3_SEEK_CUR
    new_pos = decoder->m_read_pos + offset;
  }

  if (new_pos > decoder->audioData.size()) {
    return DRMP3_FALSE; // out of bounds
  }

  decoder->m_read_pos = new_pos;
  return DRMP3_TRUE;
}

static std::string parseId3TextFrame(const unsigned char *data, size_t frameSize) {
  return id3TextToUtf8(data, frameSize);
}

void MP3DecoderWrapper::on_meta(void *pUserData,
                                const drmp3_metadata *pMetadata) {
  MP3DecoderWrapper *decoder = (MP3DecoderWrapper *)pUserData;

  if (decoder == nullptr) {
    return;
  }

  if (pMetadata->type == DRMP3_METADATA_TYPE_ID3V2 && !decoder->ID3TagsFound) {
    decoder->ID3TagsFound = true;

    const unsigned char *rawData = (const unsigned char *)pMetadata->pRawData;
    size_t totalTagSize = pMetadata->rawDataSize;

    if (totalTagSize < 20)
      return;

    size_t pos = 10; // Skip ID3v2 header

    // Skip the extended header (flag 0x40). Its size is a synchsafe integer
    // that counts the size field itself in ID3v2.4, and a plain big-endian
    // integer that does not in ID3v2.3.
    if ((rawData[5] & 0x40) != 0 && rawData[3] >= 3) {
      if (!metadataHasBytes(totalTagSize, pos, 4))
        return;
      uint64_t extSize;
      if (rawData[3] >= 4) {
        extSize = ((rawData[pos] & 0x7f) << 21) |
                  ((rawData[pos + 1] & 0x7f) << 14) |
                  ((rawData[pos + 2] & 0x7f) << 7) | (rawData[pos + 3] & 0x7f);
      } else {
        extSize = 4 + ((static_cast<uint64_t>(rawData[pos]) << 24) |
                       (static_cast<uint64_t>(rawData[pos + 1]) << 16) |
                       (static_cast<uint64_t>(rawData[pos + 2]) << 8) |
                       static_cast<uint64_t>(rawData[pos + 3]));
      }
      if (!metadataHasBytes(totalTagSize, pos, extSize))
        return;
      pos += static_cast<size_t>(extSize);
    }

    while (metadataHasBytes(totalTagSize, pos, 11)) {
      char frame_id[5] = {0};
      memcpy(frame_id, rawData + pos, 4);

      if (frame_id[0] == 0)
        break; // Padding or end of tags

      // Frame size is a synchsafe integer in ID3v2.4, a plain big-endian
      // integer in ID3v2.3 and earlier.
      uint32_t frame_size;
      if (rawData[3] >= 4) {
        frame_size = ((rawData[pos + 4] & 0x7f) << 21) |
                     ((rawData[pos + 5] & 0x7f) << 14) |
                     ((rawData[pos + 6] & 0x7f) << 7) |
                     (rawData[pos + 7] & 0x7f);
      } else {
        frame_size = (static_cast<uint32_t>(rawData[pos + 4]) << 24) |
                     (static_cast<uint32_t>(rawData[pos + 5]) << 16) |
                     (static_cast<uint32_t>(rawData[pos + 6]) << 8) |
                     static_cast<uint32_t>(rawData[pos + 7]);
      }

      pos += 10; // Move to frame content

      if (!metadataHasBytes(totalTagSize, pos, frame_size))
        break; // Malformed tag

      if (frame_id[0] == 'T') {      // Common text frames
        if (metadataHasBytes(totalTagSize, pos, frame_size)) {
          std::string value = parseId3TextFrame(rawData + pos, frame_size);

          if (strcmp(frame_id, "TIT2") == 0)
            decoder->mCachedMp3Metadata.title = value;
          else if (strcmp(frame_id, "TPE1") == 0)
            decoder->mCachedMp3Metadata.artist = value;
          else if (strcmp(frame_id, "TPE2") == 0)
            decoder->mCachedMp3Metadata.albumArtist = value;
          else if (strcmp(frame_id, "TALB") == 0)
            decoder->mCachedMp3Metadata.album = value;
          else if (strcmp(frame_id, "TYER") == 0 || strcmp(frame_id, "TDRC") == 0) {
            if (decoder->mCachedMp3Metadata.date.empty())
              decoder->mCachedMp3Metadata.date = value;
          }
          else if (strcmp(frame_id, "TCON") == 0)
            decoder->mCachedMp3Metadata.genre = value;
          else if (strcmp(frame_id, "TCOM") == 0)
            decoder->mCachedMp3Metadata.composer = value;
          else if (strcmp(frame_id, "TRCK") == 0)
            decoder->mCachedMp3Metadata.track = value;
          else if (strcmp(frame_id, "TPOS") == 0)
            decoder->mCachedMp3Metadata.disc = value;
        }
      } else if (strcmp(frame_id, "COMM") == 0) {
        // COMM frame: 1 byte encoding, 3 bytes language, short description, comment text
        if (frame_size > 4) {
          decoder->mCachedMp3Metadata.comment =
              id3CommentToUtf8(rawData + pos, frame_size);
        }
      }

      pos += frame_size;
    }
  }
}

MP3DecoderWrapper::MP3DecoderWrapper()
    : isInitialized(false), audioData({}), m_read_pos(0),
      m_audioDataBaseOffset(0), m_seekTableBaseOffset(0), m_id3Size(0),
      mIcyMetaInt(0), mIcy{}, ID3TagsFound(false),
      mDataEnded(false), mDrained(false), mTotalAudioSizeBytes(0),
      mCachedMp3Metadata{}, mMetadataEmitted(false) {}

MP3DecoderWrapper::~MP3DecoderWrapper() { cleanup(); }

void MP3DecoderWrapper::cleanup() {
  if (isInitialized) {
    drmp3_uninit(&decoder);
    isInitialized = false;
  }
  audioData.clear();
  mSeekPoints.clear();
  m_seekTableSampleRate = 0;
  mDuration = -1.0;
  mAfterSeek = false;
  m_read_pos = 0;
  m_audioDataBaseOffset = 0;
  m_seekTableBaseOffset = 0;
  m_id3Size = 0;
  mIcyMetaInt = 0;
  mIcy = IcyStripState{};
  ID3TagsFound = false;
  mDataEnded = false;
  mDrained = false;
  mFailedInitSize = 0;
  mInitAttempts = 0;
  mTotalAudioSizeBytes = 0;
  mCachedMp3Metadata = Mp3Metadata{};
  mMetadataEmitted = false;
}

void MP3DecoderWrapper::setDataEnded() {
  mDataEnded = true;
  if (!mMetadataEmitted && onTrackChange && isInitialized) {
    mMetadataEmitted = true;
    AudioMetadata meta;
    meta.type = detectedType;
    meta.mp3Metadata = mCachedMp3Metadata;
    onTrackChange(meta);
  }
}

void MP3DecoderWrapper::setIcyMetaInt(int icyMetaInt) {
  if (mIcyMetaInt == icyMetaInt) return;
  mIcyMetaInt = icyMetaInt;
}

void MP3DecoderWrapper::setTotalAudioSizeBytes(uint64_t size) {
  mTotalAudioSizeBytes = size;
}

std::pair<std::vector<float>, DecoderError>
MP3DecoderWrapper::decode(std::vector<unsigned char> &buffer, int *samplerate,
                          int *channels, size_t maxOutputSamples) {
  // For ICY streams, strip metadata first.
  if (mIcyMetaInt > 0 && !buffer.empty()) {
    std::vector<unsigned char> cleanAudio;
    stripIcyMetadataEx(buffer, mIcyMetaInt, mIcy, cleanAudio, [this](const std::string &title, const std::string &url) {
      if (isInitialized) {
        mCachedMp3Metadata.sampleRate = decoder.sampleRate;
        mCachedMp3Metadata.channels = decoder.channels;
        mCachedMp3Metadata.bitrate = static_cast<uint32_t>(estimateBitrateFromFirstFrame());
      }
      size_t dashPos = title.find(" - ");
      if (dashPos != std::string::npos) {
        mCachedMp3Metadata.artist = title.substr(0, dashPos);
        mCachedMp3Metadata.title = title.substr(dashPos + 3);
      } else {
        mCachedMp3Metadata.title = title;
      }
      mCachedMp3Metadata.streamUrl = url;
      if (onTrackChange) {
        AudioMetadata metadata;
        metadata.type = detectedType;
        metadata.mp3Metadata = mCachedMp3Metadata;
        onTrackChange(metadata);
      }
    });
    buffer = std::move(cleanAudio);
  }

  // Append all new (or remaining) data from the input buffer to the internal
  // audioData buffer.
  if (!buffer.empty()) {
    audioData.insert(audioData.end(), buffer.begin(), buffer.end());
    buffer.clear(); // Signal to the caller that we've consumed the buffer.
  }

  // Only return early if audioData is empty AND either
  // - decoder is not initialized (need data to init), OR
  // - mDataEnded is false (more data may come)
  // When mDataEnded is true and decoder is initialized, dr_mp3 may still have
  // data in its internal buffer that needs to be flushed.
  if (audioData.empty() && (!isInitialized || !mDataEnded)) {
    // No data and none will come: a decoder that never initialized is done.
    if (!isInitialized && mDataEnded)
      mDrained = true;
    return {{}, DecoderError::NoError};
  }

  // --- Decoder Initialization ---
  if (!isInitialized) {
    // Before initializing, check if we have a large ID3 tag that might not be
    // fully buffered yet.
    if (detectedType == DetectedType::BUFFER_MP3_WITH_ID3) {
      if (audioData.size() >= 10 && memcmp(audioData.data(), "ID3", 3) == 0) {
        m_id3Size = ((audioData[6] & 0x7f) << 21) |
                    ((audioData[7] & 0x7f) << 14) |
                    ((audioData[8] & 0x7f) << 7) | (audioData[9] & 0x7f);
        m_id3Size += 10;

        // If we don't have the full tag yet, return and wait for more data.
        if (audioData.size() < m_id3Size) {
          if (mDataEnded) {
            // The data ended inside the tag: there is no audio.
            audioData.clear();
            m_read_pos = 0;
            mDrained = true;
          }
          return {{}, DecoderError::NoError};
        }
      }
    }

    // drmp3_init decodes the first frame. When the data starts (after the
    // ID3 tags) with a frame header, wait until that frame and the next
    // header are there: minimp3 would skip the bytes of a partial frame and
    // could sync on a false header inside it.
    if (!mDataEnded) {
      size_t start = 0;
      while (start + 10 <= audioData.size() &&
             memcmp(audioData.data() + start, "ID3", 3) == 0) {
        const unsigned char *h = audioData.data() + start;
        start += 10 + (((h[6] & 0x7f) << 21) | ((h[7] & 0x7f) << 14) |
                       ((h[8] & 0x7f) << 7) | (h[9] & 0x7f)) +
                 ((h[5] & 0x10) ? 10 : 0);
      }
      if (start + 4 > audioData.size())
        return {{}, DecoderError::NoError};
      const size_t first = mpegFrameBytes(audioData.data() + start);
      if (first > 0 && start + first + 4 > audioData.size())
        return {{}, DecoderError::NoError};
    }

    // A failed attempt scanned all the buffered bytes: try again once the
    // buffer has grown by a quarter (at least 1 KB), or the data has ended.
    // Retrying on every call costs quadratic time when the data comes in
    // small pieces and does not sync.
    if (!mDataEnded && mFailedInitSize > 0 &&
        audioData.size() <
            mFailedInitSize + std::max<size_t>(1024, mFailedInitSize / 4))
      return {{}, DecoderError::NoError};

    // drmp3_init will read some initial data via the on_read callback to find
    // the first valid frame and initialize the decoder with stream info
    // (channels, sample rate).
    const size_t readPosBeforeInit = m_read_pos;
    ++mInitAttempts;
    if (!drmp3_init(&decoder, MP3DecoderWrapper::on_read,
                    MP3DecoderWrapper::on_seek, nullptr,
                    MP3DecoderWrapper::on_meta, this, nullptr)) {
      // If init fails, it might be because there's not enough data to find a
      // valid frame yet. This is not a fatal error in a streaming context.
      // The failed attempt has read the buffered bytes through on_read:
      // rewind, so the next attempt starts again from the same byte.
      m_read_pos = readPosBeforeInit;
      mFailedInitSize = audioData.size();
      if (mDataEnded) {
        // No more data will come, so the decoder can never initialize: end
        // the stream, or a drain loop on hasPendingData() never ends.
        audioData.clear();
        m_read_pos = 0;
        mDrained = true;
      }
      return {{}, DecoderError::NoError};
    }
    isInitialized = true;
    buildSeekTable();
    // After a seek the data does not start with the first frame of the file.
    if (!mAfterSeek) mDuration = durationFromFirstFrame();

    mCachedMp3Metadata.sampleRate = decoder.sampleRate;
    mCachedMp3Metadata.channels = decoder.channels;
    mCachedMp3Metadata.bitrate = static_cast<uint32_t>(estimateBitrateFromFirstFrame());

    if (!mMetadataEmitted && onTrackChange) {
      mMetadataEmitted = true;
      AudioMetadata meta;
      meta.type = detectedType;
      meta.mp3Metadata = mCachedMp3Metadata;
      onTrackChange(meta);
    }
  }

  // --- Decoding Loop ---
  std::vector<float> decodedData;
  if (maxOutputSamples > 0) {
    decodedData.reserve(maxOutputSamples);
  }
  const int MAX_FRAMES_PER_RUN = 4096;
  float pcm_frames[MAX_FRAMES_PER_RUN];
  drmp3_uint64 frames_read;

  // Loop while the decoder can produce frames.
  // Continue until decoder returns 0 frames (no more data available).
  while (true) {
    // If the decoder's sampleRate is 0, it means it hasn't successfully decoded
    // a frame header yet. In this state, channels will also be 0, causing a
    // division by zero. We can wait until the sampleRate is known.
    if (decoder.sampleRate == 0) {
      break;
    }

    int framesToRequest = MAX_FRAMES_PER_RUN / decoder.channels;

    if (maxOutputSamples > 0) {
      const size_t remainingSamples =
          maxOutputSamples - decodedData.size();
      const size_t remainingFrames = remainingSamples / decoder.channels;
      if (remainingFrames == 0) {
        break;
      }
      framesToRequest =
          std::min(framesToRequest, static_cast<int>(remainingFrames));
    }

    // A read decodes a new MP3 frame once the PCM frames dr_mp3 holds are
    // used up (and while it skips the encoder delay). Until the data has
    // ended, read only what dr_mp3 holds, and decode a new frame only when
    // it has fully arrived: minimp3 drops the bytes of a partial frame.
    if (!mDataEnded) {
      const uint64_t cached = decoder.pcmFramesRemainingInMP3Frame;
      const uint64_t toSkip =
          decoder.currentPCMFrame < decoder.delayInPCMFrames
              ? decoder.delayInPCMFrames - decoder.currentPCMFrame
              : 0;
      if (cached > toSkip) {
        framesToRequest = static_cast<int>(
            std::min<uint64_t>(framesToRequest, cached - toSkip));
      } else {
        if (!wholeFramesAvailable(toSkip - cached + 1)) {
          break;
        }
        framesToRequest = 1;
      }
    }

    // dr_mp3 sets atEnd the first time a read finds no data, and then never
    // reads again. In a stream that only means "not yet": clear it while
    // there are bytes left to decode.
    if (decoder.dataSize > 0 || m_read_pos < audioData.size()) {
      decoder.atEnd = DRMP3_FALSE;
    }

    frames_read =
        drmp3_read_pcm_frames_f32(&decoder, framesToRequest, pcm_frames);
    if (frames_read > 0) {
      decodedData.insert(decodedData.end(), pcm_frames,
                         pcm_frames + frames_read * decoder.channels);
    } else {
      // Decoder returned 0 frames; no more data available.
      if (mDataEnded) {
        mDrained = true;
      }
      break;
    }

  }

  *samplerate = decoder.sampleRate;
  *channels = decoder.channels;

  // --- Buffer Cleanup ---
  // Discard the bytes dr_mp3 has already consumed so the internal buffer stays
  // a sliding window over the stream instead of growing without bound. A
  // safety margin is kept behind the read position because dr_mp3 may seek
  // back a few frames for synchronization; positions dr_mp3 sees are relative
  // to the window start, and m_audioDataBaseOffset tracks where the window
  // begins in the stream so seek-table entries stay absolute.
  constexpr size_t kKeepBehindBytes = 32 * 1024;
  constexpr size_t kMinDiscardBytes = 64 * 1024;
  if (m_read_pos > kKeepBehindBytes + kMinDiscardBytes) {
    const size_t toDiscard = m_read_pos - kKeepBehindBytes;
    audioData.erase(audioData.begin(), audioData.begin() + toDiscard);
    m_read_pos -= toDiscard;
    m_audioDataBaseOffset += toDiscard;
  }

  return {std::move(decodedData), DecoderError::NoError};
}

bool MP3DecoderWrapper::hasPendingData() const {
  if (mDataEnded && mDrained) {
    return false;
  }
  if (m_read_pos < audioData.size()) {
    return true;
  }
  if (mDataEnded && !mDrained) {
    return true;
  }
  return false;
}

void MP3DecoderWrapper::buildSeekTable() {
  // MP3 frames carry no timestamp: a table built from data that starts at a
  // seek would count time from the seek. Only the original stream anchors
  // the table to the file.
  if (mAfterSeek || !isInitialized || !mSeekPoints.empty()) {
    return;
  }

  drmp3_uint32 desiredCount = 4096;
  std::vector<drmp3_seek_point> seekPoints(desiredCount);
  if (drmp3_calculate_seek_points(&decoder, &desiredCount, seekPoints.data())) {
    seekPoints.resize(desiredCount);
    // dr_mp3 places each point DRMP3_SEEK_LEADING_MP3_FRAMES (16) frames
    // before the frame that holds its target, for a decoder that then
    // discards those frames. A pull stream restarts the decoder at the
    // offset and labels the first output with the target time, so 16 frames
    // (~0.4 s) of preroll would make it play early. Keep one frame of
    // preroll (for the bit reservoir) and move the point to it.
    constexpr drmp3_uint16 kPrerollFrames = 1;
    for (drmp3_seek_point &sp : seekPoints) {
      size_t pos = static_cast<size_t>(sp.seekPosInBytes);
      while (sp.mp3FramesToDiscard > kPrerollFrames &&
             pos + 4 <= audioData.size()) {
        const size_t bytes = mpegFrameBytes(audioData.data() + pos);
        if (bytes == 0 || pos + bytes + 4 > audioData.size())
          break;
        pos += bytes;
        --sp.mp3FramesToDiscard;
      }
      sp.seekPosInBytes = pos;
    }
    mSeekPoints = std::move(seekPoints);
    drmp3_bind_seek_table(
        &decoder,
        static_cast<drmp3_uint32>(mSeekPoints.size()),
        mSeekPoints.data());
    // Seek point byte positions are relative to the current window start;
    // remember the base so timeToByteOffset can return absolute offsets.
    m_seekTableBaseOffset = m_audioDataBaseOffset;
    m_seekTableSampleRate = decoder.sampleRate;
  }
}

void MP3DecoderWrapper::prepareForSeek(uint64_t targetSample,
                                       uint64_t byteOffset) {
  (void)targetSample;
  if (isInitialized) {
    drmp3_uninit(&decoder);
    isInitialized = false;
  }
  audioData.clear();
  m_read_pos = 0;
  m_audioDataBaseOffset = byteOffset;
  mDataEnded = false;
  mDrained = false;
  mFailedInitSize = 0;
  // Keep mSeekPoints, its base offset and its sample rate: they map times to
  // offsets in the whole file, which the data fed next does not start.
  mAfterSeek = true;
}

bool MP3DecoderWrapper::canSeekToTime(double seconds) const {
  if (mSeekPoints.empty() || m_seekTableSampleRate == 0 || !(seconds > 0.0))
    return false;
  // The table can cover only the start of the file: it is built from the
  // first data, and never again after a seek.
  const double frame = seconds * m_seekTableSampleRate;
  return frame >= static_cast<double>(mSeekPoints.front().pcmFrameIndex) &&
         frame <= static_cast<double>(mSeekPoints.back().pcmFrameIndex);
}

uint64_t MP3DecoderWrapper::timeToByteOffset(double seconds) {
  if (mSeekPoints.empty()) {
    buildSeekTable();
  }
  if (mSeekPoints.empty()) {
    return 0;
  }

  // A target past the table stays unmapped even once all the data has been
  // delivered: the end of the data does not extend a table built from its
  // start. The pull stream then estimates the offset from the duration.
  if (!canSeekToTime(seconds)) {
    return 0;
  }

  const uint64_t targetFrame = static_cast<uint64_t>(
      std::floor(seconds * m_seekTableSampleRate));

  // Seek points are sorted by pcmFrameIndex; binary-search the last one at or
  // before the target frame.
  const auto it = std::upper_bound(
      mSeekPoints.begin(), mSeekPoints.end(), targetFrame,
      [](uint64_t frame, const drmp3_seek_point &sp) {
        return frame < static_cast<uint64_t>(sp.pcmFrameIndex);
      });
  if (it == mSeekPoints.begin()) {
    return 0;
  }
  const drmp3_seek_point &best = *(it - 1);
  return m_seekTableBaseOffset + best.seekPosInBytes;
}

bool MP3DecoderWrapper::initializeDecoder(int engineSamplerate,
                                          int engineChannels) {
  // Initialization is now done lazily in the decode function.
  return true;
}

size_t MP3DecoderWrapper::mpegFrameBytes(const unsigned char *h,
                                         int *pcmFrames) {
  if (h[0] != 0xFF || (h[1] & 0xE0) != 0xE0) return 0;
  const int version = (h[1] >> 3) & 3; // 0 = 2.5, 1 = reserved, 2 = 2, 3 = 1
  const int layer = (h[1] >> 1) & 3;   // 0 = reserved, 1 = III, 2 = II, 3 = I
  const int bitrateIndex = (h[2] >> 4) & 0xF;
  const int rateIndex = (h[2] >> 2) & 3;
  if (version == 1 || layer == 0 || bitrateIndex == 0 || bitrateIndex == 0xF ||
      rateIndex == 3)
    return 0;
  static const int kRates[3] = {44100, 48000, 32000};
  static const int kBitrates[2][3][16] = {
      {// MPEG-1: layer III, II, I
       {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0},
       {0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0},
       {0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0}},
      {// MPEG-2/2.5: layer III, II, I
       {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
       {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0},
       {0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0}}};
  const bool mpeg1 = version == 3;
  const int sampleRate = kRates[rateIndex] >> (mpeg1 ? 0 : (version == 2 ? 1 : 2));
  const int bitrate = kBitrates[mpeg1 ? 0 : 1][layer - 1][bitrateIndex] * 1000;
  const int padding = (h[2] >> 1) & 1;
  if (layer == 3) { // Layer I
    if (pcmFrames) *pcmFrames = 384;
    return static_cast<size_t>((12 * bitrate / sampleRate + padding) * 4);
  }
  const bool half = layer == 1 && !mpeg1; // Layer III, MPEG-2/2.5
  if (pcmFrames) *pcmFrames = half ? 576 : 1152;
  return static_cast<size_t>((half ? 72 : 144) * bitrate / sampleRate + padding);
}

bool MP3DecoderWrapper::wholeFramesAvailable(uint64_t pcmFrames) const {
  const size_t inDecoder = decoder.pData != nullptr ? decoder.dataSize : 0;
  const size_t total = inDecoder + (audioData.size() - m_read_pos);
  auto byteAt = [&](size_t i) -> unsigned char {
    return i < inDecoder ? decoder.pData[decoder.dataConsumed + i]
                         : audioData[m_read_pos + (i - inDecoder)];
  };
  // Bytes that are not a frame header where one is expected (garbage, a
  // trailing tag, a free-format stream): minimp3 has to search for the next
  // sync, so give it plenty of data.
  constexpr size_t kResyncBytes = 16 * 1024;
  size_t pos = 0;
  uint64_t frames = 0;
  // Walk the frames to decode, then check the header after them: minimp3
  // confirms a frame with the header of the next one, and resyncs when
  // that is not a header.
  while (true) {
    if (pos + 4 > total) return false;
    const unsigned char h[4] = {byteAt(pos), byteAt(pos + 1), byteAt(pos + 2),
                                byteAt(pos + 3)};
    int perFrame = 0;
    const size_t bytes = mpegFrameBytes(h, &perFrame);
    if (bytes == 0) return total >= pos + kResyncBytes;
    if (frames >= pcmFrames) return true;
    pos += bytes;
    frames += static_cast<uint64_t>(perFrame);
  }
}

bool MP3DecoderWrapper::checkForValidFrames(
    const std::vector<unsigned char> &buffer) {
  if (buffer.size() < 4) { // A single MP3 header is 4 bytes.
    return false;
  }

  drmp3 temp_decoder;
  if (!drmp3_init_memory(&temp_decoder, buffer.data(), buffer.size(), nullptr)) {
    return false;
  }

  bool valid = (temp_decoder.channels > 0 && temp_decoder.sampleRate > 0);
  drmp3_uninit(&temp_decoder);
  return valid;
}

double MP3DecoderWrapper::getDuration() const {
  return isInitialized ? mDuration : -1.0;
}

double MP3DecoderWrapper::durationFromFirstFrame() const {
  if (decoder.sampleRate == 0) return -1.0;
  if (decoder.totalPCMFrameCount != DRMP3_UINT64_MAX) {
    return static_cast<double>(decoder.totalPCMFrameCount) /
           static_cast<double>(decoder.sampleRate);
  }
  const double xingDuration = parseDurationFromXingVbri();
  if (xingDuration > 0.0) {
    return xingDuration;
  }
  // Fall back to a file-size + bitrate estimate. This is exact for CBR MP3s
  // and approximate for VBR files when the total encoded size is known.
  const double bitrate = estimateBitrateFromFirstFrame();
  if (bitrate > 0.0 && mTotalAudioSizeBytes > 0) {
    const uint64_t audioBytes =
        mTotalAudioSizeBytes > m_id3Size ? mTotalAudioSizeBytes - m_id3Size : 0;
    return static_cast<double>(audioBytes) * 8.0 / bitrate;
  }
  return -1.0;
}

double MP3DecoderWrapper::estimateBitrateFromFirstFrame() const {
  if (audioData.size() < 4) return 0.0;

  // The ID3 tag can only be at the start of audioData when the sliding window
  // still begins at the start of the stream.
  size_t pos = 0;
  if (m_audioDataBaseOffset == 0 && audioData.size() >= 10 &&
      std::memcmp(audioData.data(), "ID3", 3) == 0) {
    const uint32_t tagSize = ((audioData[6] & 0x7f) << 21) |
                             ((audioData[7] & 0x7f) << 14) |
                             ((audioData[8] & 0x7f) << 7) |
                             (audioData[9] & 0x7f);
    pos = static_cast<size_t>(tagSize) + 10;
    if (pos >= audioData.size()) return 0.0;
  }

  while (metadataHasBytes(audioData.size(), pos, 5)) {
    if (audioData[pos] == 0xff && (audioData[pos + 1] & 0xe0) == 0xe0) {
      const uint8_t byte1 = audioData[pos + 1];
      const uint8_t version = (byte1 >> 3) & 0x3;
      const uint8_t layer = (byte1 >> 1) & 0x3;
      const uint8_t byte2 = audioData[pos + 2];
      const uint8_t bitrateIndex = (byte2 >> 4) & 0xf;
      const uint8_t sampleRateIndex = (byte2 >> 2) & 0x3;

      if (bitrateIndex == 0 || bitrateIndex == 0xf) return 0.0;
      if (sampleRateIndex == 0x3) return 0.0;

      static const int kBitratesMpeg1Layer3[16] = {
          0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
      static const int kBitratesMpeg1Layer2[16] = {
          0, 32, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 384, 0};
      static const int kBitratesMpeg1Layer1[16] = {
          0, 32, 64, 96, 128, 160, 192, 224, 256, 288, 320, 352, 384, 416, 448, 0};
      static const int kBitratesMpeg2Layer3[16] = {
          0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
      static const int kBitratesMpeg2Layer2[16] = {
          0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
      static const int kBitratesMpeg2Layer1[16] = {
          0, 32, 48, 56, 64, 80, 96, 112, 128, 144, 160, 176, 192, 224, 256, 0};

      int bitrateKbps = 0;
      if (version == 3) { // MPEG1
        if (layer == 1) bitrateKbps = kBitratesMpeg1Layer3[bitrateIndex];
        else if (layer == 2) bitrateKbps = kBitratesMpeg1Layer2[bitrateIndex];
        else if (layer == 3) bitrateKbps = kBitratesMpeg1Layer1[bitrateIndex];
      } else { // MPEG2 / MPEG2.5
        if (layer == 1) bitrateKbps = kBitratesMpeg2Layer3[bitrateIndex];
        else if (layer == 2) bitrateKbps = kBitratesMpeg2Layer2[bitrateIndex];
        else if (layer == 3) bitrateKbps = kBitratesMpeg2Layer1[bitrateIndex];
      }
      if (bitrateKbps <= 0) return 0.0;
      return static_cast<double>(bitrateKbps) * 1000.0;
    }
    ++pos;
  }
  return 0.0;
}

double MP3DecoderWrapper::parseDurationFromXingVbri() const {
  // Skip ID3v2 tag if present. The tag can only be at the start of audioData
  // when the sliding window still begins at the start of the stream.
  size_t pos = 0;
  if (m_audioDataBaseOffset == 0 && audioData.size() >= 10 &&
      std::memcmp(audioData.data(), "ID3", 3) == 0) {
    const uint32_t tagSize = ((audioData[6] & 0x7f) << 21) |
                             ((audioData[7] & 0x7f) << 14) |
                             ((audioData[8] & 0x7f) << 7) |
                             (audioData[9] & 0x7f);
    pos = tagSize + 10;
    if (pos >= audioData.size()) return -1.0;
  }

  // Find first MP3 frame sync word.
  while (metadataHasBytes(audioData.size(), pos, 5)) {
    if (audioData[pos] == 0xff && (audioData[pos + 1] & 0xe0) == 0xe0) {
      const uint8_t byte1 = audioData[pos + 1];
      const uint8_t version = (byte1 >> 3) & 0x3; // 3=MPEG1, 2=MPEG2, 0=MPEG2.5
      const uint8_t layer = (byte1 >> 1) & 0x3;    // 1=Layer3, 2=Layer2, 3=Layer1
      const bool protection = (byte1 & 0x1) != 0;  // false = CRC present
      const uint8_t byte2 = audioData[pos + 2];
      const uint8_t sampleRateIndex = (byte2 >> 2) & 0x3;
      const uint8_t byte3 = audioData[pos + 3];
      const uint8_t channelMode = (byte3 >> 6) & 0x3; // 3=mono

      static const int kSampleRatesMpeg1[4] = {44100, 48000, 32000, 0};
      static const int kSampleRatesMpeg2[4] = {22050, 24000, 16000, 0};
      static const int kSampleRatesMpeg25[4] = {11025, 12000, 8000, 0};
      int sampleRate = 0;
      if (version == 3)
        sampleRate = kSampleRatesMpeg1[sampleRateIndex];
      else if (version == 2)
        sampleRate = kSampleRatesMpeg2[sampleRateIndex];
      else
        sampleRate = kSampleRatesMpeg25[sampleRateIndex];
      if (sampleRate == 0) return -1.0;

      int sideInfoSize = 0;
      if (layer == 1) { // Layer3
        if (version == 3) { // MPEG1
          sideInfoSize = (channelMode == 3) ? 17 : 32;
        } else { // MPEG2/2.5
          sideInfoSize = (channelMode == 3) ? 9 : 17;
        }
      }
      const int headerOffset = 4 + sideInfoSize + (protection ? 0 : 2);
      if (!metadataHasBytes(audioData.size(), pos, static_cast<uint64_t>(headerOffset) + 4)) return -1.0;

      const size_t xingOffset = pos + headerOffset;
      // Check Xing/Info
      if (std::memcmp(audioData.data() + xingOffset, "Xing", 4) == 0 ||
          std::memcmp(audioData.data() + xingOffset, "Info", 4) == 0) {
        if (!metadataHasBytes(audioData.size(), xingOffset, 16)) return -1.0;
        const uint32_t flags = (audioData[xingOffset + 4] << 24) |
                               (audioData[xingOffset + 5] << 16) |
                               (audioData[xingOffset + 6] << 8) |
                               audioData[xingOffset + 7];
        if (flags & 0x1) {
          const uint32_t frames = (audioData[xingOffset + 8] << 24) |
                                  (audioData[xingOffset + 9] << 16) |
                                  (audioData[xingOffset + 10] << 8) |
                                  audioData[xingOffset + 11];
          int samplesPerFrame = 0;
          if (layer == 1) { // Layer3
            samplesPerFrame = (version == 3) ? 1152 : 576;
          } else if (layer == 2) { // Layer2
            samplesPerFrame = 1152;
          } else { // Layer1
            samplesPerFrame = 384;
          }
          if (frames > 0 && samplesPerFrame > 0) {
            return static_cast<double>(frames * samplesPerFrame) /
                   static_cast<double>(sampleRate);
          }
        }
      }

      // Check VBRI (commonly placed at the end of the side info).
      if (metadataHasBytes(audioData.size(), pos, static_cast<uint64_t>(headerOffset) + 4)) {
        const size_t vbriOffset = pos + headerOffset;
        if (std::memcmp(audioData.data() + vbriOffset, "VBRI", 4) == 0) {
          if (!metadataHasBytes(audioData.size(), vbriOffset, 18)) return -1.0;
          const uint32_t frames = (audioData[vbriOffset + 14] << 24) |
                                  (audioData[vbriOffset + 15] << 16) |
                                  (audioData[vbriOffset + 16] << 8) |
                                  audioData[vbriOffset + 17];
          int samplesPerFrame = 0;
          if (layer == 1)
            samplesPerFrame = (version == 3) ? 1152 : 576;
          else if (layer == 2)
            samplesPerFrame = 1152;
          else
            samplesPerFrame = 384;
          if (frames > 0 && samplesPerFrame > 0) {
            return static_cast<double>(frames * samplesPerFrame) /
                   static_cast<double>(sampleRate);
          }
        }
      }
      return -1.0;
    }
    ++pos;
  }
  return -1.0;
}
