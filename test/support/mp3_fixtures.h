// MP3 files made for the native tests from an MPEG-1 Layer III file of the
// example's assets.
#pragma once

#include <algorithm>
#include <cstddef>
#include <vector>

// [mp3] (MPEG-1 Layer III, a Xing frame first, no ID3v2 tag) with 32 zero
// bytes in the main data of a frame in its middle. With [staleCount], the
// Xing byte count says the audio ends where the zeros start; the frames go
// on after them. Empty if [mp3] is not such a file.
inline std::vector<unsigned char> mp3WithZerosInsideAFrame(std::vector<unsigned char> mp3, bool staleCount)
{
    static const unsigned int kKbps[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const unsigned int kRates[4] = {44100, 48000, 32000, 0};
    const auto frameBytes = [&](size_t at) -> size_t {
        if (at + 4 > mp3.size() || mp3[at] != 0xff || (mp3[at + 1] & 0xfe) != 0xfa)
            return 0;
        const unsigned int kbps = kKbps[mp3[at + 2] >> 4];
        const unsigned int rate = kRates[(mp3[at + 2] >> 2) & 3];
        return kbps && rate ? 144000 * kbps / rate + ((mp3[at + 2] >> 1) & 1) : 0;
    };
    if (mp3.size() < 52 || mp3[36] != 'X' || mp3[37] != 'i' || mp3[38] != 'n' || mp3[39] != 'g' ||
        (mp3[43] & 2) == 0)
        return {};
    std::vector<size_t> frames;
    for (size_t at = 0, size; at < mp3.size(); at += size)
    {
        size = frameBytes(at);
        if (size == 0)
            return {};
        frames.push_back(at);
    }
    for (size_t i = frames.size() / 2; i + 2 < frames.size(); ++i)
    {
        if (frameBytes(frames[i]) < 160)
            continue;
        // Past the header and the side info (36 bytes at most for MPEG-1).
        const size_t zeros = frames[i] + 64;
        std::fill(mp3.begin() + zeros, mp3.begin() + zeros + 32, 0);
        if (staleCount)
            for (int b = 0; b < 4; ++b)
                mp3[48 + b] = (unsigned char)(zeros >> (24 - 8 * b));
        return mp3;
    }
    return {};
}

// [mp3] (MPEG Layer III, a Xing or Info frame first, after an ID3v2 tag or
// not) with its tag rewritten to carry a byte count and no frame count, as
// dr_mp3 accepts: the fields after the frame count move up four bytes, and
// the frame ends in four zeros instead. Empty if [mp3] has no such tag with
// both counts.
inline std::vector<unsigned char> mp3WithByteCountAlone(std::vector<unsigned char> mp3)
{
    size_t start = 0;
    if (mp3.size() >= 10 && mp3[0] == 'I' && mp3[1] == 'D' && mp3[2] == '3')
    {
        for (int i = 6; i < 10; ++i)
            start = (start << 7) | (mp3[i] & 0x7f);
        start += (mp3[5] & 0x10) ? 20 : 10;
    }
    if (start + 4 > mp3.size() || mp3[start] != 0xff || (mp3[start + 1] & 0xe6) != 0xe2)
        return {};
    const unsigned char *h = &mp3[start];
    const bool mpeg1 = (h[1] & 0x18) == 0x18;
    const bool mono = (h[3] & 0xc0) == 0xc0;
    static const unsigned int kKbps1[16] = {0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0};
    static const unsigned int kKbps2[16] = {0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0};
    static const unsigned int kRates[4] = {44100, 48000, 32000, 0};
    const unsigned int kbps = (mpeg1 ? kKbps1 : kKbps2)[h[2] >> 4];
    // MPEG-2 halves MPEG-1's rates, MPEG-2.5 quarters them.
    const unsigned int rate = kRates[(h[2] >> 2) & 3] >> (mpeg1 ? 0 : (h[1] & 0x10) ? 1 : 2);
    if (kbps == 0 || rate == 0)
        return {};
    const size_t frameEnd = start + (mpeg1 ? 144000 : 72000) * kbps / rate + ((h[2] >> 1) & 1);
    const size_t tag = start + 4 + ((h[1] & 1) ? 0 : 2) + (mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17));
    if (frameEnd > mp3.size() || tag + 16 > frameEnd)
        return {};
    const bool xing = mp3[tag] == 'X' && mp3[tag + 1] == 'i' && mp3[tag + 2] == 'n' && mp3[tag + 3] == 'g';
    const bool info = mp3[tag] == 'I' && mp3[tag + 1] == 'n' && mp3[tag + 2] == 'f' && mp3[tag + 3] == 'o';
    if ((!xing && !info) || (mp3[tag + 7] & 3) != 3)
        return {};
    mp3[tag + 7] &= ~1;
    std::copy(mp3.begin() + tag + 12, mp3.begin() + frameEnd, mp3.begin() + tag + 8);
    std::fill(mp3.begin() + frameEnd - 4, mp3.begin() + frameEnd, 0);
    return mp3;
}
