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

// ###### flutter_soloud local patch (wavstream read-ahead) ######
#include <thread>
#if defined(__APPLE__)
#include <sys/stat.h>
#include <dispatch/dispatch.h>
#include <pthread.h>
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <climits>
#else
#include <sys/stat.h>
#include <cerrno>
#include <ctime>
#include <pthread.h>
#include <semaphore.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "soloud.h"
#include "dr_flac.h"
#include "dr_mp3.h"
// ###### flutter_soloud local patch (MP3 end of audio) ######
#include "soloud_mp3_length.h"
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

	// ###### flutter_soloud local patch (wavstream read-ahead) ######
	// A decoder's seek to aOffset, from the file's start, from where it is
	// (aFromCurrent) or from its end (aFromEnd): false, and no move, if that
	// is before the start or past the end. The end is the file's length()
	// (for a ReadAheadFile, what it knows, asking the file nothing: its
	// decoder seeks on the audio thread at every loop and seek), asked of the
	// file (currentLength()) only for a seek from the end or past what it
	// knows: a file still being written (a download) may have grown.
	static bool seekDecoderFile(File *aFile, int aOffset, bool aFromCurrent, bool aFromEnd)
	{
		if (aFromCurrent)
			aOffset += (int)aFile->pos();
		else if (aFromEnd)
			aOffset += (int)aFile->currentLength();
		if (aOffset < 0)
			return false;
		if ((unsigned int)aOffset > aFile->length() && (unsigned int)aOffset > aFile->currentLength())
			return false;
		aFile->seek(aOffset);
		return true;
	}

	drflac_bool32 drflac_seek_func(void* pUserData, int offset, drflac_seek_origin origin)
	{
		return seekDecoderFile((File*)pUserData, offset, origin == DRFLAC_SEEK_CUR, origin == DRFLAC_SEEK_END) ? 1 : 0;
	}

	drmp3_bool32 drmp3_seek_func(void* pUserData, int offset, drmp3_seek_origin origin)
	{
		return seekDecoderFile((File*)pUserData, offset, origin == DRMP3_SEEK_CUR, origin == DRMP3_SEEK_END) ? 1 : 0;
	}

	drwav_bool32 drwav_seek_func(void* pUserData, int offset, drwav_seek_origin origin)
	{
		return seekDecoderFile((File*)pUserData, offset, origin == DRWAV_SEEK_CUR, origin == DRWAV_SEEK_END) ? 1 : 0;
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

	// ###### flutter_soloud local patch (wavstream read-ahead) ######
	// See the notes on ReadAheadFile in soloud_wavstream.h.

	std::atomic<bool> gWavStreamReadAhead(true);
	std::atomic<unsigned long long> gWavStreamReadAheadMisses(0);
	std::atomic<unsigned long long> gWavStreamReadAheadMissBytes(0);
	std::atomic<int> gWavStreamReadAheadReaders(0);
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
	std::atomic<unsigned int> gWavStreamReadAheadTestDelayUs(0);
	std::atomic<int> gWavStreamReadAheadTestDelaying(0);
	std::atomic<unsigned long long> gWavStreamReadAheadSizeQueries(0);
	std::atomic<unsigned long long> gWavStreamReadAheadRingBytes(0);
	std::atomic<unsigned long long> gWavStreamReadAheadDirectReads(0);
	std::atomic<void (*)(const char *)> gWavStreamReadAheadTestOpened(nullptr);
#endif

	namespace
	{
		// A voice reads about this much of the file ahead, in seconds of
		// playback at the file's average bitrate, within the bounds below.
		const double kReadAheadSeconds = 8.0;
		// dr_mp3 tops its buffer up to 64 KB whenever it holds under 16 KB:
		// the ring holds four times that at least, so one refill never
		// empties it.
		const unsigned int kReadAheadMinBytes = 256 * 1024;
		const unsigned int kReadAheadMaxBytes = 1024 * 1024;
		// A file whose part past the head fits in this is read ahead whole,
		// and stays: its loops and seeks never go to the disk again.
		const unsigned int kWholeFileMaxBytes = 1024 * 1024;
		// The head the source keeps: this much playback, within bounds. The
		// reader has as long as it takes to play to refill after a loop.
		const double kHeadSeconds = 2.0;
		const unsigned int kHeadMinBytes = 64 * 1024;
		const unsigned int kHeadMaxBytes = 512 * 1024;
		// Headers and tags up to this long are kept in the head with the
		// audio after them; past a longer one (an MP3's artwork), the head
		// starts where the audio does, where a loop restarts.
		const unsigned int kHeadPrefixMaxBytes = 64 * 1024;
		// The bytes a decoder may read for one mix, largest (WavStream's
		// mLargestRead, a FLAC's biggest frames): the head holds two of them,
		// the ring four, within these.
		const unsigned int kHeadLargestCap = 2 * 1024 * 1024;
		const unsigned int kReadAheadLargestCap = 4 * 1024 * 1024;
		// The most audio a voice decodes in one mix: SoLoud mixes 2048
		// frames at a time, about 46 ms at 44.1 kHz. A file of a high rate
		// gives it several of its frames.
		const double kMixSeconds = 0.05;
		// The most the reader reads at once.
		const unsigned int kReadAheadChunk = 64 * 1024;

		// A request (voice to reader) or a fill (reader to voice): a
		// generation and a file offset in one word, so the other thread
		// always reads a pair that belongs together. The voice starts a new
		// generation whenever it wants the reader to fill from elsewhere;
		// the reader drops what it read for an older one. Generations start
		// at 1, and the reader publishes none until it has seen one.
		const unsigned int kOffsetBits = 40;
		const unsigned long long kOffsetMask = (1ULL << kOffsetBits) - 1;
		const unsigned int kGenerationMask = (1u << (64 - kOffsetBits)) - 1;
		unsigned long long packWord(unsigned int aGeneration, unsigned int aOffset)
		{
			return ((unsigned long long)aGeneration << kOffsetBits) | aOffset;
		}
		unsigned int generationOf(unsigned long long aWord)
		{
			return (unsigned int)(aWord >> kOffsetBits);
		}
		unsigned int offsetOf(unsigned long long aWord)
		{
			return (unsigned int)(aWord & kOffsetMask);
		}

		// About aSeconds of a file of aLength bytes that plays for
		// aDuration seconds, within [aMin, aMax]; aMax if its length in time
		// isn't known.
		unsigned int bytesForSeconds(double aSeconds, unsigned int aLength, double aDuration, unsigned int aMin, unsigned int aMax)
		{
			if (!(aDuration > 0))
				return aMax;
			const double bytes = aLength / aDuration * aSeconds;
			if (bytes <= aMin)
				return aMin;
			if (bytes >= aMax)
				return aMax;
			return (unsigned int)bytes;
		}

		// SoLoud's File seeks to an int: a bigger file is only ever read
		// straight through, as a DiskFile.
		const unsigned long long kLargestReadAheadFile = 0x7FFFFFFF;

		// Wakes the reader from its voice. post() never blocks or takes a
		// lock (a counting semaphore), so the audio thread can call it, and
		// a post made before the reader waits is not lost (as NativeStream's
		// WakeSignal).
		class ReadAheadWake
		{
		public:
#if defined(__APPLE__)
			ReadAheadWake() : mSemaphore(dispatch_semaphore_create(0)) {}
			~ReadAheadWake()
			{
				if (mSemaphore)
					dispatch_release(mSemaphore);
			}
			bool valid() const { return mSemaphore != NULL; }
			void post() { dispatch_semaphore_signal(mSemaphore); }
			void wait(std::chrono::milliseconds aTimeout)
			{
				const int64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(aTimeout).count();
				if (dispatch_semaphore_wait(mSemaphore, dispatch_time(DISPATCH_TIME_NOW, ns)) == 0)
				{
					// Several posts wake it once: it looks at everything again.
					while (dispatch_semaphore_wait(mSemaphore, DISPATCH_TIME_NOW) == 0) {}
				}
			}

		private:
			dispatch_semaphore_t mSemaphore;
#elif defined(_WIN32)
			ReadAheadWake() : mSemaphore(CreateSemaphoreW(NULL, 0, LONG_MAX, NULL)) {}
			~ReadAheadWake()
			{
				if (mSemaphore)
					CloseHandle(mSemaphore);
			}
			bool valid() const { return mSemaphore != NULL; }
			void post() { ReleaseSemaphore(mSemaphore, 1, NULL); }
			void wait(std::chrono::milliseconds aTimeout)
			{
				if (WaitForSingleObject(mSemaphore, (DWORD)aTimeout.count()) == WAIT_OBJECT_0)
				{
					// Several posts wake it once: it looks at everything again.
					while (WaitForSingleObject(mSemaphore, 0) == WAIT_OBJECT_0) {}
				}
			}

		private:
			HANDLE mSemaphore;
#else
			ReadAheadWake() : mValid(sem_init(&mSemaphore, 0, 0) == 0) {}
			~ReadAheadWake()
			{
				if (mValid)
					sem_destroy(&mSemaphore);
			}
			bool valid() const { return mValid; }
			void post() { sem_post(&mSemaphore); }
			void wait(std::chrono::milliseconds aTimeout)
			{
				timespec deadline;
				clock_gettime(CLOCK_REALTIME, &deadline);
				const long long ns = deadline.tv_nsec +
					std::chrono::duration_cast<std::chrono::nanoseconds>(aTimeout).count();
				deadline.tv_sec += time_t(ns / 1000000000);
				deadline.tv_nsec = long(ns % 1000000000);
				int r;
				while ((r = sem_timedwait(&mSemaphore, &deadline)) != 0 && errno == EINTR) {}
				if (r == 0)
				{
					// Several posts wake it once: it looks at everything again.
					while (sem_trywait(&mSemaphore) == 0) {}
				}
			}

		private:
			sem_t mSemaphore;
			bool mValid;
#endif
		};
	}

	// Which file an open handle is, to tell whether a head read earlier is
	// still the file's head, and that two handles are on one file. The time
	// is to the nanosecond (on Windows, 100 ns) where the system keeps it,
	// so a file rewritten in place at its size within the same second is
	// told apart.
	bool readAheadFileIdentity(FILE *aFile, ReadAheadFileIdentity &aId)
	{
		if (!aFile)
			return false;
#if defined(_WIN32)
		// _fstat64() gives neither a device nor an inode for an open file.
		const HANDLE handle = (HANDLE)_get_osfhandle(_fileno(aFile));
		BY_HANDLE_FILE_INFORMATION info;
		if (handle == INVALID_HANDLE_VALUE || !GetFileInformationByHandle(handle, &info))
			return false;
		aId.size = ((unsigned long long)info.nFileSizeHigh << 32) | info.nFileSizeLow;
		// In 100 ns since 1601.
		const unsigned long long written =
			((unsigned long long)info.ftLastWriteTime.dwHighDateTime << 32) | info.ftLastWriteTime.dwLowDateTime;
		aId.modified = (long long)(written / 10000000ULL);
		aId.modifiedNs = (unsigned int)(written % 10000000ULL) * 100u;
		aId.device = info.dwVolumeSerialNumber;
		aId.inode = ((unsigned long long)info.nFileIndexHigh << 32) | info.nFileIndexLow;
#else
		struct stat st;
		if (fstat(fileno(aFile), &st) != 0)
			return false;
		aId.size = (unsigned long long)st.st_size;
		aId.modified = (long long)st.st_mtime;
#if defined(__APPLE__)
		aId.modifiedNs = (unsigned int)st.st_mtimespec.tv_nsec;
#else
		aId.modifiedNs = (unsigned int)st.st_mtim.tv_nsec;
#endif
		aId.device = (unsigned long long)st.st_dev;
		aId.inode = (unsigned long long)st.st_ino;
#endif
		return true;
	}

	namespace
	{
		// Whether an identity tells which file it is: not with a file index
		// of all ones, Windows' index for a file the file system has none of
		// 64 bits for (ReFS, whose file IDs are 128 bits), nor with 0, which
		// some file systems give when they have no ID. Two files of the
		// same size and time written on the volume would have the same
		// identity.
		bool identityKnown(unsigned long long aInode)
		{
			return aInode != ~0ULL && aInode != 0;
		}
	}

	// Whether aHead was read from the file aId is now: the same file, size
	// and time written. That time may also have gone back to its second or
	// its microsecond, and no further: setting a file's access time (as an
	// app's cache may whenever it uses a file) writes its time written back
	// too, on some systems to the microsecond or the second only. A write
	// since can't make it either, being later.
	bool readAheadHeadIsOf(const ReadAheadHead &aHead, const ReadAheadFileIdentity &aId)
	{
		if (!identityKnown(aId.inode) || aHead.fileLength != aId.size || aHead.fileModified != aId.modified ||
			aHead.fileDevice != aId.device || aHead.fileInode != aId.inode)
			return false;
		return aId.modifiedNs == aHead.fileModifiedNs || aId.modifiedNs == 0 ||
			   aId.modifiedNs == aHead.fileModifiedNs - aHead.fileModifiedNs % 1000;
	}

	bool readAheadSameFile(const ReadAheadFileIdentity &aA, const ReadAheadFileIdentity &aB)
	{
		return identityKnown(aA.inode) && aA.device == aB.device && aA.inode == aB.inode && aA.size == aB.size &&
			   aA.modified == aB.modified && aA.modifiedNs == aB.modifiedNs;
	}

	// Shared by a voice's ReadAheadFile and its reader thread; whichever
	// lets go of it last frees it.
	struct ReadAheadState
	{
		ReadAheadState(unsigned int aCapacity, unsigned int aLength)
			: ring(new unsigned char[aCapacity]), capacity(aCapacity), length(aLength)
		{
		}

		// The file's bytes from some offset on: the byte at offset o is at
		// ring[o % capacity].
		std::unique_ptr<unsigned char[]> ring;
		const unsigned int capacity;
		const unsigned int length;
		// The voice's latest request: fill from this offset, in this
		// generation.
		std::atomic<unsigned long long> request{0};
		// The reader's fill: in this generation, the bytes from the
		// request's offset up to this offset are in the ring.
		std::atomic<unsigned long long> filled{0};
		// Where the voice reads from now. The reader writes only past the
		// bytes from here on that it filled, so it never writes over what the
		// voice may read: it fills up to readPos + capacity.
		std::atomic<unsigned int> readPos{0};
		std::atomic<bool> stop{false};
		ReadAheadWake wake;
	};

	namespace
	{
		// The most the reader reads in one go from aEnd on: never past the
		// end of the file, and a quarter of the ring at most, so it reads
		// again while three quarters of the ring are still ahead of the
		// voice (with a ring no bigger than one read, it could only read once
		// the voice had nothing left).
		unsigned int readAheadStep(const ReadAheadState &aState, unsigned int aEnd)
		{
			if (aEnd >= aState.length)
				return 0;
			unsigned int step = aState.length - aEnd;
			if (step > kReadAheadChunk)
				step = kReadAheadChunk;
			const unsigned int quarter = aState.capacity / 4 > 0 ? aState.capacity / 4 : 1;
			if (step > quarter)
				step = quarter;
			return step;
		}

		// Opens aFile on aFilename, as DiskFile::open() does. On Windows the
		// handle shares deleting (and renaming), which _wfopen's doesn't:
		// the reader's handle outlives its voice's stop for as long as a read
		// in flight takes, and a voice the render-ahead keeps after its stop
		// keeps its own, and the app can delete the file all the same, as on
		// other systems.
		result openSharedFile(DiskFile &aFile, const char *aFilename)
		{
#if defined(_WIN32)
			if (!aFilename)
				return INVALID_PARAMETER;
			const int wideLength = MultiByteToWideChar(CP_UTF8, 0, aFilename, -1, NULL, 0);
			if (wideLength == 0)
				return FILE_NOT_FOUND;
			std::unique_ptr<wchar_t[]> wide(new (std::nothrow) wchar_t[wideLength]);
			if (!wide || MultiByteToWideChar(CP_UTF8, 0, aFilename, -1, wide.get(), wideLength) == 0)
				return FILE_NOT_FOUND;
			const HANDLE handle = CreateFileW(wide.get(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
											  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
			if (handle == INVALID_HANDLE_VALUE)
				return FILE_NOT_FOUND;
			const int fd = _open_osfhandle((intptr_t)handle, _O_RDONLY | _O_BINARY);
			if (fd == -1)
			{
				CloseHandle(handle);
				return FILE_NOT_FOUND;
			}
			// Closing the descriptor or the FILE closes the handle.
			FILE *file = _fdopen(fd, "rb");
			if (!file)
			{
				_close(fd);
				return FILE_NOT_FOUND;
			}
			if (aFile.mFileHandle)
				fclose(aFile.mFileHandle);
			aFile.mFileHandle = file;
			return SO_NO_ERROR;
#else
			return aFile.open(aFilename);
#endif
		}

#if !defined(__EMSCRIPTEN__)
		// How long the reader sleeps with nothing to do before it looks
		// again. Its voice wakes it whenever it makes room, seeks or goes, so
		// this is only a safety net.
		const std::chrono::milliseconds kReadAheadIdleWait(1000);
		// How long it waits after a read that got nothing before it tries
		// again.
		const std::chrono::milliseconds kReadAheadRetryWait(100);

		// Best effort: as urgent as the audio thread on Android
		// (ANDROID_PRIORITY_AUDIO), so the reader of an app in the background
		// keeps ahead of its voice; user initiated on Apple; as created
		// elsewhere. Named for traces.
		void setReaderThreadPriority()
		{
#if defined(__APPLE__)
			pthread_setname_np("SoLoudReadAhead");
			pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
#elif !defined(_WIN32)
			pthread_setname_np(pthread_self(), "SoLoudReadAhead");
			setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), -16);
#endif
		}

		// Fills the ring ahead of the voice until the voice goes. Owns its
		// own handle on the file, so it never shares a position with the
		// voice's.
		void readAheadMain(std::shared_ptr<ReadAheadState> aState, DiskFile *aFile)
		{
			std::unique_ptr<DiskFile> file(aFile);
			ReadAheadState &s = *aState;
			setReaderThreadPriority();
			unsigned int generation = 0;
			unsigned int end = 0;
			while (!s.stop.load(std::memory_order_acquire))
			{
				const unsigned long long request = s.request.load(std::memory_order_acquire);
				if (generationOf(request) != generation)
				{
					generation = generationOf(request);
					end = offsetOf(request);
					s.filled.store(packWord(generation, end), std::memory_order_release);
				}
				// Loaded after the request: the voice moves where it reads
				// before it asks for a new generation, so this is at least as
				// new as the request.
				const unsigned int readPos = s.readPos.load(std::memory_order_acquire);
				const unsigned int step = readAheadStep(s, end);
				const long long room = (long long)readPos + s.capacity - end;
				if (step == 0 || room < (long long)step)
				{
					s.wake.wait(kReadAheadIdleWait);
					continue;
				}
				const unsigned int slot = end % s.capacity;
				const unsigned int first = step < s.capacity - slot ? step : s.capacity - slot;
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
				const unsigned int delayUs = gWavStreamReadAheadTestDelayUs.load(std::memory_order_relaxed);
				if (delayUs > 0)
				{
					gWavStreamReadAheadTestDelaying.fetch_add(1, std::memory_order_acq_rel);
					std::this_thread::sleep_for(std::chrono::microseconds(delayUs));
					gWavStreamReadAheadTestDelaying.fetch_sub(1, std::memory_order_acq_rel);
				}
#endif
				file->seek((int)end);
				unsigned int got = file->read(s.ring.get() + slot, first);
				if (got == first && step > first)
					got += file->read(s.ring.get(), step - first);
				if (got == 0)
				{
					// Gone shorter, or the read failed: the voice reads the
					// file itself meanwhile.
					s.wake.wait(kReadAheadRetryWait);
					continue;
				}
				// A new request while reading: the voice reads elsewhere now,
				// and won't read the ring until this thread fills for it.
				if (generationOf(s.request.load(std::memory_order_acquire)) != generation)
					continue;
				end += got;
				s.filled.store(packWord(generation, end), std::memory_order_release);
			}
			// The voice lets go of the state just after it stops this
			// thread: wait for it, so the ring is freed here and never on the
			// audio thread.
			while (aState.use_count() > 1)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
			gWavStreamReadAheadRingBytes.fetch_sub(s.capacity, std::memory_order_acq_rel);
#endif
			aState.reset();
			file.reset();
			gWavStreamReadAheadReaders.fetch_sub(1, std::memory_order_acq_rel);
		}
#endif
	}

	ReadAheadFile::ReadAheadFile()
		: mDirect(true), mHeadStart(0), mHeadEnd(0), mLength(0), mSeenLength(0), mPos(0), mEof(false), mGeneration(0),
		  mBase(0), mReadPos(0), mDiskAtPos(false)
	{
	}

	ReadAheadFile::~ReadAheadFile()
	{
		close_internal();
	}

	void ReadAheadFile::close_internal()
	{
		if (mState)
		{
			mState->stop.store(true, std::memory_order_release);
			mState->wake.post();
			// The reader waits for this before it frees the ring.
			mState.reset();
		}
		mHead.reset();
		mHeadStart = 0;
		mHeadEnd = 0;
		mDirect = true;
		mLength = 0;
		mSeenLength = 0;
		mPos = 0;
		mEof = false;
		mGeneration = 0;
		mBase = 0;
		mReadPos = 0;
		mDiskAtPos = false;
		if (mDisk.mFileHandle)
		{
			fclose(mDisk.mFileHandle);
			mDisk.mFileHandle = 0;
		}
	}

	result ReadAheadFile::open(const char *aFilename, std::shared_ptr<const ReadAheadHead> aHead, unsigned int aRingBytes)
	{
		return open_internal(aFilename, aHead, nullptr, aRingBytes);
	}

	result ReadAheadFile::open(const WavStream &aSource)
	{
		return open_internal(aSource.mFilename, aSource.mHead, &aSource, 0);
	}

	result ReadAheadFile::open_internal(const char *aFilename, std::shared_ptr<const ReadAheadHead> aHead,
										const WavStream *aSource, unsigned int aRingBytes)
	{
		// Opened before: its reader stops, and nothing of that file stays
		// (its head would serve this one's start).
		close_internal();
		result res = openSharedFile(mDisk, aFilename);
		if (res != SO_NO_ERROR)
			return res;
		mLength = mDisk.length();
		mSeenLength = mLength;
		mPos = 0;
		mEof = false;
		mDiskAtPos = true;
		mDirect = true;
		if (!gWavStreamReadAhead.load(std::memory_order_relaxed))
			return SO_NO_ERROR;
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
		if (void (*opened)(const char *) = gWavStreamReadAheadTestOpened.load(std::memory_order_acquire))
			opened(aFilename);
#endif
		ReadAheadFileIdentity id;
		if (!readAheadFileIdentity(mDisk.mFileHandle, id) || id.size > kLargestReadAheadFile)
			return SO_NO_ERROR;
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		// One size for the length and the identity, the identity's: a file
		// still being written (a download) may have grown since its length
		// was asked, and the head, the ring and the reader hold it as it is
		// now. Both were asked of this handle, so of the same file.
		mLength = (unsigned int)id.size;
		mSeenLength = mLength;

		// The head only if the file is the one it was read from.
		if (aHead && readAheadHeadIsOf(*aHead, id) && !aHead->bytes.empty() && aHead->start < mLength)
		{
			mHead = aHead;
			mHeadStart = aHead->start;
			mHeadEnd = mLength - mHeadStart < aHead->bytes.size() ? mLength : mHeadStart + (unsigned int)aHead->bytes.size();
		}

		// The ring for the file as it is: a file changed since its source
		// read its head (a download that grew past it) has no head here, and
		// the ring its source would give such a voice is too small for it
		// (none, if the head held all the file was then).
		if (aSource)
			aRingBytes = aSource->readAheadBytes(mLength, mHeadEnd);

#if !defined(__EMSCRIPTEN__)
		// Without a reader, every read past the head goes to the file.
		do
		{
			if (aRingBytes == 0 || mHeadEnd >= mLength)
				break;
			std::unique_ptr<DiskFile> readerFile(new (std::nothrow) DiskFile);
			if (!readerFile || openSharedFile(*readerFile, aFilename) != SO_NO_ERROR)
				break;
			// Opened by name again: the same file only if it is the very
			// one, unchanged (not one put in its place, or written, since).
			// Otherwise it changed while this opened, or its identity can't
			// tell (readAheadSameFile): no head either, and no reader.
			ReadAheadFileIdentity readerId;
			if (!readAheadFileIdentity(readerFile->mFileHandle, readerId) || !readAheadSameFile(readerId, id))
			{
				mHead.reset();
				mHeadStart = 0;
				mHeadEnd = 0;
				break;
			}
			// It reads big chunks into the ring: stdio's buffer would only
			// copy them twice.
			setvbuf(readerFile->mFileHandle, NULL, _IONBF, 0);
			std::shared_ptr<ReadAheadState> state;
			try
			{
				state = std::make_shared<ReadAheadState>(aRingBytes, mLength);
			}
			catch (...)
			{
				break;
			}
			if (!state->wake.valid())
				break;
			// It fills from the head's end (from the start without one).
			mGeneration = 1;
			mBase = mHeadEnd;
			mReadPos = mHeadEnd;
			state->readPos.store(mBase, std::memory_order_relaxed);
			state->request.store(packWord(mGeneration, mBase), std::memory_order_relaxed);
			gWavStreamReadAheadReaders.fetch_add(1, std::memory_order_acq_rel);
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
			gWavStreamReadAheadRingBytes.fetch_add(state->capacity, std::memory_order_acq_rel);
#endif
			try
			{
				// The thread's start publishes the state to it.
				std::thread(readAheadMain, state, readerFile.get()).detach();
				readerFile.release();
			}
			catch (...)
			{
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
				gWavStreamReadAheadRingBytes.fetch_sub(state->capacity, std::memory_order_acq_rel);
#endif
				gWavStreamReadAheadReaders.fetch_sub(1, std::memory_order_acq_rel);
				mGeneration = 0;
				break;
			}
			mState = state;
		} while (false);
#else
		(void)aRingBytes;
#endif
		mDirect = !mHead && !mState;
		return SO_NO_ERROR;
	}

	int ReadAheadFile::eof()
	{
		if (mDirect)
			return mDisk.eof();
		return mEof ? 1 : 0;
	}

	unsigned int ReadAheadFile::length()
	{
		if (mDirect)
			return mDisk.length();
		// As DiskFile's: its seeks to the end and back clear eof(), the
		// file's own too (the next read from it seeks first).
		mEof = false;
		mDiskAtPos = false;
		// The longest the file has been seen to be, asking the file nothing:
		// the decoders check every seek against the length, on the audio
		// thread at every loop and seek, and the voice asks the file nothing
		// in the mix while what it reads is in memory. currentLength() asks.
		return mSeenLength;
	}

	unsigned int ReadAheadFile::currentLength()
	{
		if (mDirect)
			return mDisk.length();
		mEof = false;
		mDiskAtPos = false;
		// As DiskFile's length(): the file's length now, one fstat. A file
		// still being written (a download) may have grown since a read last
		// reached its end. It never shrinks: what a read saw stays.
		refreshLength_internal();
		return mSeenLength;
	}

	void ReadAheadFile::refreshLength_internal()
	{
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
		gWavStreamReadAheadSizeQueries.fetch_add(1, std::memory_order_relaxed);
#endif
		ReadAheadFileIdentity id;
		if (readAheadFileIdentity(mDisk.mFileHandle, id) && id.size > mSeenLength)
			mSeenLength = id.size < kLargestReadAheadFile ? (unsigned int)id.size : (unsigned int)kLargestReadAheadFile;
	}

	unsigned int ReadAheadFile::pos()
	{
		if (mDirect)
			return mDisk.pos();
		return mPos;
	}

	void ReadAheadFile::publishReadPos_internal(unsigned int aOffset)
	{
		mReadPos = aOffset;
		mState->readPos.store(aOffset, std::memory_order_release);
	}

	void ReadAheadFile::requestFrom_internal(unsigned int aOffset)
	{
		mGeneration = (mGeneration + 1) & kGenerationMask;
		if (mGeneration == 0)
			mGeneration = 1;
		mBase = aOffset;
		// Where it reads first, then the request: the reader, seeing the
		// request, sees this too.
		publishReadPos_internal(aOffset);
		mState->request.store(packWord(mGeneration, aOffset), std::memory_order_release);
		mState->wake.post();
	}

	// Wakes the reader whenever it has room for its next read past aEnd (the
	// fill this voice last saw). A post never blocks, and costs a call into
	// the kernel only if the reader sleeps; one it hasn't waited for yet
	// only has it look again.
	void ReadAheadFile::kick_internal(unsigned int aEnd)
	{
		const unsigned int step = readAheadStep(*mState, aEnd);
		if (step > 0 && (long long)mReadPos + mState->capacity - aEnd >= (long long)step)
			mState->wake.post();
	}

	void ReadAheadFile::copyFromRing_internal(unsigned char *aDst, unsigned int aOffset, unsigned int aBytes)
	{
		const unsigned int capacity = mState->capacity;
		const unsigned int slot = aOffset % capacity;
		const unsigned int first = aBytes < capacity - slot ? aBytes : capacity - slot;
		memcpy(aDst, mState->ring.get() + slot, first);
		if (aBytes > first)
			memcpy(aDst + first, mState->ring.get(), aBytes - first);
	}

	unsigned int ReadAheadFile::readFile_internal(unsigned char *aDst, unsigned int aBytes)
	{
		if (!mDiskAtPos)
		{
			mDisk.seek((int)mPos);
			mDiskAtPos = true;
		}
		const unsigned int got = mDisk.read(aDst, aBytes);
		mPos += got;
		return got;
	}

	unsigned int ReadAheadFile::read(unsigned char *aDst, unsigned int aBytes)
	{
		if (mDirect)
		{
#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)
			gWavStreamReadAheadDirectReads.fetch_add(1, std::memory_order_relaxed);
#endif
			return mDisk.read(aDst, aBytes);
		}
		if (aBytes == 0)
			return 0;
		unsigned int done = 0;
		// A read from the file came short at its end (not from an error).
		bool diskEof = false;
		while (done < aBytes && mPos < mLength)
		{
			unsigned int want = aBytes - done;
			if (want > mLength - mPos)
				want = mLength - mPos;

			if (mPos >= mHeadStart && mPos < mHeadEnd)
			{
				unsigned int n = mHeadEnd - mPos;
				if (n > want)
					n = want;
				memcpy(aDst + done, mHead->bytes.data() + (mPos - mHeadStart), n);
				mPos += n;
				done += n;
				mDiskAtPos = false;
				continue;
			}

			if (mPos < mHeadStart)
			{
				// A header or tag before the head, which a decoder reads as
				// it opens: from the file, leaving the reader where it is.
				unsigned int n = mHeadStart - mPos;
				if (n > want)
					n = want;
				const unsigned int got = readFile_internal(aDst + done, n);
				done += got;
				gWavStreamReadAheadMisses.fetch_add(1, std::memory_order_relaxed);
				gWavStreamReadAheadMissBytes.fetch_add(got, std::memory_order_relaxed);
				if (got < n)
				{
					diskEof = mDisk.eof() != 0;
					break;
				}
				continue;
			}

			if (!mState)
			{
				const unsigned int got = readFile_internal(aDst + done, want);
				done += got;
				if (got < want)
				{
					diskEof = mDisk.eof() != 0;
					break;
				}
				continue;
			}

			const unsigned long long filled = mState->filled.load(std::memory_order_acquire);
			const bool current = generationOf(filled) == mGeneration;
			const unsigned int end = offsetOf(filled);
			if (current && mPos >= mBase && mPos < end)
			{
				unsigned int n = end - mPos;
				if (n > want)
					n = want;
				copyFromRing_internal(aDst + done, mPos, n);
				mPos += n;
				done += n;
				mDiskAtPos = false;
				publishReadPos_internal(mPos);
				kick_internal(end);
				continue;
			}

			// Not in the ring (yet): read it from the file, on this thread.
			const unsigned int got = readFile_internal(aDst + done, want);
			done += got;
			gWavStreamReadAheadMisses.fetch_add(1, std::memory_order_relaxed);
			gWavStreamReadAheadMissBytes.fetch_add(got, std::memory_order_relaxed);
			if (mPos < mLength)
			{
				// Where the reader is, or starts from if it hasn't yet. Close
				// behind, it soon passes this voice: leave it to, telling it
				// this voice reads on from here (so it has room to). Otherwise
				// (far behind, or ahead of where the voice now reads) it
				// starts again from here.
				const unsigned int reader = current ? end : mBase;
				if (mPos < reader || mPos - reader > mState->capacity / 2)
					requestFrom_internal(mPos);
				else
				{
					publishReadPos_internal(mPos);
					mState->wake.post();
				}
			}
			if (got < want)
			{
				diskEof = mDisk.eof() != 0;
				break;
			}
		}
		// Past the file's length when it opened, all the head and the reader
		// hold. A file still being written (a download) grows past it, and a
		// DiskFile reads on: so does this, from the file, if the file is
		// longer now (here, and in currentLength()).
		bool atEnd = done < aBytes && mPos >= mLength;
		if (atEnd && mPos >= mSeenLength)
			refreshLength_internal();
		if (atEnd && mPos < mSeenLength)
		{
			const unsigned int want = aBytes - done;
			const unsigned int got = readFile_internal(aDst + done, want);
			done += got;
			gWavStreamReadAheadMisses.fetch_add(1, std::memory_order_relaxed);
			gWavStreamReadAheadMissBytes.fetch_add(got, std::memory_order_relaxed);
			if (mPos > mSeenLength)
				mSeenLength = mPos;
			// Where it ends, the read says.
			atEnd = false;
			if (got < want)
				diskEof = mDisk.eof() != 0;
		}
		// As fread: short at the end of the file sets eof(), short from an
		// error doesn't.
		if (done < aBytes && (atEnd || diskEof))
			mEof = true;
		return done;
	}

	void ReadAheadFile::seek(int aOffset)
	{
		if (mDirect)
		{
			mDisk.seek(aOffset);
			return;
		}
		// As fseek: a negative offset changes nothing.
		if (aOffset < 0)
			return;
		// As fseek, which clears the file's eof() too: the next read from
		// it seeks first.
		mEof = false;
		mDiskAtPos = false;
		mPos = (unsigned int)aOffset;
		if (!mState)
			return;
		// What the ring must hold next: from here, or from the head's end if
		// this is in the head or before it.
		const unsigned int target = mPos < mHeadEnd ? mHeadEnd : mPos;
		if (target >= mLength)
			return;
		const unsigned long long filled = mState->filled.load(std::memory_order_acquire);
		if (generationOf(filled) == mGeneration)
		{
			const unsigned int end = offsetOf(filled);
			// Ahead, within what is read or being read next: keep going.
			if (target >= mReadPos && target <= end)
			{
				publishReadPos_internal(target);
				kick_internal(end);
				return;
			}
			// Back, to what is still in the ring, once the reader has read
			// to the end of the file: it writes nothing more, so all of it
			// stays (a loop of a file that fits the ring).
			const unsigned int kept = end > mState->capacity ? end - mState->capacity : 0;
			if (target < mReadPos && end >= mLength && target >= mBase && target >= kept)
			{
				publishReadPos_internal(target);
				return;
			}
		}
		else if (target == mBase && mReadPos == mBase)
		{
			// The request the reader hasn't taken up yet asks for this.
			return;
		}
		requestFrom_internal(target);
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
			// ###### flutter_soloud local patch (wavstream read-ahead) ######
			ReadAheadFile *df = new ReadAheadFile;
			if (df->open(*aParent) != SO_NO_ERROR)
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
				// ###### flutter_soloud local patch (MP3 end of audio) ######
				else
					limitMp3ToAudio(*mCodec.mMp3, mFile);
				if (mCodec.mMp3 && mParent->mMp3SeekPoints)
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
		// ###### flutter_soloud local patch (unknown FLAC length) ######
		// A native FLAC can omit the count too. Only a short read at EOF
		// ends such a voice, including after a rewind.
		if (mParent->mFiletype == WAVSTREAM_OGG || mStreamEnded ||
			(mParent->mFiletype == WAVSTREAM_FLAC && mParent->mSampleCount == 0))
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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		mFileLength = 0;
		mAudioStart = 0;
		mLargestRead = 0;
	}

	// ###### flutter_soloud local patch (wavstream read-ahead) ######
	unsigned int WavStream::readAheadBytes() const
	{
		return readAheadBytes(mFileLength, mHead ? mHead->start + (unsigned int)mHead->bytes.size() : 0);
	}

	unsigned int WavStream::readAheadBytes(unsigned int aFileLength, unsigned int aHeadEnd) const
	{
		if (aFileLength <= aHeadEnd)
			return 0;
		const unsigned int rest = aFileLength - aHeadEnd;
		if (rest <= kWholeFileMaxBytes)
			return rest;
		const double duration = mBaseSamplerate > 0 ? mSampleCount / mBaseSamplerate : 0;
		const unsigned int audio = mAudioStart < aFileLength ? aFileLength - mAudioStart : aFileLength;
		unsigned int least = mLargestRead > kReadAheadLargestCap / 4 ? kReadAheadLargestCap : 4 * mLargestRead;
		if (least < kReadAheadMinBytes)
			least = kReadAheadMinBytes;
		const unsigned int most = least > kReadAheadMaxBytes ? least : kReadAheadMaxBytes;
		return bytesForSeconds(kReadAheadSeconds, audio, duration, least, most);
	}

	// ###### flutter_soloud local patch (wavstream read-ahead) ######
	// A source loaded otherwise, or anew, has no head until load() reads one.
	void WavStream::resetReadAhead_internal()
	{
		mHead.reset();
		mFileLength = 0;
		mAudioStart = 0;
		mLargestRead = 0;
	}

	// ###### flutter_soloud local patch (wavstream read-ahead) ######
	// Reads the head every voice shares, here on the loading thread, once
	// the file has parsed (its length in time is known). Without one, voices
	// read their first bytes from the file.
	void WavStream::readHead_internal(DiskFile &aFile)
	{
		mHead.reset();
		mFileLength = aFile.length();
		std::shared_ptr<ReadAheadHead> head;
		try
		{
			head = std::make_shared<ReadAheadHead>();
		}
		catch (...)
		{
			return;
		}
		// No head for a file whose identity can't tell it from another: no
		// voice would use it.
		ReadAheadFileIdentity id;
		if (!readAheadFileIdentity(aFile.mFileHandle, id) || !identityKnown(id.inode) || id.size != mFileLength ||
			id.size > kLargestReadAheadFile)
			return;
		head->fileLength = (unsigned int)id.size;
		head->fileModified = id.modified;
		head->fileModifiedNs = id.modifiedNs;
		head->fileDevice = id.device;
		head->fileInode = id.inode;
		// From the start, headers and tags included, unless they're long:
		// then from where the audio starts.
		const unsigned int audioStart = mAudioStart < mFileLength ? mAudioStart : 0;
		head->start = audioStart > kHeadPrefixMaxBytes ? audioStart : 0;
		const double duration = mBaseSamplerate > 0 ? mSampleCount / mBaseSamplerate : 0;
		unsigned int least = mLargestRead > kHeadLargestCap / 2 ? kHeadLargestCap : 2 * mLargestRead;
		if (least < kHeadMinBytes)
			least = kHeadMinBytes;
		const unsigned int most = least > kHeadMaxBytes ? least : kHeadMaxBytes;
		unsigned int bytes = (audioStart - head->start) +
			bytesForSeconds(kHeadSeconds, mFileLength - audioStart, duration, least, most);
		if (bytes > mFileLength - head->start)
			bytes = mFileLength - head->start;
		try
		{
			head->bytes.resize(bytes);
		}
		catch (...)
		{
			return;
		}
		aFile.seek((int)head->start);
		if (aFile.read(head->bytes.data(), bytes) != bytes)
			return;
		mHead = head;
	}
	
	
	WavStream::~WavStream()
	{
		// The voices, whose decoders read the seek table, end here.
		stop();
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		resetReadAhead_internal();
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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		mAudioStart = decoder.dataChunkDataPos <= 0xFFFFFFFF ? (unsigned int)decoder.dataChunkDataPos : 0;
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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		// MBOggDecoder reads a page whole: up to 27 + 255 + 255 * 255
		// bytes, and the 4 KB read that finishes it.
		mLargestRead = 27 + 255 + 255 * 255 + 4096;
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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		mAudioStart = decoder->firstFLACFramePosInBytes <= 0xFFFFFFFF ? (unsigned int)decoder->firstFLACFramePosInBytes : 0;
		// dr_flac decodes a whole frame before it returns a sample, and a
		// mix of a high rate takes several: as many of its biggest,
		// uncompressed (a stereo side channel's extra bit a sample too),
		// with room for their headers, as a mix can take.
		{
			const unsigned long long block = decoder->maxBlockSizeInPCMFrames ? decoder->maxBlockSizeInPCMFrames : 1;
			const unsigned long long frameBits = block * ((unsigned long long)decoder->channels * decoder->bitsPerSample + 1);
			const unsigned long long frameBytes = (frameBits + 7) / 8 + 64u;
			const unsigned long long mixFrames = (unsigned long long)(decoder->sampleRate * kMixSeconds) + 1;
			const unsigned long long frames = (mixFrames + block - 1) / block;
			const unsigned long long largest = frameBytes * (frames ? frames : 1);
			mLargestRead = largest > 0xFFFFFFFFull ? 0xFFFFFFFFu : (unsigned int)largest;
		}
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

		// ###### flutter_soloud local patch (MP3 end of audio) ######
		limitMp3ToAudio(decoder, fp);
		drmp3_uint64 samples = drmp3_get_pcm_frame_count(&decoder);

		mBaseSamplerate = (float)decoder.sampleRate;
		mSampleCount = (unsigned int)samples;
		mFiletype = WAVSTREAM_MP3;
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		mAudioStart = decoder.streamStartOffset <= 0xFFFFFFFF ? (unsigned int)decoder.streamStartOffset : 0;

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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		resetReadAhead_internal();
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

		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		readHead_internal(fp);

		return 0;
	}

	result WavStream::loadMem(const unsigned char *aData, unsigned int aDataLen, bool aCopy, bool aTakeOwnership)
	{
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		resetReadAhead_internal();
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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		resetReadAhead_internal();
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
		// ###### flutter_soloud local patch (wavstream read-ahead) ######
		resetReadAhead_internal();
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
