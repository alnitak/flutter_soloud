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

#ifndef SOLOUD_WAVSTREAM_H
#define SOLOUD_WAVSTREAM_H

#include <stdio.h>
#include <atomic>
#include <chrono>
#include <memory>
#include <vector>
#include "soloud.h"
#include "soloud_file.h"

namespace SoLoud { class MBOggDecoder; }
#ifndef dr_flac_h
struct drflac;
#endif
#ifndef dr_mp3_h
struct drmp3;
#endif
#ifndef dr_wav_h
struct drwav;
#endif

namespace SoLoud
{
	class WavStream;
	class File;

	// ###### flutter_soloud local patch (wavstream read-ahead) ######
	// A voice of a WavStream loaded from a file decodes inside the mix, on the
	// audio thread, and reads the file as it decodes. A read the page cache
	// can't serve waits on the storage there (on a phone, for it to wake from
	// its low-power state), and every voice waits with it: on a slow device
	// in the background that is long enough to underrun the output. So each
	// such voice reads through a ReadAheadFile: a thread of its own reads the
	// file ahead of the decoder into a ring of memory, and the audio thread
	// copies from there. The source keeps the file's first bytes (its head),
	// so a loop back to the start is served from memory too. A read the ring
	// can't serve yet (a seek to a part not read ahead, a reader that fell
	// behind) reads the file directly, on the audio thread. A source loaded
	// into memory (loadMem, loadToMem, loadFile) reads no file in the mix,
	// and has none of this. On the web (Emscripten) no reader is started: a
	// voice reads its file directly past the head.

	// Test knob: false makes new voices read the file directly, with no head
	// or reader.
	extern std::atomic<bool> gWavStreamReadAhead;
	// Reads on voices with a reader that the ring couldn't serve, so went to
	// the file on the reading thread, and their bytes. For tests.
	extern std::atomic<unsigned long long> gWavStreamReadAheadMisses;
	extern std::atomic<unsigned long long> gWavStreamReadAheadMissBytes;
	// Reader threads still running (each ends soon after its voice). For
	// tests.
	extern std::atomic<int> gWavStreamReadAheadReaders;
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
	// Test knob: microseconds every reader waits before each read, as slow
	// storage would make it. 0 (the default) waits for nothing. Only in the
	// test builds.
	extern std::atomic<unsigned int> gWavStreamReadAheadTestDelayUs;
	// Readers in that wait now, holding their file. For tests.
	extern std::atomic<int> gWavStreamReadAheadTestDelaying;
	// The times a voice with a head or a reader asked its file its size (a
	// call into the file system) once it had opened it. For tests.
	extern std::atomic<unsigned long long> gWavStreamReadAheadSizeQueries;
	// The bytes of the rings of the readers still running. For tests.
	extern std::atomic<unsigned long long> gWavStreamReadAheadRingBytes;
	// Reads on voices with neither a head nor a reader, every one of them
	// from the file on the reading thread, and none counted as a miss. For
	// tests.
	extern std::atomic<unsigned long long> gWavStreamReadAheadDirectReads;
	// Test hook: called with the file's name by a ReadAheadFile's open()
	// once it has opened the file and asked its length, before it asks which
	// file it is. Null (the default) calls nothing.
	extern std::atomic<void (*)(const char *)> gWavStreamReadAheadTestOpened;
#endif

	struct ReadAheadState;

	// Which file an open handle is (its device and inode; on Windows, its
	// volume's serial number and its file index), its size, and when it was
	// last written, to the nanosecond as far as the system keeps it. A head
	// records them, and a voice uses the head only if its own handle is that
	// file still.
	struct ReadAheadFileIdentity
	{
		unsigned long long size;
		long long modified; // In seconds,
		unsigned int modifiedNs; // and nanoseconds past them.
		unsigned long long device;
		unsigned long long inode;
	};
	// Fills aId for aFile. False if the system can't tell.
	bool readAheadFileIdentity(FILE *aFile, ReadAheadFileIdentity &aId);

