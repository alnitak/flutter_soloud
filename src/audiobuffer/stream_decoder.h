#ifndef STREAM_DECODER_H
#define STREAM_DECODER_H

#include <exception>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <stdint.h>
#include <vector>
#include "m4a_metadata.h"

typedef enum {
  BUFFER_UNKNOWN,
  BUFFER_NO_ENOUGH_DATA,
  BUFFER_OGG_OPUS,
  BUFFER_OGG_VORBIS,
  BUFFER_OGG_FLAC,
  BUFFER_FLAC,
  BUFFER_MP3_WITH_ID3,
  BUFFER_MP3_STREAM,
  BUFFER_WAV,
  BUFFER_M4A,
  BUFFER_AAC,
  BUFFER_AC3,
  BUFFER_EAC3
} DetectedType;

enum class DecoderError {
  NoError,
  FormatNotSupported,
  NoXiphLibs,
  FailedToCreateDecoder,
  ErrorReadingOggOpusPage,
  // The platform codec failed while decoding (e.g. a MediaCodec error or
  // malformed output buffer). The decoder cannot continue.
  CodecError
};

// Structure to hold track metadata
struct VorbisInfo {
  // Dont' use here the vorbis_info struct because the lib could be not linked
  int version;
  int channels;
  long rate;

  /* The below bitrate declarations are *hints*.
     Combinations of the three values carry the following implications:

     all three set to the same value:
       implies a fixed rate bitstream
     only nominal set:
       implies a VBR stream that averages the nominal bitrate.  No hard
       upper/lower limit
     upper and or lower set:
       implies a VBR bitstream that obeys the bitrate limits. nominal
       may also be set to give a nominal rate.
     none set:
       the coder does not care to speculate.
  */

  long bitrate_upper;
  long bitrate_nominal;
  long bitrate_lower;
  long bitrate_window;
};

struct OpusInfo {
  uint8_t version;
  uint8_t channels;
  uint16_t pre_skip;
  uint32_t input_sample_rate;
  int16_t output_gain; // signed, Q8 dB
  uint8_t mapping_family;
  // Optional fields if mapping_family != 0
  uint8_t stream_count = 0;
  uint8_t coupled_count = 0;
  std::vector<uint8_t> channel_mapping;
};

struct FlacInfo {
  uint32_t min_blocksize, max_blocksize;
  uint32_t min_framesize, max_framesize;
  uint32_t sample_rate;
  uint32_t channels;
  uint32_t bits_per_sample;
  uint32_t total_samples;
};

struct OggMetadata {
  std::string vendor;
  int commentsCount = 0;
  std::map<std::string, std::string> comments;
  // Zeroed: a stream copies all three into the metadata it hands to Dart,
  // whichever one the format fills.
  FlacInfo flacInfo{};
  VorbisInfo vorbisInfo{};
  OpusInfo opusInfo{};
};

struct Mp3Metadata {
  std::string title;
  std::string artist;
  std::string albumArtist;
  std::string album;
  std::string date;
  std::string genre;
  std::string composer;
  std::string comment;
  std::string track;
  std::string disc;
  std::string streamUrl;
  int sampleRate = 0;
  int channels = 0;
  int bitrate = 0;
};

struct AacMetadata {
  int sampleRate = 0;
  int channels = 0;
  std::string profile;
  int bitrate = 0;
  int frameLength = 0;
  std::string title;
  std::string artist;
  std::string albumArtist;
  std::string album;
  std::string date;
  std::string genre;
  std::string composer;
  std::string comment;
  std::string track;
  std::string disc;
  std::string streamUrl;
};

struct Ac3Metadata {
  int sampleRate = 0;
  int channels = 0;
  int bitrate = 0;
  int bsid = 0;
  int bsmod = 0;
  int acmod = 0;
  bool lfeOn = false;
  int frameSize = 0;
};

struct Eac3Metadata {
  int sampleRate = 0;
  int channels = 0;
  int bitrate = 0;
  int bsid = 0;
  int streamType = 0;
  int substreamId = 0;
  int acmod = 0;
  bool lfeOn = false;
  int frameSize = 0;
  int numBlocks = 0;
};

