// Regression test: a voice of a WavStream doesn't read what follows its audio.
//
// Past an MP3's or a FLAC's last frame, dr_mp3 and dr_flac look for another
// frame through whatever follows: zero padding, a tag dr_mp3 does not know
// about (any tag, for dr_flac), with its artwork. A voice that asked its
// decoder for more than the source's count read all of it in one getAudio(),
// inside the mix: 2.4 MB here. The voice now asks for no frame past the
// count, where it ends anyway.
//
// Each file (a FLAC, and an MP3 without a frame count, whose count comes from
// its frames) gets something after its audio: 2.4 MB of zeros, an APEv2 tag
// with a 2.4 MB picture, or an ID3v1 tag. A voice plays its last 3 s
// through a File that counts the bytes read from where the audio ended, and
// must read no more than a decoder's refill (64 KB) there, play to its
// source's count and end. Voices from disk (load) and from memory (loadMem)
// must also play to the count and end. With a tag, the source's count is
// the file's without it.
//
// Null backend, no audio hardware: voices are driven at the instance level.
// Build and run from the flutter_soloud repository root with:
//
//   ./test/common/wavstream_trailing_data_test.sh

#include "soloud.h"
#include "soloud_file.h"
#include "soloud_wavstream.h"

#include "../support/mp3_fixtures.h"
#include "../support/temp_dir.h"

#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

namespace {

int gFailures = 0;
int gAssertions = 0;

#define EXPECT(condition, format, ...) do { \
    ++gAssertions; \
    if (!(condition)) { \
        ++gFailures; \
        std::fprintf(stderr, "  FAIL [%s:%d] " format "\n", \
                     __FILE__, __LINE__, ##__VA_ARGS__); \
    } \
} while (0)

constexpr unsigned int kBlock = 512;
// What a decoder may read past the audio before it stops: one refill of
// dr_mp3's buffer (dr_flac reads less).
constexpr unsigned long long kMostPastTheAudio = 64 * 1024;
constexpr size_t kTailBytes = 2400 * 1024;

std::vector<unsigned char> readAll(const std::string &path) {
    std::ifstream in(path, std::ios::binary);
    return std::vector<unsigned char>((std::istreambuf_iterator<char>(in)),
                                      std::istreambuf_iterator<char>());
}

bool writeAll(const std::string &path, const std::vector<unsigned char> &bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(bytes.data()), (std::streamsize)bytes.size());
    return (bool)out;
}

void put32(std::vector<unsigned char> &out, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back((unsigned char)(v >> (8 * i)));
}

// An APEv2 tag: a header, one binary item (a picture of [pictureBytes]) and
// a footer, as foobar2000 or Mp3tag write one.
std::vector<unsigned char> apeTag(size_t pictureBytes) {
    std::vector<unsigned char> items;
    put32(items, (uint32_t)pictureBytes);
    put32(items, 1u << 1); // binary
    const char key[] = "Cover Art (Front)";
    items.insert(items.end(), key, key + sizeof(key));
    items.insert(items.end(), pictureBytes, 0xD8);
    auto frame = [&](uint32_t flags) {
        std::vector<unsigned char> f = {'A', 'P', 'E', 'T', 'A', 'G', 'E', 'X'};
        put32(f, 2000);
        put32(f, (uint32_t)items.size() + 32);
        put32(f, 1);
        put32(f, flags);
        f.insert(f.end(), 8, 0);
        return f;
    };
    std::vector<unsigned char> tag = frame(0xA0000000u);
    tag.insert(tag.end(), items.begin(), items.end());
    const std::vector<unsigned char> footer = frame(0x80000000u);
    tag.insert(tag.end(), footer.begin(), footer.end());
    return tag;
}

enum class Tail { Zeros, Ape, Id3v1 };

const char *tailName(Tail tail) {
    return tail == Tail::Zeros ? "2.4 MB of zeros" : tail == Tail::Ape ? "an APEv2 tag with a 2.4 MB picture"
                                                                       : "an ID3v1 tag";
}

// A file on disk that counts the bytes read at or past [audioEnd], in all
// and in the getAudio() call that read the most.
class CountingFile final : public SoLoud::File {
public:
    SoLoud::DiskFile disk;
    unsigned int audioEnd = 0;
    unsigned long long pastTheAudio = 0;
    unsigned long long inThisCall = 0;

    int eof() override { return disk.eof(); }
    unsigned int read(unsigned char *dst, unsigned int bytes) override {
        const unsigned int at = disk.pos();
        const unsigned int got = disk.read(dst, bytes);
        inThisCall += got;
        if (at + got > audioEnd)
            pastTheAudio += at + got - (at > audioEnd ? at : audioEnd);
        return got;
    }
    unsigned int length() override { return disk.length(); }
    void seek(int offset) override { disk.seek(offset); }
    unsigned int pos() override { return disk.pos(); }
};

struct Played {
    unsigned long long frames = 0;
    bool ended = false;
    unsigned long long mostInACall = 0;
};