	// A file's first bytes of audio (from its start, or from where its audio
	// starts past a long tag, such as an MP3's artwork), kept by its source,
	// and the file they were read from (which file it is, its size and when
	// it was last written), so a voice of a file replaced since doesn't play
	// them.
	struct ReadAheadHead
	{
		std::vector<unsigned char> bytes;
		// Where bytes[0] is in the file.
		unsigned int start;
		unsigned int fileLength;
		long long fileModified; // In seconds,
		unsigned int fileModifiedNs; // and nanoseconds past them.
		unsigned long long fileDevice;
		unsigned long long fileInode;
	};

	// Whether aHead was read from the file aId is now, and whether aA and aB
	// are one file, unchanged: the same file (device and inode), size and
	// time written. Never for a file index (inode) of all ones: Windows gives
	// that where the file system has no 64-bit index for the file (ReFS,
	// whose IDs are 128 bits), and any file of the same size and time on the
	// volume would match it.
	bool readAheadHeadIsOf(const ReadAheadHead &aHead, const ReadAheadFileIdentity &aId);
	bool readAheadSameFile(const ReadAheadFileIdentity &aA, const ReadAheadFileIdentity &aB);

	// A File over a file on disk for one voice, read ahead by a thread of its
	// own. Reads, seeks, pos() and eof() behave as DiskFile's do: eof() is
	// true once a read came short at the end, until the next seek (or
	// length()). The head and the reader hold the file as long as it was
	// when it opened; a file still being written (a download) that grows
	// past that is read on from the file, as a DiskFile reads it. length()
	// is the longest the file has been seen to be, and asks the file
	// nothing; currentLength(), and a read that reaches that length, ask it.
	// With no head and no reader (the knob off, or a file of 2 GB or more)
	// it is a DiskFile. Only one thread at a time may call it (the voice's,
	// under the audio mutex). Its destructor never waits, and frees no ring:
	// the reader lets go of the file and frees the ring by itself.
	class ReadAheadFile : public File
	{
	public:
		ReadAheadFile();
		virtual ~ReadAheadFile();
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		// Not copied: a copy would share the file handle, which both would
		// close, and an assignment would lose the reader it overwrote.
		ReadAheadFile(const ReadAheadFile &) = delete;
		ReadAheadFile &operator=(const ReadAheadFile &) = delete;
		// Opens aFilename. aHead: the file's first bytes, as its source read
		// them (may be null; not used if the file changed since). aRingBytes:
		// the ring's size; 0 reads the file directly, with no reader. A file
		// opened before is let go of first, its reader stopped, even if this
		// one fails to open.
		result open(const char *aFilename, std::shared_ptr<const ReadAheadHead> aHead, unsigned int aRingBytes);
		// Opens aSource's file for a voice of it: with its head, and a ring
		// sized for the file as it opened (aSource.readAheadBytes(length,
		// head's end)). A file changed since the source read its head (a
		// download that grew) uses no head, and gets the ring of a file
		// without one, not the source's.
		result open(const WavStream &aSource);
		virtual int eof();
		virtual unsigned int read(unsigned char *aDst, unsigned int aBytes);
		virtual unsigned int length();
		virtual unsigned int currentLength();
		virtual void seek(int aOffset);
		virtual unsigned int pos();
		// Whether a reader runs for it (one could be started, and the file
		// is longer than its head).
		bool isReadingAhead() const { return mState != nullptr; }

	private:
		// Stops the reader, as the destructor does (without waiting for
		// it), and lets go of the head and the file: as before any open().
		void close_internal();
		// aSource null: a ring of aRingBytes.
		result open_internal(const char *aFilename, std::shared_ptr<const ReadAheadHead> aHead,
							 const WavStream *aSource, unsigned int aRingBytes);
		unsigned int readFile_internal(unsigned char *aDst, unsigned int aBytes);
		void copyFromRing_internal(unsigned char *aDst, unsigned int aOffset, unsigned int aBytes);
		void requestFrom_internal(unsigned int aOffset);
		void publishReadPos_internal(unsigned int aOffset);
		void kick_internal(unsigned int aEnd);
		// Asks the file its size, and keeps it in mSeenLength if longer.
		void refreshLength_internal();