struct AudioMetadata {
  // A stream maps the type with a switch: a default-constructed AudioMetadata
  // must hold a valid one.
  DetectedType type = BUFFER_UNKNOWN;
  Mp3Metadata mp3Metadata;
  OggMetadata oggMetadata;
  AacMetadata aacMetadata;
  Ac3Metadata ac3Metadata;
  Eac3Metadata eac3Metadata;
  M4aMetadata m4aMetadata;

public:
  void debug() {
    std::string format = "Unknown";
    switch (type) {
    case DetectedType::BUFFER_OGG_OPUS:
      format = "Ogg Opus";
      break;
    case DetectedType::BUFFER_OGG_VORBIS:
      format = "Ogg Vorbis";
      break;
    case DetectedType::BUFFER_OGG_FLAC:
      format = "Ogg FLAC";
      break;
    case DetectedType::BUFFER_MP3_STREAM:
      format = "MP3 stream";
      break;
    case DetectedType::BUFFER_MP3_WITH_ID3:
      format = "MP3 with ID3";
      break;
    case DetectedType::BUFFER_WAV:
      format = "WAV";
      break;
    case DetectedType::BUFFER_M4A:
      format = "M4A";
      break;
    case DetectedType::BUFFER_AAC:
      format = "AAC";
      break;
    case DetectedType::BUFFER_AC3:
      format = "AC3";
      break;
    case DetectedType::BUFFER_EAC3:
      format = "EAC3";
      break;
    default:
      break;
    }
    std::cout << "|-------------" << format << "--------------------|"
              << std::endl;
    std::cout << "Format: " << format << std::endl;
    if (type == DetectedType::BUFFER_MP3_WITH_ID3 ||
        type == DetectedType::BUFFER_MP3_STREAM) {
      std::cout << "Title: " << mp3Metadata.title << std::endl;
      std::cout << "Artist: " << mp3Metadata.artist << std::endl;
      if (!mp3Metadata.albumArtist.empty()) {
        std::cout << "Album Artist: " << mp3Metadata.albumArtist << std::endl;
      }
      std::cout << "Album: " << mp3Metadata.album << std::endl;
      std::cout << "Date: " << mp3Metadata.date << std::endl;
      std::cout << "Genre: " << mp3Metadata.genre << std::endl;
      if (!mp3Metadata.composer.empty()) {
        std::cout << "Composer: " << mp3Metadata.composer << std::endl;
      }
      if (!mp3Metadata.comment.empty()) {
        std::cout << "Comment: " << mp3Metadata.comment << std::endl;
      }
      if (!mp3Metadata.track.empty()) {
        std::cout << "Track: " << mp3Metadata.track << std::endl;
      }
      if (!mp3Metadata.disc.empty()) {
        std::cout << "Disc: " << mp3Metadata.disc << std::endl;
      }
      if (!mp3Metadata.streamUrl.empty()) {
        std::cout << "Stream URL: " << mp3Metadata.streamUrl << std::endl;
      }
    } else if (type == DetectedType::BUFFER_OGG_OPUS ||
               type == DetectedType::BUFFER_OGG_VORBIS ||
               type == DetectedType::BUFFER_OGG_FLAC) {
      std::cout << "Vendor: " << oggMetadata.vendor << std::endl;
      std::cout << "Comments: " << oggMetadata.commentsCount << std::endl;
      for (const auto &tag : oggMetadata.comments) {
        std::cout << "\t" << tag.first << ": " << tag.second << std::endl;
      }
      // Specific Vorbis information
      if (type == DetectedType::BUFFER_OGG_VORBIS) {
        std::cout << "Vorbis info" << std::endl;
        std::cout << "\t"
                  << "Vorbis Version: " << oggMetadata.vorbisInfo.version
                  << std::endl;
        std::cout << "\t" << "Channels: " << oggMetadata.vorbisInfo.channels
                  << std::endl;
        std::cout << "\t" << "Rate: " << oggMetadata.vorbisInfo.rate
                  << std::endl;
        std::cout << "\t"
                  << "Bitrate Upper: " << oggMetadata.vorbisInfo.bitrate_upper
                  << std::endl;
        std::cout << "\t" << "Bitrate Nominal: "
                  << oggMetadata.vorbisInfo.bitrate_nominal << std::endl;
        std::cout << "\t"
                  << "Bitrate Lower: " << oggMetadata.vorbisInfo.bitrate_lower
                  << std::endl;
        std::cout << "\t"
                  << "Bitrate Window: " << oggMetadata.vorbisInfo.bitrate_window
                  << std::endl;
      }
      // Specific Opus information
      if (type == DetectedType::BUFFER_OGG_OPUS) {
        std::cout << "Opus info" << std::endl;
        std::cout << "\t" << "Opus Version: "
                  << static_cast<int16_t>(oggMetadata.opusInfo.version)
                  << std::endl;
        std::cout << "\t" << "Channels: "
                  << static_cast<int16_t>(oggMetadata.opusInfo.channels)
                  << std::endl;
        std::cout << "\t" << "Pre Skip: " << oggMetadata.opusInfo.pre_skip
                  << std::endl;
        std::cout << "\t" << "Input Sample Rate: "
                  << oggMetadata.opusInfo.input_sample_rate << std::endl;
        std::cout << "\t" << "Output Gain: " << oggMetadata.opusInfo.output_gain
                  << std::endl;
        std::cout << "\t" << "Mapping Family: "
                  << static_cast<int16_t>(oggMetadata.opusInfo.mapping_family)
                  << std::endl;
        std::cout << "\t" << "Stream Count: "
                  << static_cast<int16_t>(oggMetadata.opusInfo.stream_count)
                  << std::endl;
        std::cout << "\t" << "Coupled Count: "
                  << static_cast<int16_t>(oggMetadata.opusInfo.coupled_count)
                  << std::endl;
        for (size_t i = 0; i < oggMetadata.opusInfo.channel_mapping.size(); i++) {
          std::cout << "\t" << "Channel Mapping[" << i
                    << "]: " << oggMetadata.opusInfo.channel_mapping[i]
                    << std::endl;
        }
      }
      // Specific FLAC information
      if (type == DetectedType::BUFFER_OGG_FLAC) {
        std::cout << "FLAC info" << std::endl;
        std::cout << "\t"
                  << "Min Block Size: " << oggMetadata.flacInfo.min_blocksize
                  << std::endl;
        std::cout << "\t"
                  << "Max Block Size: " << oggMetadata.flacInfo.max_blocksize
                  << std::endl;
        std::cout << "\t"
                  << "Min Frame Size: " << oggMetadata.flacInfo.min_framesize
                  << std::endl;
        std::cout << "\t"
                  << "Max Frame Size: " << oggMetadata.flacInfo.max_framesize
                  << std::endl;
        std::cout << "\t" << "Sample Rate: " << oggMetadata.flacInfo.sample_rate
                  << std::endl;
        std::cout << "\t" << "Channels: " << oggMetadata.flacInfo.channels
                  << std::endl;
        std::cout << "\t"
                  << "Bits Per Sample: " << oggMetadata.flacInfo.bits_per_sample
                  << std::endl;
        std::cout << "\t"
                  << "Total Samples: " << oggMetadata.flacInfo.total_samples
                  << std::endl;
      }
    } else if (type == DetectedType::BUFFER_AAC) {
      std::cout << "AAC info" << std::endl;
      std::cout << "\tSample Rate: " << aacMetadata.sampleRate << std::endl;
      std::cout << "\tChannels: " << aacMetadata.channels << std::endl;
      std::cout << "\tProfile: " << aacMetadata.profile << std::endl;
      std::cout << "\tBitrate: " << aacMetadata.bitrate << std::endl;
      std::cout << "\tFrame Length: " << aacMetadata.frameLength << std::endl;
      if (!aacMetadata.title.empty()) {
        std::cout << "\tTitle: " << aacMetadata.title << std::endl;
      }
      if (!aacMetadata.artist.empty()) {
        std::cout << "\tArtist: " << aacMetadata.artist << std::endl;
      }
      if (!aacMetadata.album.empty()) {
        std::cout << "\tAlbum: " << aacMetadata.album << std::endl;
      }
      if (!aacMetadata.albumArtist.empty()) {
        std::cout << "\tAlbum Artist: " << aacMetadata.albumArtist << std::endl;
      }
      if (!aacMetadata.date.empty()) {
        std::cout << "\tDate: " << aacMetadata.date << std::endl;
      }
      if (!aacMetadata.genre.empty()) {
        std::cout << "\tGenre: " << aacMetadata.genre << std::endl;
      }
      if (!aacMetadata.composer.empty()) {
        std::cout << "\tComposer: " << aacMetadata.composer << std::endl;
      }
      if (!aacMetadata.comment.empty()) {
        std::cout << "\tComment: " << aacMetadata.comment << std::endl;
      }
      if (!aacMetadata.track.empty()) {
        std::cout << "\tTrack: " << aacMetadata.track << std::endl;
      }
      if (!aacMetadata.disc.empty()) {
        std::cout << "\tDisc: " << aacMetadata.disc << std::endl;
      }
      if (!aacMetadata.streamUrl.empty()) {
        std::cout << "\tStream URL: " << aacMetadata.streamUrl << std::endl;
      }
    } else if (type == DetectedType::BUFFER_AC3) {
      std::cout << "AC3 info" << std::endl;
      std::cout << "\tSample Rate: " << ac3Metadata.sampleRate << std::endl;
      std::cout << "\tChannels: " << ac3Metadata.channels << std::endl;
      std::cout << "\tBitrate: " << ac3Metadata.bitrate << std::endl;
      std::cout << "\tBsid: " << ac3Metadata.bsid << std::endl;
      std::cout << "\tBsmod: " << ac3Metadata.bsmod << std::endl;
      std::cout << "\tAcmod: " << ac3Metadata.acmod << std::endl;
      std::cout << "\tLfeOn: " << (ac3Metadata.lfeOn ? "true" : "false") << std::endl;
      std::cout << "\tFrame Size: " << ac3Metadata.frameSize << std::endl;
    } else if (type == DetectedType::BUFFER_EAC3) {
      std::cout << "EAC3 info" << std::endl;
      std::cout << "\tSample Rate: " << eac3Metadata.sampleRate << std::endl;
      std::cout << "\tChannels: " << eac3Metadata.channels << std::endl;
      std::cout << "\tBitrate: " << eac3Metadata.bitrate << std::endl;
      std::cout << "\tBsid: " << eac3Metadata.bsid << std::endl;
      std::cout << "\tStream Type: " << eac3Metadata.streamType << std::endl;
      std::cout << "\tSubstream ID: " << eac3Metadata.substreamId << std::endl;
      std::cout << "\tAcmod: " << eac3Metadata.acmod << std::endl;
      std::cout << "\tLfeOn: " << (eac3Metadata.lfeOn ? "true" : "false") << std::endl;
      std::cout << "\tFrame Size: " << eac3Metadata.frameSize << std::endl;
      std::cout << "\tNum Blocks: " << eac3Metadata.numBlocks << std::endl;
    } else if (type == DetectedType::BUFFER_M4A) {
      std::cout << "M4A / MP4 info" << std::endl;
      if (!m4aMetadata.title.empty()) std::cout << "\tTitle: " << m4aMetadata.title << std::endl;
      if (!m4aMetadata.artist.empty()) std::cout << "\tArtist: " << m4aMetadata.artist << std::endl;
      if (!m4aMetadata.albumArtist.empty()) std::cout << "\tAlbum Artist: " << m4aMetadata.albumArtist << std::endl;
      if (!m4aMetadata.album.empty()) std::cout << "\tAlbum: " << m4aMetadata.album << std::endl;
      if (!m4aMetadata.date.empty()) std::cout << "\tDate: " << m4aMetadata.date << std::endl;
      if (!m4aMetadata.genre.empty()) std::cout << "\tGenre: " << m4aMetadata.genre << std::endl;
      if (!m4aMetadata.composer.empty()) std::cout << "\tComposer: " << m4aMetadata.composer << std::endl;
      if (!m4aMetadata.comment.empty()) std::cout << "\tComment: " << m4aMetadata.comment << std::endl;
      if (!m4aMetadata.track.empty()) std::cout << "\tTrack: " << m4aMetadata.track << std::endl;
      if (!m4aMetadata.disc.empty()) std::cout << "\tDisc: " << m4aMetadata.disc << std::endl;
      if (!m4aMetadata.codec.empty()) std::cout << "\tCodec: " << m4aMetadata.codec << std::endl;
      if (m4aMetadata.sampleRate > 0) std::cout << "\tSample Rate: " << m4aMetadata.sampleRate << std::endl;
      if (m4aMetadata.channels > 0) std::cout << "\tChannels: " << m4aMetadata.channels << std::endl;
      if (m4aMetadata.bitrate > 0) std::cout << "\tBitrate: " << m4aMetadata.bitrate << std::endl;
    }
    std::cout << "|---------------------------------|" << std::endl;
  }
};