// Plays a voice of [source] from its last 3 s to its end.
Played playTheEnd(SoLoud::WavStream &source, CountingFile *counting) {
    Played played;
    std::unique_ptr<SoLoud::AudioSourceInstance> voice(source.createInstance());
    voice->init(source, 0);
    const double rate = source.mBaseSamplerate;
    const unsigned int start = source.mSampleCount > 3 * rate ? source.mSampleCount - (unsigned int)(3 * rate) : 0;
    std::vector<float> scratch(kBlock * MAX_CHANNELS);
    // A quarter frame past [start]: the seek rounds to the nearest frame.
    voice->seek((start + 0.25) / rate, scratch.data(), (unsigned int)scratch.size());
    if (counting)
        counting->pastTheAudio = 0;
    std::vector<float> block(kBlock * MAX_CHANNELS);
    for (int guard = 0; guard < 100000; ++guard) {
        if (counting)
            counting->inThisCall = 0;
        const unsigned int got = voice->getAudio(block.data(), kBlock, kBlock);
        if (counting && counting->inThisCall > played.mostInACall)
            played.mostInACall = counting->inThisCall;
        played.frames += got;
        if (got < kBlock)
            break;
    }
    played.ended = voice->hasEnded();
    played.frames += start;
    return played;
}

void testUnknownFlacLength() {
    auto bytes = readAll("example/assets/audio/sample-FLAC.flac");
    EXPECT(bytes.size() >= 42, "FLAC STREAMINFO is missing");
    if (bytes.size() < 42)
        return;
    // Clear only STREAMINFO's 36-bit total_samples. Zero means unknown.
    unsigned int expected = 0;
    bytes[21] &= 0xf0;
    for (int i = 22; i <= 25; ++i) {
        expected = (expected << 8) | bytes[i];
        bytes[i] = 0;
    }
    SoLoud::WavStream source;
    EXPECT(source.loadMem(bytes.data(), (unsigned int)bytes.size(), true, true) == SoLoud::SO_NO_ERROR,
           "FLAC without a count loads");
    std::unique_ptr<SoLoud::AudioSourceInstance> voice(source.createInstance());
    voice->init(source, 0);
    std::vector<float> block(kBlock * MAX_CHANNELS);
    unsigned int frames = 0;
    while (!voice->hasEnded() && frames <= expected) {
        const auto got = voice->getAudio(block.data(), kBlock, kBlock);
        if (!got)
            break;
        frames += got;
    }
    EXPECT(expected && frames == expected && voice->hasEnded(),
           "unknown-length FLAC played %u of %u frames, ended %d", frames, expected, voice->hasEnded());
    voice->rewind();
    EXPECT(!voice->hasEnded() && voice->getAudio(block.data(), kBlock, kBlock) == kBlock,
           "unknown-length FLAC did not restart");
}

// An inaccurate byte field alone must not cut off a valid last frame.
void testStaleXingSize() {
    auto bytes = readAll("example/assets/audio/explosion.mp3");
    if (bytes.size() < 1024 || std::string(bytes.begin() + 36, bytes.begin() + 40) != "Xing") {
        EXPECT(false, "missing Xing fixture");
        return;
    }
    const unsigned int size = (unsigned int)bytes.size() / 2;
    for (int i = 0; i < 4; ++i)
        bytes[48 + i] = (unsigned char)(size >> (24 - 8 * i));
    SoLoud::WavStream source;
    EXPECT(source.loadMem(bytes.data(), (unsigned int)bytes.size(), true, true) == SoLoud::SO_NO_ERROR,
           "MP3 with an inaccurate Xing size loads");
    const auto audio = playTheEnd(source, nullptr);
    EXPECT(audio.frames == source.mSampleCount && audio.ended, "stale Xing size cut audio at %llu of %u",
           audio.frames, source.mSampleCount);
}

// A stale byte count can also land on zeros inside a frame. The frames go
// on after them, and the voices play to the real end.
void testZerosInsideAFrame() {
    const auto bytes = mp3WithZerosInsideAFrame(readAll("example/assets/audio/explosion.mp3"), true);
    if (bytes.empty()) {
        EXPECT(false, "missing Xing fixture");
        return;
    }
    const std::string path = testTempPath("zeros-inside-a-frame.mp3");
    EXPECT(!path.empty() && writeAll(path, bytes), "the MP3 is written");
    SoLoud::WavStream fromDisk;
    EXPECT(fromDisk.load(path.c_str()) == SoLoud::SO_NO_ERROR, "the MP3 loads from disk");
    const Played disk = playTheEnd(fromDisk, nullptr);
    EXPECT(disk.frames == fromDisk.mSampleCount && disk.ended,
           "zeros inside a frame, from disk: played %llu of %u frames, ended %d", disk.frames,
           fromDisk.mSampleCount, disk.ended);
    SoLoud::WavStream inMemory;
    EXPECT(inMemory.loadMem(bytes.data(), (unsigned int)bytes.size(), true, true) == SoLoud::SO_NO_ERROR,
           "the MP3 loads into memory");
    const Played memory = playTheEnd(inMemory, nullptr);
    EXPECT(memory.frames == inMemory.mSampleCount && memory.ended,
           "zeros inside a frame, from memory: played %llu of %u frames, ended %d", memory.frames,
           inMemory.mSampleCount, memory.ended);
}