		DiskFile mDisk; // Reads the ring can't serve, on the caller's thread.
		// No head and no reader: every call is mDisk's.
		bool mDirect;
		std::shared_ptr<const ReadAheadHead> mHead;
		std::shared_ptr<ReadAheadState> mState;
		// The bytes the head holds, [mHeadStart, mHeadEnd): none without one.
		unsigned int mHeadStart;
		unsigned int mHeadEnd;
		// The file's length when it opened: what the head and the reader
		// hold. And its length as last seen: more once a read past it, or
		// currentLength(), found the file grown (length() reports it).
		unsigned int mLength;
		unsigned int mSeenLength;
		unsigned int mPos;
		bool mEof;
		// The request this voice made last: its generation, and the offset
		// the reader fills from.
		unsigned int mGeneration;
		unsigned int mBase;
		// Where this voice told the reader it reads from.
		unsigned int mReadPos;
		// Whether the disk handle is at mPos already.
		bool mDiskAtPos;
	};

	class WavStreamInstance : public AudioSourceInstance
	{
		WavStream *mParent;
		unsigned int mOffset;
		File *mFile;
		union codec
		{
			MBOggDecoder *mOgg;
			drflac *mFlac;
			drmp3 *mMp3;
			drwav *mWav;
		} mCodec;
		bool mStreamEnded; // Set to true when decoder reaches end of stream
		// Opens mCodec on mFile (constructor body; may throw std::bad_alloc).
		void openCodec_internal();
		
	public:
		WavStreamInstance(WavStream *aParent);
		virtual unsigned int getAudio(float *aBuffer, unsigned int aSamplesToRead, unsigned int aBufferSize);
		virtual result seek(double aSeconds, float* mScratch, unsigned int mScratchSize);
		virtual result rewind();
		virtual bool hasEnded();
		virtual ~WavStreamInstance();
	};

	enum WAVSTREAM_FILETYPE
	{
		WAVSTREAM_WAV = 0,
		WAVSTREAM_OGG = 1,
		WAVSTREAM_FLAC = 2,
		WAVSTREAM_MP3 = 3
	};

	class WavStream : public AudioSource
	{
		result loadwav(File *fp);
		result loadogg(File *fp);
		result loadflac(File *fp);
		result loadmp3(File *fp);
		void freeMp3SeekPoints();
	public:
		int mFiletype;
		char *mFilename;
		File *mMemFile;
		File *mStreamFile;
		unsigned int mSampleCount;
		// ###### flutter_soloud local patch (MP3 seek table) ######
		// The seek table of an MP3: mMp3SeekPointCount drmp3_seek_point,
		// built once by loadmp3() and bound to the decoder of every voice,
		// which only reads it. Null when the sound is not an MP3 or the
		// table could not be built: a voice then seeks by decoding from the
		// start of the file. Void because dr_mp3 declares the type without
		// a tag.
		void *mMp3SeekPoints;
		unsigned int mMp3SeekPointCount;
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		// The file's first bytes of audio, read by load() for every voice to
		// share (a voice keeps its own reference), and the file's length
		// then. Null and 0 for a source not loaded from a file.
		std::shared_ptr<const ReadAheadHead> mHead;
		unsigned int mFileLength;
		// Where the parser found the audio starts in the file (past its
		// headers and tags), where a loop restarts; 0 if it doesn't say.
		unsigned int mAudioStart;
		// The most its decoder may read for one mix, if more than usual: a
		// FLAC's biggest frames, as many as 50 ms of its audio takes; an Ogg
		// page at its biggest and the 4 KB read that finishes it. 0 if the
		// parser doesn't say. The head holds two of these, the ring four.
		unsigned int mLargestRead;
		// The ring a voice of this source reads ahead into: about eight
		// seconds of the file, and the whole of it past the head when that
		// fits (see soloud_wavstream.cpp). For the file as it loaded, with
		// its head; and for a voice's file of aFileLength bytes whose head
		// (none: 0) ends at aHeadEnd.
		unsigned int readAheadBytes() const;
		unsigned int readAheadBytes(unsigned int aFileLength, unsigned int aHeadEnd) const;
		void readHead_internal(DiskFile &aFile);
		void resetReadAhead_internal();

		WavStream();
		virtual ~WavStream();
		result load(const char *aFilename);
		result loadMem(const unsigned char *aData, unsigned int aDataLen, bool aCopy = false, bool aTakeOwnership = true);
		result loadToMem(const char *aFilename);
		result loadFile(File *aFile);
		result loadFileToMem(File *aFile);		
		virtual AudioSourceInstance *createInstance();
		time getLength();

	public:
		result parse(File *aFile);
	};
};

#endif