// Callback type for track change notifications
using TrackChangeCallback = std::function<void(const AudioMetadata &)>;

class IDecoderWrapper {
public:
  virtual ~IDecoderWrapper() = default;
  virtual bool initializeDecoder(int engineSamplerate, int engineChannels) = 0;
  virtual std::pair<std::vector<float>, DecoderError>
  decode(std::vector<unsigned char> &buffer, int *sampleRate,
         int *channels, size_t maxOutputSamples = 0) = 0;

  // Called when no more data will be added to signal end-of-stream
  virtual void setDataEnded() {}

  /// Return true if the decoder still has internal unparsed or queued data to decode.
  virtual bool hasPendingData() const { return false; }

  /// Return true for a decoder that gives the audio of the data it takes
  /// later, on its own: the browser's one (aac_stream_decoder_web.cpp). Only
  /// the main thread may use it. When it has audio to give, or has given it
  /// all, it calls streamDecoderHasOutput() (bindings.cpp) for the sound set
  /// with setSoundHash() before it was initialized. decode() gives all the
  /// audio it has, whatever its limit says.
  virtual bool decodesLater() const { return false; }
  virtual void setSoundHash(unsigned int hash) { (void)hash; }

  /// Return true while such a decoder has enough data to work on: what it
  /// has taken and not given yet is more than half a second of audio.
  virtual bool isBusy() const { return false; }

