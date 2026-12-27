#include "opus_output_encoder.h"

#include "../simd/soloud_simd.h"

#include <algorithm>
#include <cstring>
#include <random>

#ifndef NO_XIPH_LIBS
#include <ogg/ogg.h>
#if __has_include(<opus/opus.h>)
#include <opus/opus.h>
#else
#include <opus.h>
#endif
#endif

namespace {

// Opus header and comment packets.
constexpr uint8_t kOpusHeadMagic[] = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd'};
constexpr uint8_t kOpusTagsMagic[] = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's'};

void writeLE16(uint8_t *dst, uint16_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFF);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
}

void writeLE32(uint8_t *dst, uint32_t value) {
  dst[0] = static_cast<uint8_t>(value & 0xFF);
  dst[1] = static_cast<uint8_t>((value >> 8) & 0xFF);
  dst[2] = static_cast<uint8_t>((value >> 16) & 0xFF);
  dst[3] = static_cast<uint8_t>((value >> 24) & 0xFF);
}

/// NaN samples become 0, as in the other encoders. The resampler would spread
/// a NaN, and libopus silences the whole packet that holds one, or turns it
/// into noise when it is a fixed-point build.
void zeroNaNs(float *samples, size_t count) {
  for (size_t i = 0; i < count; ++i) {
    if (soloud_simd::isNanBits(samples[i])) {
      samples[i] = 0.0f;
    }
  }
}

}  // namespace

struct OpusOutputEncoder::OggState {
#ifndef NO_XIPH_LIBS
  ogg_stream_state stream;
  opus_int32 serial = 0;
  bool streamInitialized = false;
#endif
};

OpusOutputEncoder::OpusOutputEncoder() = default;

OpusOutputEncoder::~OpusOutputEncoder() {
#ifndef NO_XIPH_LIBS
  if (m_ogg != nullptr && m_ogg->streamInitialized) {
    ogg_stream_clear(&m_ogg->stream);
    m_ogg->streamInitialized = false;
  }
  if (m_encoder != nullptr) {
    opus_encoder_destroy(static_cast<OpusEncoder *>(m_encoder));
    m_encoder = nullptr;
  }
#endif
}

bool OpusOutputEncoder::initialize(int sampleRate, int channels) {
#ifndef NO_XIPH_LIBS
  if (m_initialized) {
    return true;
  }

  if (channels != 1 && channels != 2) {
    return false;
  }

  int application = OPUS_APPLICATION_AUDIO;
  int error = 0;
  OpusEncoder *encoder =
      opus_encoder_create(m_sampleRate, channels, application, &error);
  if (error != OPUS_OK || encoder == nullptr) {
    return false;
  }

  // The decoder's first output samples are this padding, not captured
  // audio: OpusHead tells players to skip them (RFC 7845 section 4.2).
  opus_int32 lookahead = 0;
  if (opus_encoder_ctl(encoder, OPUS_GET_LOOKAHEAD(&lookahead)) != OPUS_OK ||
      lookahead < 0 || lookahead > 0xFFFF) {
    opus_encoder_destroy(encoder);
    return false;
  }

  m_engineSampleRate = sampleRate;
  m_channels = channels;
  m_resamplerLastFrame.clear();
  m_resamplerPhase = 0.0;
  m_inputBuffer.clear();
  m_outputAccumulator.clear();
  m_packetCount = 0;
  m_packetGranulepos = 0;
  m_preSkip = static_cast<int>(lookahead);
  m_capturedFrames = 0;

  // Opus only supports 8/12/16/24/48 kHz. Always encode at 48 kHz and
  // resample the input when necessary.
  m_sampleRate = 48000;
  m_samplesPerFrame = m_sampleRate / 50;  // 20 ms frames.

  m_encoder = encoder;
  m_ogg = std::make_unique<OggState>();

#ifndef NO_XIPH_LIBS
  std::random_device rd;
  std::mt19937 gen(rd());
  std::uniform_int_distribution<opus_int32> dist(1, INT32_MAX);
  m_ogg->serial = dist(gen);
  if (ogg_stream_init(&m_ogg->stream, m_ogg->serial) != 0) {
    opus_encoder_destroy(static_cast<OpusEncoder *>(m_encoder));
    m_encoder = nullptr;
    m_ogg.reset();
    return false;
  }
  m_ogg->streamInitialized = true;

  // Write OpusHead packet.
  uint8_t head[19];
  std::memcpy(head, kOpusHeadMagic, 8);
  head[8] = 1;                        // version
  head[9] = static_cast<uint8_t>(channels);
  writeLE16(head + 10, static_cast<uint16_t>(m_preSkip));  // pre-skip
  writeLE32(head + 12, m_engineSampleRate);   // original sample rate
  writeLE16(head + 16, 0);            // output gain
  head[18] = 0;                       // channel mapping family (mono/stereo)

  ogg_packet headPacket;
  headPacket.packet = head;
  headPacket.bytes = sizeof(head);
  headPacket.b_o_s = 1;
  headPacket.e_o_s = 0;
  headPacket.granulepos = 0;
  headPacket.packetno = 0;
  ogg_stream_packetin(&m_ogg->stream, &headPacket);
  flushPages(true);

  // Write OpusTags packet.
  const char vendor[] = "flutter_soloud";
  const size_t vendorLen = sizeof(vendor) - 1;
  std::vector<uint8_t> tags(8 + 4 + vendorLen + 4);
  std::memcpy(tags.data(), kOpusTagsMagic, 8);
  writeLE32(tags.data() + 8, static_cast<uint32_t>(vendorLen));
  std::memcpy(tags.data() + 12, vendor, vendorLen);
  writeLE32(tags.data() + 12 + vendorLen, 0);  // user comment count

  ogg_packet tagsPacket;
  tagsPacket.packet = tags.data();
  tagsPacket.bytes = static_cast<long>(tags.size());
  tagsPacket.b_o_s = 0;
  tagsPacket.e_o_s = 0;
  tagsPacket.granulepos = 0;
  tagsPacket.packetno = 1;
  ogg_stream_packetin(&m_ogg->stream, &tagsPacket);
  flushPages(true);
#endif

  m_initialized = true;
  return true;
#else
  return false;
#endif
}

