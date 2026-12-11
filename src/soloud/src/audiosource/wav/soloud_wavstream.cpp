/*
SoLoud audio engine
Copyright (c) 2013-2018 Jari Komppa

This software is provided 'as-is', without any express or implied
warranty. In no event will the authors be held liable for any damages
arising from the use of this software.

Permission is granted to anyone to use this software for any purpose,
including commercial applications, and to alter it and redistribute it
freely, subject to the following restrictions:

   1. The origin of this software must not be misrepresented; you must not
   claim that you wrote the original software. If you use this software
   in a product, an acknowledgment in the product documentation would be
   appreciated but is not required.

   2. Altered source versions must be plainly marked as such, and must not be
   misrepresented as being the original software.

   3. This notice may not be removed or altered from any source
   distribution.
*/

#include <algorithm>
#include <cmath>
#include <new>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "soloud.h"
#include "dr_flac.h"
#include "dr_mp3.h"
#include "dr_wav.h"
#include "soloud_wavstream.h"
#include "soloud_file.h"
#include "../../../../simd/simd_pcm.h"
#include <vector>
#if !defined(NO_XIPH_LIBS)
#include "mb_ogg.h"
#endif

namespace SoLoud
{
	size_t drflac_read_func(void* pUserData, void* pBufferOut, size_t bytesToRead)
	{
		File *fp = (File*)pUserData;
		return fp->read((unsigned char*)pBufferOut, (unsigned int)bytesToRead);
	}

	size_t drmp3_read_func(void* pUserData, void* pBufferOut, size_t bytesToRead)
	{
		File *fp = (File*)pUserData;
		return fp->read((unsigned char*)pBufferOut, (unsigned int)bytesToRead);
	}

	size_t drwav_read_func(void* pUserData, void* pBufferOut, size_t bytesToRead)
	{
		File *fp = (File*)pUserData;
		return fp->read((unsigned char*)pBufferOut, (unsigned int)bytesToRead);
	}

	drflac_bool32 drflac_seek_func(void* pUserData, int offset, drflac_seek_origin origin)
	{
		File *fp = (File*)pUserData;
		if (origin == DRFLAC_SEEK_CUR)
			offset += (int)fp->pos();
		else if (origin == DRFLAC_SEEK_END)
			offset += (int)fp->length();
		if (offset < 0 || (unsigned int)offset > fp->length())
			return 0;
		fp->seek(offset);
		return 1;
	}

	drmp3_bool32 drmp3_seek_func(void* pUserData, int offset, drmp3_seek_origin origin)
	{
		File *fp = (File*)pUserData;
		if (origin == DRMP3_SEEK_CUR)
			offset += (int)fp->pos();
		else if (origin == DRMP3_SEEK_END)
			offset += (int)fp->length();
		if (offset < 0 || (unsigned int)offset > fp->length())
			return 0;
		fp->seek(offset);
		return 1;
	}

	drwav_bool32 drwav_seek_func(void* pUserData, int offset, drwav_seek_origin origin)
	{
		File *fp = (File*)pUserData;
		if (origin == DRWAV_SEEK_CUR)
			offset += (int)fp->pos();
		else if (origin == DRWAV_SEEK_END)
			offset += (int)fp->length();
		if (offset < 0 || (unsigned int)offset > fp->length())
			return 0;
		fp->seek(offset);
		return 1;
	}

	drflac_bool32 drflac_tell_func(void* pUserData, drflac_int64* pCursor)
	{
		File *fp = (File*)pUserData;
		*pCursor = fp->pos();
		return 1;
	}

	drmp3_bool32 drmp3_tell_func(void* pUserData, drmp3_int64* pCursor)
	{
		File *fp = (File*)pUserData;
		*pCursor = fp->pos();
		return 1;
	}

	drwav_bool32 drwav_tell_func(void* pUserData, drwav_int64* pCursor)
	{
		File *fp = (File*)pUserData;
		*pCursor = fp->pos();
		return 1;
	}