  /// Return true if this decoder can currently map a target time to a byte
  /// offset in the encoded stream. For compressed formats this may become
  /// true only after enough data/metadata has been seen.
  virtual bool canSeekToTime(double seconds) const {
    (void)seconds;
    return false;
  }

  /// Return the encoded byte offset that corresponds to the given time, or 0
  /// if the mapping is not yet known.
  virtual uint64_t timeToByteOffset(double seconds) {
    (void)seconds;
    return 0;
  }

  /// Return the total stream duration in seconds, or a negative value if
  /// the duration is not yet known.
  virtual double getDuration() const { return -1.0; }

  /// Set the total encoded audio size in bytes. Wrappers may use this to
  /// estimate duration for formats that do not store it in the header.
  virtual void setTotalAudioSizeBytes(uint64_t size) { (void)size; }

  /// Return the number of samples to skip at the start of the stream.
  /// Relevant for Ogg Opus (header pre_skip); zero for other formats.
  virtual int preSkip() const { return 0; }

  /// Return the sample rate used by the Ogg granule position. For Opus this
  /// is always 48000 Hz; for Vorbis it is the stream sample rate.
  virtual int granuleSampleRate() const { return 0; }

  /// How long before the target of a seek the data should start, in seconds,
  /// for the decoder to give the right audio from the target on. An offset
  /// that timeToByteOffset() returns already counts it. Zero for the formats
  /// that need nothing from before.
  virtual double seekPreRoll() const { return 0.0; }