bool OpusOutputEncoder::encode(const float *input, size_t samples,
                               std::vector<uint8_t> &output) {
#ifndef NO_XIPH_LIBS
  if (!m_initialized || m_encoder == nullptr || input == nullptr ||
      samples == 0) {
    return false;
  }

  if (!resampleTo48k(input, samples)) {
    return false;
  }

  m_inputBuffer.insert(m_inputBuffer.end(), m_resampledBuffer.begin(),
                       m_resampledBuffer.end());
  m_capturedFrames +=
      static_cast<int64_t>(m_resampledBuffer.size() / m_channels);

  const size_t frameSamples = m_samplesPerFrame * m_channels;
  if (m_packetScratch.size() < 1275) {
    m_packetScratch.resize(1275);  // Max Opus packet size.
  }

  size_t consumedSamples = 0;
  while (m_inputBuffer.size() - consumedSamples >= frameSamples) {
    opus_int32 encodedBytes = opus_encode_float(
        static_cast<OpusEncoder *>(m_encoder),
        m_inputBuffer.data() + consumedSamples,
        static_cast<int>(m_samplesPerFrame), m_packetScratch.data(),
        static_cast<opus_int32>(m_packetScratch.size()));

    if (encodedBytes < 0) {
      if (consumedSamples > 0) {
        m_inputBuffer.erase(m_inputBuffer.begin(),
                            m_inputBuffer.begin() + consumedSamples);
      }
      return false;
    }

    // A page's granule position counts the samples decoded through the last
    // packet completed on it, this one included (RFC 7845 section 4): a decoder
    // must reject a first audio page whose position is smaller.
    m_packetGranulepos += m_samplesPerFrame;
    ogg_packet op;
    op.packet = m_packetScratch.data();
    op.bytes = encodedBytes;
    op.b_o_s = 0;
    op.e_o_s = 0;
    op.granulepos = m_packetGranulepos;
    op.packetno = 2 + m_packetCount;
    ogg_stream_packetin(&m_ogg->stream, &op);
    m_packetCount++;

    flushPages();

    consumedSamples += frameSamples;
  }

  if (consumedSamples > 0) {
    m_inputBuffer.erase(m_inputBuffer.begin(),
                        m_inputBuffer.begin() + consumedSamples);
  }

  output.swap(m_outputAccumulator);
  m_outputAccumulator.clear();
  return true;
#else
  (void)input;
  (void)samples;
  (void)output;
  return false;
#endif
}