	WavStreamInstance::WavStreamInstance(WavStream *aParent)
	{
		mParent = aParent;
		mOffset = 0;
		mCodec.mOgg = 0;
		mCodec.mFlac = 0;
		mFile = 0;
		mStreamEnded = false;
		if (aParent->mMemFile)
		{
			MemoryFile *mf = new MemoryFile();
			mFile = mf;
			mf->openMem(aParent->mMemFile->getMemPtr(), aParent->mMemFile->length(), false, false);
		}
		else
		if (aParent->mFilename)
		{
			DiskFile *df = new DiskFile;
			if (df->open(aParent->mFilename) != SO_NO_ERROR)
			{
				delete df;
				mFile = 0;
				return;
			}
			mFile = df;
		}
		else
		if (aParent->mStreamFile)
		{
			mFile = aParent->mStreamFile;
			mFile->seek(0);
		}
		else
		{
			return;
		}
		
		// ###### flutter_soloud local patch (allocation failure) ######
		// The destructor does not run when the constructor throws
		// (std::bad_alloc while creating the decoder): release what was
		// made here, then rethrow.
		try
		{
			openCodec_internal();
		}
		catch (...)
		{
			switch (mParent->mFiletype)
			{
#if !defined(NO_XIPH_LIBS)
			case WAVSTREAM_OGG:
				delete mCodec.mOgg;
				break;
#endif
			case WAVSTREAM_FLAC:
				if (mCodec.mFlac)
					drflac_close(mCodec.mFlac);
				break;
			case WAVSTREAM_MP3:
				// Only reached when `new drmp3` threw: nothing to uninit.
				break;
			case WAVSTREAM_WAV:
				break;
			}
			mCodec.mOgg = 0;
			if (mFile != mParent->mStreamFile)
				delete mFile;
			mFile = 0;
			throw;
		}
	}

	void WavStreamInstance::openCodec_internal()
	{
		if (mFile)
		{
			if (mParent->mFiletype == WAVSTREAM_WAV)
			{
				mCodec.mWav = new drwav;
				if (!drwav_init(mCodec.mWav, drwav_read_func, drwav_seek_func, drwav_tell_func, (void*)mFile, NULL))
				{
					delete mCodec.mWav;
					mCodec.mWav = 0;
					if (mFile != mParent->mStreamFile)
						delete mFile;
					mFile = 0;
				}
			}
			else
#if !defined(NO_XIPH_LIBS)
			if (mParent->mFiletype == WAVSTREAM_OGG)
			{
				mCodec.mOgg = new MBOggDecoder();
				// ###### flutter_soloud local patch (chained opus length) ######
				// A voice never asks its decoder for the length, which
				// WavStream::loadogg() got once: skip the scan that finds it,
				// all of a chained Opus file, at every play().
				if (!mCodec.mOgg->open(mFile, false))
				{
					delete mCodec.mOgg;
					mCodec.mOgg = 0;
					if (mFile != mParent->mStreamFile)
						delete mFile;
					mFile = 0;
				}
			}
			else
#endif
			if (mParent->mFiletype == WAVSTREAM_FLAC)
			{
				mCodec.mFlac = drflac_open(drflac_read_func, drflac_seek_func, drflac_tell_func, (void*)mFile, NULL);
				if (!mCodec.mFlac)
				{
					if (mFile != mParent->mStreamFile)
						delete mFile;
					mFile = 0;
				}
			}
			else
			if (mParent->mFiletype == WAVSTREAM_MP3)
			{
				mCodec.mMp3 = new drmp3;
				if (!drmp3_init(mCodec.mMp3, drmp3_read_func, drmp3_seek_func, drmp3_tell_func, NULL, (void*)mFile, NULL))
				{
					delete mCodec.mMp3;
					mCodec.mMp3 = 0;
					if (mFile != mParent->mStreamFile)
						delete mFile;
					mFile = 0;
				}
				else
				if (mParent->mMp3SeekPoints)
				{
					// ###### flutter_soloud local patch (MP3 seek table) ######
					// Without a seek table, dr_mp3 seeks backwards by decoding the
					// file from its first frame up to the target, under the audio
					// mutex: a seek near the end of a song stalls the playback.
					// The table is the sound's (see WavStream::loadmp3), so
					// binding it reads nothing from the file.
					drmp3_bind_seek_table(mCodec.mMp3, mParent->mMp3SeekPointCount,
										  (drmp3_seek_point *)mParent->mMp3SeekPoints);
				}
			}
			else
			{
				if (mFile != mParent->mStreamFile)
					delete mFile;
				mFile = NULL;
				return;
			}
		}
	}