  /// Prepare the decoder for an out-of-buffer seek. The wrapper should keep
  /// any header/initialization state that is still valid and reset only the
  /// parts that depend on the current stream position. For Ogg-based
  /// wrappers this clears the Ogg sync state while preserving the header
  /// info so that mid-stream data can be decoded after a seek.
  /// [targetSample] is the absolute decoded sample position the caller will
  /// continue from, in the wrapper's output sample rate. [byteOffset] is the
  /// offset in the encoded file of the data the caller will feed next; a
  /// wrapper that indexes byte offsets as it decodes (Ogg) counts from it.
  virtual void prepareForSeek(uint64_t targetSample, uint64_t byteOffset) {
    (void)targetSample;
    (void)byteOffset;
  }

  void setTrackChangeCallback(TrackChangeCallback callback) {
    onTrackChange = callback;
  }

  /// The format StreamDecoder found, set once this decoder has started: one
  /// that cannot start keeps BUFFER_UNKNOWN.
  DetectedType detectedType = BUFFER_UNKNOWN;

protected:
  TrackChangeCallback onTrackChange;
};

class StreamDecoder {
public:
  StreamDecoder()
      : mWrapper(nullptr), isFormatDetected(false), mIcyMetaInt(0),
        mTotalAudioSizeBytes(0), mDataEndedPending(false) {}

