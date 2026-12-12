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