	WavStreamInstance::~WavStreamInstance()
	{
		switch (mParent->mFiletype)
		{
#if !defined(NO_XIPH_LIBS)
		case WAVSTREAM_OGG:
			if (mCodec.mOgg)
			{
				delete mCodec.mOgg;
			}
			break;
#endif
		case WAVSTREAM_FLAC:
			if (mCodec.mFlac)
			{
				drflac_close(mCodec.mFlac);
			}
			break;
		case WAVSTREAM_MP3:
			if (mCodec.mMp3)
			{
				drmp3_uninit(mCodec.mMp3);
				delete mCodec.mMp3;
				mCodec.mMp3 = 0;
			}
			break;
		case WAVSTREAM_WAV:
			if (mCodec.mWav)
			{
				drwav_uninit(mCodec.mWav);
				delete mCodec.mWav;
				mCodec.mWav = 0;
			}
			break;
		}
		if (mFile != mParent->mStreamFile)
		{
			delete mFile;
		}
	}

	unsigned int WavStreamInstance::getAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize)
	{
		unsigned int offset = 0;
		float tmp[512 * MAX_CHANNELS];
		if (mFile == NULL)
			return 0;
		// ###### flutter_soloud local patch (wavstream end of audio) ######
		// Ask an MP3's or a FLAC's decoder for no frame past the source's
		// count, where hasEnded() ends the voice anyway. Past its last frame
		// a decoder looks for another through whatever follows the audio
		// (padding, or a tag dr_mp3 does not know, or any tag for dr_flac),
		// and reads all of it in this call, inside the mix: megabytes for a
		// tag that holds artwork. A count of 0 (a FLAC whose STREAMINFO does
		// not give one) is not a limit.
		if ((mParent->mFiletype == WAVSTREAM_MP3 || mParent->mFiletype == WAVSTREAM_FLAC) &&
			mParent->mSampleCount > 0)
		{
			const unsigned int left = mOffset < mParent->mSampleCount ? mParent->mSampleCount - mOffset : 0;
			if (aSamplesToRead > left)
				aSamplesToRead = left;
			if (aSamplesToRead == 0)
				return 0;
		}
		switch (mParent->mFiletype)
		{
		case WAVSTREAM_FLAC:
			{
				const unsigned int srcCh = mCodec.mFlac->channels;
				std::vector<float> bigTmp;
				if (srcCh > MAX_CHANNELS)
					bigTmp.resize(512 * srcCh);
				float *decodeBuf = srcCh > MAX_CHANNELS ? bigTmp.data() : tmp;

				for (unsigned int i = 0; i < aSamplesToRead; i += 512)
				{
					unsigned int blockSize = (aSamplesToRead - i) > 512 ? 512 : aSamplesToRead - i;
					unsigned int got = (unsigned int)drflac_read_pcm_frames_f32(mCodec.mFlac, blockSize, decodeBuf);
					offset += got;
					if (got > 0)
					{
						if (srcCh == mChannels)
						{
							deinterleaveFloatsToPlanar(decodeBuf, aBuffer + i, aBufferSize, got, mChannels);
						}
						else
						{
							for (unsigned int j = 0; j < got; j++)
							{
								for (unsigned int k = 0; k < mChannels; k++)
								{
									aBuffer[k * aBufferSize + i + j] = decodeBuf[j * srcCh + k];
								}
							}
						}
					}
					if (got < blockSize)
					{
						mStreamEnded = mFile->eof() != 0;
						break;
					}
				}
				mOffset += offset;
				return offset;
			}
			break;
		case WAVSTREAM_MP3:
			{
				const unsigned int srcCh = mCodec.mMp3->channels;
				std::vector<float> bigTmp;
				if (srcCh > MAX_CHANNELS)
					bigTmp.resize(512 * srcCh);
				float *decodeBuf = srcCh > MAX_CHANNELS ? bigTmp.data() : tmp;

				for (unsigned int i = 0; i < aSamplesToRead; i += 512)
				{
					unsigned int blockSize = (aSamplesToRead - i) > 512 ? 512 : aSamplesToRead - i;
					unsigned int got = (unsigned int)drmp3_read_pcm_frames_f32(mCodec.mMp3, blockSize, decodeBuf);
					offset += got;
					if (got > 0)
					{
						if (srcCh == mChannels)
						{
							deinterleaveFloatsToPlanar(decodeBuf, aBuffer + i, aBufferSize, got, mChannels);
						}
						else
						{
							for (unsigned int j = 0; j < got; j++)
							{
								for (unsigned int k = 0; k < mChannels; k++)
								{
									aBuffer[k * aBufferSize + i + j] = decodeBuf[j * srcCh + k];
								}
							}
						}
					}
					if (got < blockSize)
					{
						mStreamEnded = mFile->eof() != 0 || (mCodec.mMp3 && mCodec.mMp3->atEnd != 0);
						break;
					}
				}
				mOffset += offset;
				return offset;
			}
		break;
#if !defined(NO_XIPH_LIBS)
		case WAVSTREAM_OGG:
			{
				if (aSamplesToRead > 0)
				{
					unsigned int got = mCodec.mOgg->read(aBuffer, aSamplesToRead, aBufferSize);
					offset += got;
					if (got == 0)
					{
						mStreamEnded = true;
						return offset;
					}
				}
				mOffset += offset;
				return offset;
			}
			break;
#endif
		case WAVSTREAM_WAV:
			{
				const unsigned int srcCh = mCodec.mWav->channels;
				std::vector<float> bigTmp;
				if (srcCh > MAX_CHANNELS)
					bigTmp.resize(512 * srcCh);
				float *decodeBuf = srcCh > MAX_CHANNELS ? bigTmp.data() : tmp;

				for (unsigned int i = 0; i < aSamplesToRead; i += 512)
				{
					unsigned int blockSize = (aSamplesToRead - i) > 512 ? 512 : aSamplesToRead - i;
					unsigned int got = (unsigned int)drwav_read_pcm_frames_f32(mCodec.mWav, blockSize, decodeBuf);
					offset += got;
					if (got > 0)
					{
						if (srcCh == mChannels)
						{
							deinterleaveFloatsToPlanar(decodeBuf, aBuffer + i, aBufferSize, got, mChannels);
						}
						else
						{
							for (unsigned int j = 0; j < got; j++)
							{
								for (unsigned int k = 0; k < mChannels; k++)
								{
									aBuffer[k * aBufferSize + i + j] = decodeBuf[j * srcCh + k];
								}
							}
						}
					}
					if (got < blockSize)
					{
						mStreamEnded = mFile->eof() != 0;
						break;
					}
				}
				mOffset += offset;
				return offset;
			}
			break;
		}
		return aSamplesToRead;
	}

	result WavStreamInstance::seek(double aSeconds, float *mScratch, unsigned int mScratchSize)
	{
		if (mCodec.mOgg)
		{
			int pos = (int)floor(mBaseSamplerate * aSeconds + 0.5);
			mStreamEnded = false;

			switch (mParent->mFiletype)
			{
#if !defined(NO_XIPH_LIBS)
			case WAVSTREAM_OGG:
				mCodec.mOgg->seek(pos);
				mOffset = pos;
				mStreamPosition = float(pos / mBaseSamplerate);
				return 0;
#endif
			case WAVSTREAM_FLAC:
				drflac_seek_to_pcm_frame(mCodec.mFlac, pos);
				mOffset = pos;
				mStreamPosition = float(pos / mBaseSamplerate);
				return 0;
			case WAVSTREAM_MP3:
				// Seeks from the nearest point of the seek table before
				// [pos] (see WavStream::loadmp3), or, when the table could
				// not be built, by decoding from the start of the file.
				drmp3_seek_to_pcm_frame(mCodec.mMp3, pos);
				mOffset = pos;
				mStreamPosition = float(pos / mBaseSamplerate);
				return 0;
			case WAVSTREAM_WAV:
				drwav_seek_to_pcm_frame(mCodec.mWav, pos);
				mOffset = pos;
				mStreamPosition = float(pos / mBaseSamplerate);
				return 0;
			default:
				break;
			}
		}
		else
		{
			return AudioSourceInstance::seek(aSeconds, mScratch, mScratchSize);
		}

		return NOT_IMPLEMENTED;
	}


	result WavStreamInstance::rewind()
	{
		switch (mParent->mFiletype)
		{
#if !defined(NO_XIPH_LIBS)
		case WAVSTREAM_OGG:
			if (mCodec.mOgg)
			{
				mCodec.mOgg->rewind();
			}
			break;
#endif
		case WAVSTREAM_FLAC:
			if (mCodec.mFlac)
			{
				drflac_seek_to_pcm_frame(mCodec.mFlac, 0);
			}
			break;
		case WAVSTREAM_MP3:
			if (mCodec.mMp3)
			{
				drmp3_seek_to_pcm_frame(mCodec.mMp3, 0);
			}
			break;
		case WAVSTREAM_WAV:
			if (mCodec.mWav)
			{
				drwav_seek_to_pcm_frame(mCodec.mWav, 0);
			}
			break;
		}
		mOffset = 0;
		mStreamPosition = 0.0f;
		mStreamEnded = false;
		return 0;
	}

	bool WavStreamInstance::hasEnded()
	{
		// ###### flutter_soloud local patch (wavstream missing file) ######
		// No file: it could not be opened (deleted or moved since the source
		// was loaded), or no decoder accepted it. getAudio() plays nothing,
		// so the voice ends instead of staying silent forever.
		if (mFile == NULL)
		{
			return 1;
		}
		// For OGG streams, use the stream ended flag since mSampleCount may not
		// match actual decoded samples (empty final page in OGG), and for OGG/FLAC
		// the STREAMINFO total_samples can be 0 so we must not check mOffset >= mSampleCount.
		// ###### flutter_soloud local patch (wavstream end of file) ######
		// The other formats set the flag too, when a read comes up short at
		// the end of the file: the file was truncated while the voice played,
		// or holds less than its header says, and mOffset would never reach
		// mSampleCount. A short read before the end of the file, at a frame
		// that does not decode, is not the end: the next read goes on after it.
		if (mParent->mFiletype == WAVSTREAM_OGG || mStreamEnded)
		{
			return mStreamEnded;
		}
		if (mOffset >= mParent->mSampleCount)
		{
			return 1;
		}
		return 0;
	}

	WavStream::WavStream()
	{
		mFilename = 0;
		mSampleCount = 0;
		mFiletype = WAVSTREAM_WAV;
		mMemFile = 0;
		mStreamFile = 0;
		mMp3SeekPoints = 0;
		mMp3SeekPointCount = 0;
	}
	
	WavStream::~WavStream()
	{
		// The voices, whose decoders read the seek table, end here.
		stop();
		delete[] mFilename;
		delete mMemFile;
		freeMp3SeekPoints();
	}

	void WavStream::freeMp3SeekPoints()
	{
		delete[] (drmp3_seek_point *)mMp3SeekPoints;
		mMp3SeekPoints = 0;
		mMp3SeekPointCount = 0;
	}
	