  ~StreamDecoder() = default;

  void setBufferIcyMetaInt(int icyMetaInt);

  /// Signal that no more data will be added to the stream.
  ///
  /// Forwards immediately if the decoder wrapper exists, otherwise stores
  /// the signal and forwards it when the wrapper is created in decode().
  /// Without deferred delivery the signal is lost when total data is below
  /// the 32 KB threshold in addData(), because the wrapper has not been
  /// created yet at the time BufferStream::setDataIsEnded() calls this.
  void setDataEnded() {
    mDataEndedPending = true;
    if (mWrapper) {
      mWrapper->setDataEnded();
    }
  }

  std::pair<std::vector<float>, DecoderError>
  decode(std::vector<unsigned char> &buffer, int *sampleRate, int *channels,
         TrackChangeCallback metadataChangeCallback,
         size_t maxOutputSamples = 0);

  DetectedType getWrapperType();

  bool hasPendingData() const {
    return mWrapper ? mWrapper->hasPendingData() : false;
  }

  /// See IDecoderWrapper::decodesLater(). The sound is set before decode()
  /// makes the decoder.
  bool decodesLater() const {
    return mWrapper ? mWrapper->decodesLater() : false;
  }
  bool isBusy() const { return mWrapper ? mWrapper->isBusy() : false; }
  void setSoundHash(unsigned int hash) { mSoundHash = hash; }

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
  /// Tests only: decode with [wrapper] from now on, as if its format had
  /// been detected in the data.
  void useWrapperForTest(std::unique_ptr<IDecoderWrapper> wrapper) {
    mWrapper = std::move(wrapper);
    isFormatDetected = true;
  }
#endif

  bool canSeekToTime(double seconds) const;
  uint64_t timeToByteOffset(double seconds);
  double getDuration() const;

  /// Return the Ogg header pre-skip, if any.
  int preSkip() const;

  /// Return the sample rate of the Ogg granule position.
  int granuleSampleRate() const;

  /// How long before the target of a seek the data should start, in seconds.
  double seekPreRoll() const;

  /// Prepare the wrapped decoder for a seek to [targetSample], fed next from
  /// [byteOffset] in the encoded file.
  void prepareForSeek(uint64_t targetSample, uint64_t byteOffset);

  /// Set the total encoded audio size in bytes. The value is forwarded to the
  /// wrapped decoder as soon as it is created, so wrappers can estimate
  /// duration for formats that do not store it in the header.
  void setTotalAudioSizeBytes(uint64_t size) {
    mTotalAudioSizeBytes = size;
    if (mWrapper) {
      mWrapper->setTotalAudioSizeBytes(size);
    }
  }

private:
  DetectedType detectAudioFormat(const std::vector<unsigned char> &buffer);

  /// Wrapper to the detected decoder.
  std::unique_ptr<IDecoderWrapper> mWrapper;
  bool isFormatDetected;
  int mIcyMetaInt;
  uint64_t mTotalAudioSizeBytes;
  unsigned int mSoundHash = 0;

  /// Deferred end-of-stream flag. Set by setDataEnded() when the wrapper
  /// does not exist yet. Forwarded to the wrapper in decode() once created.
  bool mDataEndedPending;
};

#endif // STREAM_DECODER_H