bool OpusOutputEncoder::finalize(std::vector<uint8_t> &output) {
#ifndef NO_XIPH_LIBS
  if (!m_initialized || m_encoder == nullptr) {
    return false;
  }

  // Encode the remaining samples padded with silence, and keep going until
  // the stream decodes the last captured sample: it comes out pre-skip
  // samples after it went in. The end-of-stream granule position then
  // trims the padding, so a player plays exactly the captured samples
  // (RFC 7845 section 4.4).
  const size_t frameSamples = m_samplesPerFrame * m_channels;
  const int64_t endGranulepos = m_preSkip + m_capturedFrames;
  if (m_packetScratch.size() < 1275) {
    m_packetScratch.resize(1275);
  }
  std::vector<float> padded(frameSamples, 0.0f);
  bool last = false;
  while (!last) {
    std::fill(padded.begin(), padded.end(), 0.0f);
    const size_t take = std::min(m_inputBuffer.size(), frameSamples);
    std::copy(m_inputBuffer.begin(), m_inputBuffer.begin() + take,
              padded.begin());
    m_inputBuffer.erase(m_inputBuffer.begin(), m_inputBuffer.begin() + take);

    opus_int32 encodedBytes = opus_encode_float(
        static_cast<OpusEncoder *>(m_encoder), padded.data(),
        static_cast<int>(m_samplesPerFrame), m_packetScratch.data(),
        static_cast<opus_int32>(m_packetScratch.size()));
    if (encodedBytes <= 0) {
      break;
    }

    m_packetGranulepos += m_samplesPerFrame;
    last = m_inputBuffer.empty() && m_packetGranulepos >= endGranulepos;
    ogg_packet op;
    op.packet = m_packetScratch.data();
    op.bytes = encodedBytes;
    op.b_o_s = 0;
    op.e_o_s = last ? 1 : 0;
    op.granulepos = last ? endGranulepos : m_packetGranulepos;
    op.packetno = 2 + m_packetCount;
    ogg_stream_packetin(&m_ogg->stream, &op);
    m_packetCount++;
  }
  m_inputBuffer.clear();

  ogg_page page;
  while (ogg_stream_flush(&m_ogg->stream, &page) != 0) {
    m_outputAccumulator.insert(m_outputAccumulator.end(), page.header,
                               page.header + page.header_len);
    m_outputAccumulator.insert(m_outputAccumulator.end(), page.body,
                               page.body + page.body_len);
  }

  if (m_ogg != nullptr && m_ogg->streamInitialized) {
    ogg_stream_clear(&m_ogg->stream);
    m_ogg->streamInitialized = false;
  }

  opus_encoder_destroy(static_cast<OpusEncoder *>(m_encoder));
  m_encoder = nullptr;
  m_initialized = false;

  output.swap(m_outputAccumulator);
  m_outputAccumulator.clear();
  return true;
#else
  (void)output;
  return false;
#endif
}

#ifndef NO_XIPH_LIBS
bool OpusOutputEncoder::resampleTo48k(const float *input, size_t samples) {
  if (m_engineSampleRate == m_sampleRate) {
    m_resampledBuffer.assign(input, input + samples);
    zeroNaNs(m_resampledBuffer.data(), samples);
    return true;
  }

  const double ratio =
      static_cast<double>(m_engineSampleRate) / static_cast<double>(m_sampleRate);

  // Combine the last frame from the previous chunk with the new input so
  // interpolation is seamless across chunk boundaries.
  m_combineScratch.clear();
  m_combineScratch.reserve(m_resamplerLastFrame.size() + samples);
  if (!m_resamplerLastFrame.empty()) {
    m_combineScratch.insert(m_combineScratch.end(),
                            m_resamplerLastFrame.begin(),
                            m_resamplerLastFrame.end());
  }
  m_combineScratch.insert(m_combineScratch.end(), input, input + samples);
  zeroNaNs(m_combineScratch.data() + m_combineScratch.size() - samples,
           samples);

  const size_t combinedFrames = m_combineScratch.size() / m_channels;
  if (combinedFrames < 2) {
    m_resamplerLastFrame = m_combineScratch;
    m_resampledBuffer.clear();
    return true;
  }

  m_resampledBuffer.clear();
  const size_t estimatedOutFrames =
      static_cast<size_t>(static_cast<double>(combinedFrames) / ratio) + 2;
  m_resampledBuffer.reserve(estimatedOutFrames * m_channels);
  double phase = m_resamplerPhase;

  while (true) {
    const double inputFrame = phase;
    const size_t i0 = static_cast<size_t>(inputFrame);
    const size_t i1 = i0 + 1;
    if (i1 >= combinedFrames) {
      break;
    }

    const float frac = static_cast<float>(inputFrame - static_cast<double>(i0));
    const float invFrac = 1.0f - frac;
    for (int ch = 0; ch < m_channels; ++ch) {
      const float s0 = m_combineScratch[i0 * m_channels + ch];
      const float s1 = m_combineScratch[i1 * m_channels + ch];
      m_resampledBuffer.push_back(s0 * invFrac + s1 * frac);
    }
    phase += ratio;
  }

  // The loop stopped at the first position that needs a frame after this
  // block. Carry the block's last frame, which becomes frame 0 of the next
  // combined block, and rebase the phase on it.
  const size_t lastFrame = combinedFrames - 1;
  m_resamplerLastFrame.assign(
      m_combineScratch.begin() + lastFrame * m_channels,
      m_combineScratch.begin() + combinedFrames * m_channels);
  m_resamplerPhase = phase - static_cast<double>(lastFrame);

  return true;
}

void OpusOutputEncoder::flushPages(bool force) {
  ogg_page page;
  while (force ? ogg_stream_flush(&m_ogg->stream, &page) != 0
               : ogg_stream_pageout(&m_ogg->stream, &page) != 0) {
    m_outputAccumulator.insert(m_outputAccumulator.end(), page.header,
                               page.header + page.header_len);
    m_outputAccumulator.insert(m_outputAccumulator.end(), page.body,
                               page.body + page.body_len);
  }
}
#endif