#define MAKEDWORD(a,b,c,d) (((d) << 24) | ((c) << 16) | ((b) << 8) | (a))

	result WavStream::loadwav(File * fp)
	{
		fp->seek(0);
		drwav decoder;

		if (!drwav_init(&decoder, drwav_read_func, drwav_seek_func, drwav_tell_func, (void*)fp, NULL))
			return FILE_LOAD_FAILED;

		mChannels = decoder.channels;
		if (mChannels > MAX_CHANNELS)
		{
			mChannels = MAX_CHANNELS;
		}

		mBaseSamplerate = (float)decoder.sampleRate;
		mSampleCount = (unsigned int)decoder.totalPCMFrameCount;
		mFiletype = WAVSTREAM_WAV;
		drwav_uninit(&decoder);

		return SO_NO_ERROR;
	}

	result WavStream::loadogg(File * fp)
	{
#if defined(NO_XIPH_LIBS)
		(void)fp;
        printf("[WavStream::loadogg] NO_XIPH_LIBS defined, returning FILE_LOAD_FAILED\n");
		return FILE_LOAD_FAILED;
#else
		fp->seek(0);
		MBOggDecoder decoder;
		if (!decoder.open(fp))
		{
            printf("[WavStream::loadogg] decoder.open failed\n");
			return FILE_LOAD_FAILED;
		}
		mChannels = decoder.getChannels();
		if (mChannels > MAX_CHANNELS)
		{
			mChannels = MAX_CHANNELS;
		}
		mBaseSamplerate = (float)decoder.getSampleRate();
		int samples = (int)decoder.getLengthInSamples();
		mFiletype = WAVSTREAM_OGG;
		mSampleCount = samples;
		return 0;
#endif
	}

	result WavStream::loadflac(File * fp)
	{
		fp->seek(0);
		drflac* decoder = drflac_open(drflac_read_func, drflac_seek_func, drflac_tell_func, (void*)fp, NULL);

		if (decoder == NULL)
			return FILE_LOAD_FAILED;
		
		mChannels = decoder->channels;
		if (mChannels > MAX_CHANNELS)
		{
			mChannels = MAX_CHANNELS;
		}

		mBaseSamplerate = (float)decoder->sampleRate;
		mSampleCount = (unsigned int)decoder->totalPCMFrameCount;
		mFiletype = WAVSTREAM_FLAC;
		drflac_close(decoder);

		return SO_NO_ERROR;
	}

	result WavStream::loadmp3(File * fp)
	{
		fp->seek(0);
		drmp3 decoder;
		if (!drmp3_init(&decoder, drmp3_read_func, drmp3_seek_func, drmp3_tell_func, NULL, (void*)fp, NULL))
			return FILE_LOAD_FAILED;


		mChannels = decoder.channels;
		if (mChannels > MAX_CHANNELS)
		{
			mChannels = MAX_CHANNELS;
		}

		drmp3_uint64 samples = drmp3_get_pcm_frame_count(&decoder);

		mBaseSamplerate = (float)decoder.sampleRate;
		mSampleCount = (unsigned int)samples;
		mFiletype = WAVSTREAM_MP3;

		// ###### flutter_soloud local patch (MP3 seek table) ######
		// The seek table that every voice of this sound binds to its decoder
		// (see WavStreamInstance::openCodec_internal). Building it parses the
		// frame headers of the file, without decoding the audio; it is done
		// here, once, and not when a voice starts, because it reads the whole
		// file. Four points a second keep a seek to decoding at most a
		// quarter of a second, in 24 bytes per point; at most 16384 points,
		// one every 0.7 s for a 3-hour file. Without memory for the table, or
		// when it cannot be built, the voices seek by decoding from the
		// start. A failure can leave [decoder] anywhere in the file: it is
		// closed below and no voice uses it.
		const double seconds = mBaseSamplerate > 0 ? (double)samples / mBaseSamplerate : 0;
		drmp3_uint32 count = (drmp3_uint32)std::min(16384.0, std::max(1.0, std::ceil(seconds * 4)));
		drmp3_seek_point *points = new (std::nothrow) drmp3_seek_point[count];
		if (points && drmp3_calculate_seek_points(&decoder, &count, points) && count > 0)
		{
			mMp3SeekPoints = points;
			mMp3SeekPointCount = count;
		}
		else
		{
			delete[] points;
		}
		drmp3_uninit(&decoder);

		return SO_NO_ERROR;
	}

	result WavStream::load(const char *aFilename)
	{
		delete[] mFilename;
		delete mMemFile;
		mMemFile = 0;
		mFilename = 0;
		mSampleCount = 0;
		DiskFile fp;
		int res = fp.open(aFilename);
		if (res != SO_NO_ERROR)
			return res;
		
		int len = (int)strlen(aFilename);
		mFilename = new char[len+1];		
		memcpy(mFilename, aFilename, len);
		mFilename[len] = 0;
		
		res = parse(&fp);

		if (res != SO_NO_ERROR)
		{
			delete[] mFilename;
			mFilename = 0;
			return res;
		}

		return 0;
	}

	result WavStream::loadMem(const unsigned char *aData, unsigned int aDataLen, bool aCopy, bool aTakeOwnership)
	{
		delete[] mFilename;
		delete mMemFile;
		mStreamFile = 0;
		mMemFile = 0;
		mFilename = 0;
		mSampleCount = 0;

		if (aData == NULL || aDataLen == 0)
		{
			if (aTakeOwnership && !aCopy && aData != NULL)
				delete[] aData;
			return INVALID_PARAMETER;
		}

		MemoryFile *mf = new MemoryFile();
		int res;
		// ###### flutter_soloud local patch (allocation failure) ######
		// Copying the data or parsing may throw std::bad_alloc: do not leak
		// the MemoryFile.
		try
		{
			res = mf->openMem(aData, aDataLen, aCopy, aTakeOwnership);
			if (res == SO_NO_ERROR)
				res = parse(mf);
		}
		catch (...)
		{
			delete mf;
			throw;
		}

		if (res != SO_NO_ERROR)
		{
			delete mf;
			return res;
		}

		mMemFile = mf;

		return 0;
	}

	result WavStream::loadToMem(const char *aFilename)
	{
		DiskFile df;
		int res = df.open(aFilename);
		if (res == SO_NO_ERROR)
		{
			res = loadFileToMem(&df);
		}
		return res;
	}

	result WavStream::loadFile(File *aFile)
	{
		delete[] mFilename;
		delete mMemFile;
		mStreamFile = 0;
		mMemFile = 0;
		mFilename = 0;
		mSampleCount = 0;

		int res = parse(aFile);

		if (res != SO_NO_ERROR)
		{
			return res;
		}

		mStreamFile = aFile;

		return 0;
	}

	result WavStream::loadFileToMem(File *aFile)
	{
		delete[] mFilename;
		delete mMemFile;
		mStreamFile = 0;
		mMemFile = 0;
		mFilename = 0;
		mSampleCount = 0;

		MemoryFile *mf = new MemoryFile();
		int res;
		// ###### flutter_soloud local patch (allocation failure) ######
		try
		{
			res = mf->openFileToMem(aFile);
			if (res == SO_NO_ERROR)
				res = parse(mf);
		}
		catch (...)
		{
			delete mf;
			throw;
		}

		if (res != SO_NO_ERROR)
		{
			delete mf;
			return res;
		}

		mMemFile = mf;

		return res;
	}


	result WavStream::parse(File *aFile)
	{
		// A table of the file loaded before, if any.
		freeMp3SeekPoints();
		int tag = aFile->read32();
		int res = SO_NO_ERROR;
		if (tag == MAKEDWORD('O', 'g', 'g', 'S'))
		{
            printf("[WavStream::parse] -> loadogg\n");
			res = loadogg(aFile);
		}
		else
		if (tag == MAKEDWORD('R', 'I', 'F', 'F'))
		{
            printf("[WavStream::parse] -> loadwav\n");
			res = loadwav(aFile);
		}
		else
		if (tag == MAKEDWORD('f', 'L', 'a', 'C'))
		{
            printf("[WavStream::parse] -> loadflac\n");
			res = loadflac(aFile);
		}
		else
		if (loadmp3(aFile) == SO_NO_ERROR)
		{
            printf("[WavStream::parse] -> loadmp3\n");
			res = SO_NO_ERROR;
		}
		else
		{
            printf("[WavStream::parse] -> FILE_LOAD_FAILED\n");
			res = FILE_LOAD_FAILED;
		}
		return res;
	}

	AudioSourceInstance *WavStream::createInstance()
	{
		return new WavStreamInstance(this);
	}

	double WavStream::getLength()
	{
		if (mBaseSamplerate == 0)
			return 0;
		return mSampleCount / mBaseSamplerate;
	}
};
