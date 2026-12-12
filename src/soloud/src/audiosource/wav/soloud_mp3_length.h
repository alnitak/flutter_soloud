// ###### flutter_soloud local patch (MP3 end of audio) ######
#pragma once

#include <climits>
#include <cstring>
#include "soloud_file.h"
#include "dr_mp3.h"

namespace SoLoud
{
	// dr_mp3 uses the Xing/Info frame count but ignores its byte count.
	// A frame followed by zero padding instead of another sync header or
	// EOF can be discarded, with the decoder scanning all the padding for
	// another frame. Limit both the initial refill and subsequent reads.
	// Call immediately after init, while the first frame is still present.
	// The byte count alone does: a tag may carry it without a frame count,
	// as dr_mp3 accepts.
	inline void limitMp3ToAudio(drmp3 &mp3, File *file = nullptr)
	{
		if (!mp3.isVBR && !mp3.isCBR)
			return;

		// The byte count includes the tag frame, but not a leading ID3v2
		// tag. Callback decoders have already skipped ID3 in their buffer.
		const bool memory = mp3.memory.pData != nullptr;
		const auto *frame = memory ? mp3.memory.pData : mp3.pData;
		size_t start = 0;
		if (memory)
		{
			if (mp3.streamStartOffset > mp3.memory.dataSize)
				return;
			if (mp3.streamStartOffset >= 10 && std::memcmp(frame, "ID3", 3) == 0)
			{
				for (int i = 6; i < 10; ++i)
					start = (start << 7) | (frame[i] & 0x7f);
				start += (frame[5] & 0x10) ? 20 : 10;
			}
			if (start >= mp3.streamStartOffset)
				return;
			frame += start;
		}
		else
		{
			if (!frame || mp3.dataConsumed > mp3.streamStartOffset)
				return;
			start = (size_t)(mp3.streamStartOffset - mp3.dataConsumed);
		}

		// The tag follows the MPEG header, optional CRC and side info.
		const auto frameSize = mp3.streamStartOffset - start;
		if (frameSize < 4 || frame[0] != 0xff)
			return;
		const bool mono = (frame[3] & 0xc0) == 0xc0;
		const bool mpeg1 = (frame[1] & 0x18) == 0x18;
		const unsigned int offset = 4 + ((frame[1] & 1) ? 0 : 2) +
			(mpeg1 ? (mono ? 17 : 32) : (mono ? 9 : 17));
		if (offset + 8 > frameSize)
			return;
		const auto *tag = frame + offset;
		if ((std::memcmp(tag, "Xing", 4) && std::memcmp(tag, "Info", 4)) ||
			(tag[7] & 2) == 0)
			return;
		// ###### flutter_soloud local patch (MP3 byte count alone) ######
		// After the frame count, when the tag has one.
		const unsigned int bytesAt = (tag[7] & 1) ? 12 : 8;
		if (offset + bytesAt + 4 > frameSize)
			return;
		const drmp3_uint64 bytes = ((drmp3_uint64)tag[bytesAt] << 24) |
			(tag[bytesAt + 1] << 16) | (tag[bytesAt + 2] << 8) | tag[bytesAt + 3];
		const drmp3_uint64 end = start + bytes;
		if (bytes <= frameSize || end >= mp3.streamLength)
			return;

		// A stale byte count can point into the audio, even at zeros inside
		// a frame. Every frame starts with a sync byte (0xff), and none is
		// longer than DRMP3_MAX_FREE_FORMAT_FRAME_SIZE: only zeros up to the
		// end of the stream, or for longer than any frame, are padding.
		// Checked once at open, never inside getAudio().
		static constexpr size_t kProbe = 4096;
		static_assert(kProbe > DRMP3_MAX_FREE_FORMAT_FRAME_SIZE,
			"zeros inside a frame never fill the probe");
		unsigned char probe[kProbe];
		const size_t n = mp3.streamLength - end < kProbe ?
			(size_t)(mp3.streamLength - end) : kProbe;
		// ###### flutter_soloud local patch (MP3 probe pointer) ######
		// Pointed into the decoder's buffer only when the probe is there:
		// past the buffer, even unread, the pointer is undefined.
		const unsigned char *after = probe;
		if (!memory && end + n > mp3.streamCursor)
		{
			if (!file || end > INT_MAX || file->pos() > INT_MAX)
				return;
			const int pos = (int)file->pos();
			file->seek((int)end);
			const auto got = file->read(probe, (unsigned int)n);
			file->seek(pos);
			if (got != n)
				return;
		}
		else
			after = frame + bytes;
		for (size_t i = 0; i < n; ++i)
			if (after[i] != 0)
				return;

		mp3.streamLength = end;
		if (memory)
			mp3.memory.dataSize = (size_t)end;
		else if (mp3.streamCursor > end)
		{
			mp3.dataSize = (size_t)(end - mp3.streamStartOffset);
			mp3.streamCursor = end;
		}
	}
}