void testFile(const std::string &asset, Tail tail) {
    const std::vector<unsigned char> audio = readAll(asset);
    EXPECT(!audio.empty(), "%s can be read", asset.c_str());
    if (audio.empty())
        return;
    SoLoud::WavStream plain;
    EXPECT(plain.loadMem(audio.data(), (unsigned int)audio.size(), true, true) == SoLoud::SO_NO_ERROR,
           "%s loads", asset.c_str());

    std::vector<unsigned char> bytes = audio;
    if (tail == Tail::Zeros) {
        bytes.insert(bytes.end(), kTailBytes, 0);
    } else if (tail == Tail::Ape) {
        const std::vector<unsigned char> tag = apeTag(kTailBytes);
        bytes.insert(bytes.end(), tag.begin(), tag.end());
    } else {
        const char tag[] = "TAG";
        bytes.insert(bytes.end(), tag, tag + 3);
        bytes.insert(bytes.end(), 125, 0);
    }
    const std::string path = testTempPath("trailing" + asset.substr(asset.rfind('.')));
    EXPECT(!path.empty() && writeAll(path, bytes), "%s: the copy is written", asset.c_str());
    if (path.empty())
        return;
    const std::string what = asset + " with " + tailName(tail);

    CountingFile counting;
    counting.audioEnd = (unsigned int)audio.size();
    EXPECT(counting.disk.open(path.c_str()) == SoLoud::SO_NO_ERROR, "%s: opens", what.c_str());
    SoLoud::WavStream throughFile;
    EXPECT(throughFile.loadFile(&counting) == SoLoud::SO_NO_ERROR, "%s: loads", what.c_str());
    // A tag is not audio. After zeros, an MP3's count may be a frame or a
    // few short of the file's alone: minimp3 drops a last frame that is not
    // followed by another frame's header.
    if (tail != Tail::Zeros)
        EXPECT(throughFile.mSampleCount == plain.mSampleCount, "%s: a count of %u, not %u", what.c_str(),
               throughFile.mSampleCount, plain.mSampleCount);
    const Played viaFile = playTheEnd(throughFile, &counting);
    std::printf("  %-60s read %llu bytes past the audio, at most %llu in one call\n", what.c_str(),
                counting.pastTheAudio, viaFile.mostInACall);
    EXPECT(counting.pastTheAudio <= kMostPastTheAudio, "%s: the voice read %llu bytes past the audio", what.c_str(),
           counting.pastTheAudio);
    EXPECT(viaFile.frames == throughFile.mSampleCount, "%s: played %llu of %u frames", what.c_str(), viaFile.frames,
           throughFile.mSampleCount);
    EXPECT(viaFile.ended, "%s: the voice ended", what.c_str());

    SoLoud::WavStream fromDisk;
    EXPECT(fromDisk.load(path.c_str()) == SoLoud::SO_NO_ERROR, "%s: loads from disk", what.c_str());
    const Played disk = playTheEnd(fromDisk, nullptr);
    EXPECT(disk.frames == fromDisk.mSampleCount && disk.ended, "%s from disk: played %llu of %u frames, ended %d",
           what.c_str(), disk.frames, fromDisk.mSampleCount, disk.ended);

    SoLoud::WavStream inMemory;
    EXPECT(inMemory.loadMem(bytes.data(), (unsigned int)bytes.size(), true, true) == SoLoud::SO_NO_ERROR,
           "%s: loads into memory", what.c_str());
    const Played memory = playTheEnd(inMemory, nullptr);
    EXPECT(memory.frames == inMemory.mSampleCount && memory.ended,
           "%s from memory: played %llu of %u frames, ended %d", what.c_str(), memory.frames, inMemory.mSampleCount,
           memory.ended);
}

} // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    testUnknownFlacLength();
    testStaleXingSize();
    testZerosInsideAFrame();
    // Info after ID3v2, and a Xing file shorter than the first refill.
    testFile("example/assets/audio/sample-MP3.mp3", Tail::Zeros);
    testFile("example/assets/audio/explosion.mp3", Tail::Zeros);
    // Also cover an MP3 without a Xing or Info frame, whose count
    // comes from its frames.
    const char *const assets[] = {
        "example/assets/audio/sample-FLAC.flac",
        "example/assets/audio/8_bit_mentality.mp3",
    };
    for (const char *asset : assets) {
        std::printf("%s\n", asset);
        for (Tail tail : {Tail::Zeros, Tail::Ape, Tail::Id3v1})
            testFile(asset, tail);
    }
    std::printf("%d assertions, %d failures\n", gAssertions, gFailures);
    return gFailures == 0 ? 0 : 1;
}
