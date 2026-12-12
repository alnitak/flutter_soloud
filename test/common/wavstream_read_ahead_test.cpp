// Tests that a WavStream voice of a file on disk reads ahead of its decoder.
//
// A disk voice decodes inside the mix, on the audio thread. Were it to read
// the file there as it decodes, a read the page cache can't serve would wait
// on the storage inside the mix (on a phone, for it to wake), which underruns
// a slow device's output in the background. So each disk voice reads
// through a ReadAheadFile (soloud_wavstream.h): a thread of its own fills a
// ring of the file's bytes ahead of the decoder, and the source keeps the
// file's first bytes (its head) for loops. This test checks that:
// - driven with the same reads and seeks as a DiskFile, a ReadAheadFile
//   returns the same bytes, counts, pos() and eof(), with rings and heads of
//   every shape (tiny and odd, holding the whole file, none), with no reader,
//   with the knob off, and with a head the file no longer matches (a file
//   replaced since its source loaded), and an identity whose file index
//   can't tell one file from another (ReFS's all ones, or 0) matches no
//   file;
// - a file that grows while it opens, between the length the open asks
//   and the identity it reads, still gets its ring and its reader, and one
//   put in its place then gets no reader;
// - read at a pace, nothing is read on the reading thread once the reader
//   has started, through the whole file and back round a loop, and a file
//   that fits the ring loops without the disk at all;
// - every reader ends once its voice is gone, however soon, or once its
//   ReadAheadFile opens another file, which it then reads, not the first's
//   head;
// - a WavStream voice (MP3, WAV, FLAC, Ogg Vorbis, Opus) decodes exactly the
//   same samples, through seeks and rewinds, with read-ahead on, off, and
//   from memory;
// - a voice looped back to its start reads nothing from the file, its first
//   mix served by the head (past a long tag too), with a head and a ring that
//   hold two and four of its decoder's biggest reads for one mix;
// - a voice of a file with something after its audio (zeros, an ID3v1 tag,
//   an APE tag) plays its source's whole count and ends, reading nothing
//   past its audio;
// and, in the mixer (null backend, mixed by hand):
// - a looping disk voice (FLAC, WAV) sounds as the same file from memory,
//   with a loop fade, wrapping at its end and at a loop end point
//   (Soloud::mix seeks it under the audio mutex), its wrap to the start is
//   served by the head, and its decoder's seek there asks the file nothing,
//   not even its size;
// - seeks (Soloud::seek, under the audio mutex) inside what the ring holds
//   read nothing from the file, nor ask its size, and seeks outside it read
//   it directly, with the reader held back, and the voice sounds as from
//   memory either way;
// - with the render-ahead ring and a play() inside its window, a disk voice
//   sounds as the same file from memory;
// - a voice that ends in the mix, is stopped, or whose source is destroyed,
//   and an engine deinit() with voices still reading, return without waiting
//   for a reader in the middle of a slow read, and every reader then ends;
// - a source loaded into memory (loadMem, loadToMem, loadFile) starts no
//   reader.
//
// Null backend, no audio hardware. Build and run from the flutter_soloud
// repository root with:
//
//   ./test/common/wavstream_read_ahead_test.sh [--asan|--tsan]

#include "soloud.h"
#include "soloud_file.h"
// Before soloud_wavstream.h, which declares drflac only without it.
#include "dr_flac.h"
#include "soloud_wavstream.h"

#include "../support/temp_dir.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#if defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
#define SANITIZED 1
#endif
#endif
#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
#define SANITIZED 1
#endif
#ifndef SANITIZED
#define SANITIZED 0
#endif

// The callback a voice's FLAC decoder seeks its file with
// (soloud_wavstream.cpp). Like dr_mp3's and dr_wav's, it refuses an offset
// past the file's length().
namespace SoLoud {
drflac_bool32 drflac_seek_func(void *pUserData, int offset, drflac_seek_origin origin);
}

namespace {

namespace fs = std::filesystem;

int gAssertions = 0;
int gFailures = 0;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        ++gAssertions;                                                         \
        if (!(cond)) {                                                         \
            ++gFailures;                                                       \
            std::fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
            std::fprintf(stderr, __VA_ARGS__);                                 \
            std::fprintf(stderr, "\n");                                        \
        }                                                                      \
    } while (0)

std::string gDir;

struct Rng {
    unsigned long long s;
    explicit Rng(unsigned long long seed) : s(seed * 0x9E3779B97F4A7C15ULL + 1) {}
    unsigned long long next() {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    unsigned int below(unsigned int n) { return n ? (unsigned int)(next() % n) : 0; }
};

std::vector<unsigned char> randomBytes(size_t n, unsigned long long seed) {
    Rng rng(seed);
    std::vector<unsigned char> bytes(n);
    for (auto &b : bytes)
        b = (unsigned char)rng.next();
    return bytes;
}

void writeFile(const std::string &path, const std::vector<unsigned char> &bytes) {
    FILE *f = std::fopen(path.c_str(), "wb");
    if (!f) {
        std::perror(path.c_str());
        std::exit(2);
    }
    if (!bytes.empty())
        std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
}

std::vector<unsigned char> readWholeFile(const std::string &path) {
    std::vector<unsigned char> bytes;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return bytes;
    std::fseek(f, 0, SEEK_END);
    bytes.resize((size_t)std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    if (!bytes.empty() && std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size())
        bytes.clear();
    std::fclose(f);
    return bytes;
}

// The file's identity as a voice's handle on it reads it.
bool identityOf(const std::string &path, SoLoud::ReadAheadFileIdentity &id) {
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    const bool ok = SoLoud::readAheadFileIdentity(f, id);
    std::fclose(f);
    return ok;
}

// The head a source would keep for the file at path: headBytes from
// headStart on, which file it is, its length and when it was written, read
// as WavStream::load reads them.
std::shared_ptr<const SoLoud::ReadAheadHead> headOf(const std::string &path, unsigned int headBytes,
                                                    unsigned int headStart = 0) {
    SoLoud::ReadAheadFileIdentity id;
    if (!identityOf(path, id))
        return nullptr;
    auto head = std::make_shared<SoLoud::ReadAheadHead>();
    head->fileLength = (unsigned int)id.size;
    head->fileDevice = id.device;
    head->fileInode = id.inode;
    head->fileModified = id.modified;
    head->fileModifiedNs = id.modifiedNs;
    const std::vector<unsigned char> bytes = readWholeFile(path);
    head->start = headStart;
    if (headStart < bytes.size())
        head->bytes.assign(bytes.begin() + headStart,
                           bytes.begin() + headStart + std::min<size_t>(headBytes, bytes.size() - headStart));
    return head;
}

// A file's time written, in nanoseconds from its clock's start (whole
// seconds from the Unix epoch's), and setting it. Through std::filesystem,
// but on Windows through a handle on the file, to the 100 ns the file
// system keeps: libstdc++ (mingw) reads and sets whole seconds there.
#if defined(_WIN32)
// 1970 in 100 ns since 1601: from 1601, nanoseconds overflow.
const unsigned long long kUnixEpochTicks = 116444736000000000ULL;
#endif
long long writtenNs(const std::string &path) {
#if defined(_WIN32)
    const HANDLE file = CreateFileW(fs::path(path).wstring().c_str(), FILE_READ_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, NULL);
    FILETIME written = {};
    const bool read = file != INVALID_HANDLE_VALUE && GetFileTime(file, NULL, NULL, &written);
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
    CHECK(read, "%s: its time written not read", path.c_str());
    const unsigned long long ticks = ((unsigned long long)written.dwHighDateTime << 32) | written.dwLowDateTime;
    return ((long long)ticks - (long long)kUnixEpochTicks) * 100;
#else
    return (long long)std::chrono::duration_cast<std::chrono::nanoseconds>(fs::last_write_time(path).time_since_epoch())
        .count();
#endif
}

void setWrittenNs(const std::string &path, long long ns) {
#if defined(_WIN32)
    const HANDLE file = CreateFileW(fs::path(path).wstring().c_str(), FILE_WRITE_ATTRIBUTES,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, NULL);
    const unsigned long long ticks = (unsigned long long)(ns / 100) + kUnixEpochTicks;
    FILETIME written;
    written.dwLowDateTime = (DWORD)ticks;
    written.dwHighDateTime = (DWORD)(ticks >> 32);
    const bool set = file != INVALID_HANDLE_VALUE && SetFileTime(file, NULL, NULL, &written);
    if (file != INVALID_HANDLE_VALUE)
        CloseHandle(file);
    CHECK(set, "%s: its time written not set", path.c_str());
#else
    fs::last_write_time(path, fs::file_time_type(std::chrono::duration_cast<fs::file_time_type::duration>(
                                  std::chrono::nanoseconds(ns))));
#endif
}

// [base] with its seconds and [seconds] more, and [fraction] (in
// nanoseconds) in place of its own.
long long atSecond(long long base, long long seconds, long long fraction) {
    const long long second = 1000000000LL;
    return base - ((base % second) + second) % second + seconds * second + fraction;
}

void waitForReaders(const char *what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (SoLoud::gWavStreamReadAheadReaders.load() != 0 && std::chrono::steady_clock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    CHECK(SoLoud::gWavStreamReadAheadReaders.load() == 0, "%s: %d readers still running", what,
          SoLoud::gWavStreamReadAheadReaders.load());
}

double millisecondsSince(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

// ---- Byte level: a ReadAheadFile reads as a DiskFile does -------------------

struct Shape {
    const char *name;
    unsigned int length;
    unsigned int headBytes;  // 0: no head
    unsigned int ringBytes;  // 0: no reader
    bool expectReader;
    unsigned int headStart;  // where the head starts (past a tag)
};

// Drives a ReadAheadFile and a DiskFile with the same random reads and seeks
// and compares everything they report. Unpaced, so the reader races the
// reads: what the ring has, what it doesn't yet, and what it fills while a
// read misses all come up.
void compareWithDiskFile(const Shape &shape, unsigned long long seed, int ops, bool pace) {
    const std::string path = gDir + "/bytes_" + shape.name + ".bin";
    const std::vector<unsigned char> bytes = randomBytes(shape.length, seed);
    writeFile(path, bytes);

    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), shape.headBytes ? headOf(path, shape.headBytes, shape.headStart) : nullptr,
                    shape.ringBytes) == SoLoud::SO_NO_ERROR,
          "%s: open", shape.name);
    CHECK(file.isReadingAhead() == shape.expectReader, "%s: reader %d, expected %d", shape.name, file.isReadingAhead(),
          shape.expectReader);
    SoLoud::DiskFile ref;
    CHECK(ref.open(path.c_str()) == SoLoud::SO_NO_ERROR, "%s: reference open", shape.name);
    CHECK(file.length() == ref.length(), "%s: length %u, reference %u", shape.name, file.length(), ref.length());

    Rng rng(seed + 17);
    const unsigned int ring = shape.ringBytes ? shape.ringBytes : 4096;
    std::vector<unsigned char> got, want;
    int mismatches = 0;
    for (int op = 0; op < ops && mismatches < 5; ++op) {
        const unsigned int pick = rng.below(100);
        if (pick < 4) {
            // DiskFile's length() seeks to the end and back, which clears
            // eof().
            const unsigned int a = file.length();
            const unsigned int b = ref.length();
            const bool same = a == b && file.pos() == ref.pos() && (file.eof() != 0) == (ref.eof() != 0);
            CHECK(same, "%s op %d: length %u (reference %u), pos %u (%u), eof %d (%d)", shape.name, op, a, b, file.pos(),
                  ref.pos(), file.eof(), ref.eof());
            if (!same)
                ++mismatches;
        } else if (pick < 62) {
            unsigned int n;
            switch (rng.below(4)) {
            case 0: n = rng.below(16); break;
            case 1: n = rng.below(4096); break;
            case 2: n = rng.below(ring * 2 + 1); break;
            default: n = rng.below(70000); break;
            }
            got.assign(n, 0xAA);
            want.assign(n, 0x55);
            const unsigned int a = file.read(got.data(), n);
            const unsigned int b = ref.read(want.data(), n);
            const bool same = a == b && std::memcmp(got.data(), want.data(), a) == 0 && file.pos() == ref.pos() &&
                              (file.eof() != 0) == (ref.eof() != 0);
            CHECK(same, "%s op %d: read %u -> %u (reference %u), pos %u (%u), eof %d (%d)", shape.name, op, n, a, b,
                  file.pos(), ref.pos(), file.eof(), ref.eof());
            if (!same)
                ++mismatches;
        } else {
            const int pos = (int)ref.pos();
            int target;
            switch (rng.below(10)) {
            case 0: target = 0; break;
            case 1:
                target = (int)(rng.below(2) ? shape.headStart : shape.headStart + shape.headBytes) + (int)rng.below(3) - 1;
                break;
            case 2: target = pos + (int)rng.below(ring * 2 + 1); break;
            case 3: target = pos - (int)rng.below(ring * 2 + 1); break;
            case 4: target = (int)shape.length; break;
            case 5: target = (int)shape.length + 1 + (int)rng.below(1000); break;
            case 6: target = -1 - (int)rng.below(1000); break;
            case 7: target = pos; break;
            default: target = (int)rng.below(shape.length); break;
            }
            file.seek(target);
            ref.seek(target);
            const bool same = file.pos() == ref.pos() && (file.eof() != 0) == (ref.eof() != 0);
            CHECK(same, "%s op %d: seek %d -> pos %u (reference %u), eof %d (%d)", shape.name, op, target, file.pos(),
                  ref.pos(), file.eof(), ref.eof());
            if (!same)
                ++mismatches;
        }
        if (pace && (op & 7) == 0)
            std::this_thread::sleep_for(std::chrono::microseconds(50));
    }
}

void testByteLevel() {
    std::printf("byte level: reads, seeks, pos() and eof() as a DiskFile's\n");
    const Shape shapes[] = {
        {"big_ring", 3 * 1024 * 1024 + 777, 128 * 1024, 1024 * 1024, true, 0},
        {"tiny_odd_ring", 300 * 1024 + 13, 1000, 4099, true, 0},
        {"one_byte_head", 50 * 1024, 1, 997, true, 0},
        {"whole_in_ring", 200 * 1024 + 5, 16 * 1024, 200 * 1024 + 5 - 16 * 1024, true, 0},
        {"no_head", 500 * 1024, 0, 8192, true, 0},
        {"no_reader", 400 * 1024, 4096, 0, false, 0},
        {"whole_in_head", 20 * 1024, 64 * 1024, 4096, false, 0},
        {"empty", 0, 0, 4096, false, 0},
        // The head past a long tag, as a voice of an MP3 with artwork has.
        {"tagged", 2 * 1024 * 1024 + 3, 64 * 1024, 256 * 1024, true, 300 * 1024},
        {"tagged_tiny", 60 * 1024, 1000, 4099, true, 5000},
        {"tagged_whole", 400 * 1024, 64 * 1024, 400 * 1024 - 100 * 1024 - 64 * 1024, true, 100 * 1024},
    };
    for (const Shape &shape : shapes) {
        for (unsigned long long seed = 1; seed <= 3; ++seed) {
            compareWithDiskFile(shape, seed * 1000 + shape.length, 20000, false);
            compareWithDiskFile(shape, seed * 7777 + shape.length, 4000, true);
        }
        std::printf("  %-16s ok so far (%d failures)\n", shape.name, gFailures);
    }
    waitForReaders("byte level");
}

void testKnobOff() {
    std::printf("the knob off: reads the file directly, with no reader and no head\n");
    SoLoud::gWavStreamReadAhead.store(false);
    const Shape shape = {"knob_off", 300 * 1024, 64 * 1024, 64 * 1024, false, 0};
    compareWithDiskFile(shape, 99, 5000, false);
    SoLoud::gWavStreamReadAhead.store(true);
}

void testStaleHead() {
    std::printf("a head the file no longer matches isn't used\n");
    const std::string path = gDir + "/stale.bin";
    const std::vector<unsigned char> before = randomBytes(256 * 1024, 5);
    writeFile(path, before);
    auto head = headOf(path, 64 * 1024);
    // The same length, other bytes, written a second later.
    const long long written = writtenNs(path);
    const std::vector<unsigned char> after = randomBytes(256 * 1024, 6);
    writeFile(path, after);
    setWrittenNs(path, atSecond(written, 1, 0));

    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), head, 32 * 1024) == SoLoud::SO_NO_ERROR, "stale: open");
    std::vector<unsigned char> got(after.size());
    const unsigned int n = file.read(got.data(), (unsigned int)got.size());
    CHECK(n == after.size() && got == after, "stale: read %u bytes, %s", n,
          got == after ? "same" : (std::memcmp(got.data(), before.data(), 1024) == 0 ? "the old head" : "other bytes"));
}

void testReplacedSameSizeAndTime() {
    std::printf("a head isn't used for a file put in its place, even of the same size and time\n");
    const std::string path = gDir + "/replaced.bin";
    const std::string next = gDir + "/replaced.next";
    const std::vector<unsigned char> before = randomBytes(256 * 1024, 15);
    writeFile(path, before);
    auto head = headOf(path, 64 * 1024);
    const std::vector<unsigned char> after = randomBytes(256 * 1024, 16);
    writeFile(next, after);
    setWrittenNs(next, writtenNs(path));
    std::error_code error;
    fs::rename(next, path, error);
    CHECK(!error, "replaced: renamed (%s)", error.message().c_str());
    auto now = headOf(path, 64 * 1024);
    CHECK(now && now->fileLength == head->fileLength && now->fileModified == head->fileModified &&
              now->fileModifiedNs == head->fileModifiedNs,
          "replaced: the same size and time written");

    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), head, 32 * 1024) == SoLoud::SO_NO_ERROR, "replaced: open");
    std::vector<unsigned char> got(after.size());
    const unsigned int n = file.read(got.data(), (unsigned int)got.size());
    CHECK(n == after.size() && got == after, "replaced: read %u bytes, %s", n,
          got == after ? "the new file" : "not the new file");
}

void testRewrittenSameSecond() {
    std::printf("a head isn't used for a file rewritten in place, at the same size, within the same second\n");
    const std::string path = gDir + "/same_second.bin";
    const std::vector<unsigned char> before = randomBytes(256 * 1024, 25);
    writeFile(path, before);
    const long long written = writtenNs(path);
    setWrittenNs(path, atSecond(written, 0, 100000000));
    auto head = headOf(path, 64 * 1024);
    // The same file (rewritten, not replaced), the same length, the same
    // second: half a second later.
    const std::vector<unsigned char> after = randomBytes(256 * 1024, 26);
    writeFile(path, after);
    const long long rewritten = atSecond(written, 0, 600000000);
    setWrittenNs(path, rewritten);
    if (writtenNs(path) != rewritten) {
        std::printf("  skipped: the file system keeps no fraction of a second\n");
        return;
    }
    auto now = headOf(path, 64 * 1024);
    CHECK(now && now->fileDevice == head->fileDevice && now->fileInode == head->fileInode &&
              now->fileLength == head->fileLength && now->fileModified == head->fileModified &&
              now->fileModifiedNs != head->fileModifiedNs,
          "same second: the same file, length and second, another time within it");

    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), head, 32 * 1024) == SoLoud::SO_NO_ERROR, "same second: open");
    std::vector<unsigned char> got(after.size());
    const unsigned int n = file.read(got.data(), (unsigned int)got.size());
    CHECK(n == after.size() && got == after, "same second: read %u bytes, %s", n,
          got == after ? "same" : (std::memcmp(got.data(), before.data(), 1024) == 0 ? "the old head" : "other bytes"));
}

// Windows gives a file the file system has no 64-bit index for (ReFS, whose
// file IDs are 128 bits) an index of all ones, and some file systems give
// it 0: every such file of one size and time written on the volume would
// have the same identity. A voice uses no head by an identity with such an
// index, nor takes its reader's handle to be its own file by it; by any
// other index it does. Only those file systems give one, so the comparisons
// are tested here, on identities made for them.
void testUnknownFileIndex() {
    std::printf("an identity whose file index is all ones (ReFS) or 0 is no file's\n");
    SoLoud::ReadAheadFileIdentity id = {};
    id.size = 300 * 1024;
    id.modified = 1700000000;
    id.modifiedNs = 123456700;
    id.device = 0x1234ABCDULL;
    SoLoud::ReadAheadHead head;
    head.start = 0;
    head.fileLength = (unsigned int)id.size;
    head.fileModified = id.modified;
    head.fileModifiedNs = id.modifiedNs;
    head.fileDevice = id.device;
    for (const unsigned long long index : {0x0001000000004321ULL, ~0ULL, 0ULL}) {
        id.inode = index;
        head.fileInode = index;
        const bool known = index != ~0ULL && index != 0;
        CHECK(SoLoud::readAheadHeadIsOf(head, id) == known, "file index %llx: the head %s", index,
              known ? "isn't of its file" : "is of a file it can't tell");
        CHECK(SoLoud::readAheadSameFile(id, id) == known, "file index %llx: the same file %s", index,
              known ? "isn't" : "by an index that can't tell");
    }
}

void testTouchedFile() {
    std::printf("a file whose time written went back to its microsecond or second keeps its head\n");
    const std::string path = gDir + "/touched.bin";
    const std::vector<unsigned char> bytes = randomBytes(1024 * 1024, 21);
    writeFile(path, bytes);
    const long long written = writtenNs(path);
    // Setting a file's access time (as an app's cache may whenever it uses
    // it) writes its time written back too, on some systems to the
    // microsecond or the second only.
    const struct {
        const char *name;
        long long fraction;
    } touches[] = {{"to the microsecond", 123456000}, {"to the second", 0}};
    for (const auto &touch : touches) {
        // A time written with a fraction of a second, as a download leaves
        // it.
        setWrittenNs(path, atSecond(written, 0, 123456700));
        auto head = headOf(path, 64 * 1024);
        setWrittenNs(path, atSecond(written, 0, touch.fraction));

        // With a slow reader, a read of the start would miss without the
        // head.
        SoLoud::gWavStreamReadAheadTestDelayUs.store(20000);
        SoLoud::ReadAheadFile file;
        CHECK(file.open(path.c_str(), head, 256 * 1024) == SoLoud::SO_NO_ERROR, "touched %s: open", touch.name);
        CHECK(file.isReadingAhead(), "touched %s: a reader", touch.name);
        const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
        std::vector<unsigned char> got(32 * 1024);
        const unsigned int n = file.read(got.data(), (unsigned int)got.size());
        const unsigned long long misses = SoLoud::gWavStreamReadAheadMisses.load() - before;
        CHECK(n == got.size() && std::memcmp(got.data(), bytes.data(), n) == 0, "touched %s: bytes", touch.name);
        CHECK(misses == 0, "touched %s: %llu reads missed: the head wasn't used", touch.name, misses);
        SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
    }
}

void testGrowingFileDirect() {
    std::printf("with no head and no reader, a file that grows reads on, as a DiskFile\n");
    const std::string path = gDir + "/growing.bin";
    std::vector<unsigned char> bytes = randomBytes(100 * 1024, 17);
    writeFile(path, bytes);
    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), nullptr, 0) == SoLoud::SO_NO_ERROR, "growing: open");
    const std::vector<unsigned char> more = randomBytes(20 * 1024, 18);
    FILE *f = std::fopen(path.c_str(), "ab");
    std::fwrite(more.data(), 1, more.size(), f);
    std::fclose(f);
    bytes.insert(bytes.end(), more.begin(), more.end());
    std::vector<unsigned char> got(bytes.size());
    const unsigned int n = file.read(got.data(), (unsigned int)got.size());
    CHECK(n == bytes.size() && got == bytes && file.length() == bytes.size(), "growing: read %u of %zu bytes", n,
          bytes.size());
}

void appendToFile(const std::string &path, const std::vector<unsigned char> &bytes) {
    FILE *f = std::fopen(path.c_str(), "ab");
    if (!f) {
        std::perror(path.c_str());
        std::exit(2);
    }
    std::fwrite(bytes.data(), 1, bytes.size(), f);
    std::fclose(f);
}

void testGrowingFileReadAhead() {
    std::printf("with a head and a reader, a file that grows reads on past its length at open, as a DiskFile\n");
    const std::string path = gDir + "/growing_ahead.bin";
    std::vector<unsigned char> bytes = randomBytes(300 * 1024, 27);
    writeFile(path, bytes);
    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), headOf(path, 64 * 1024), 64 * 1024) == SoLoud::SO_NO_ERROR, "growing ahead: open");
    CHECK(file.isReadingAhead(), "growing ahead: a reader");
    // Part of it, at a pace, from the head and the ring; then it grows.
    std::vector<unsigned char> got(bytes.size());
    unsigned int n = 0;
    while (n < 200 * 1024) {
        const unsigned int r = file.read(got.data() + n, 4096);
        if (r == 0)
            break;
        n += r;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    const std::vector<unsigned char> more = randomBytes(100 * 1024, 28);
    appendToFile(path, more);
    bytes.insert(bytes.end(), more.begin(), more.end());
    got.resize(bytes.size());
    n += file.read(got.data() + n, (unsigned int)(bytes.size() - n));
    CHECK(n == bytes.size() && got == bytes, "growing ahead: read %u of %zu bytes", n, bytes.size());
    CHECK(file.length() == bytes.size(), "growing ahead: length %u of %zu", file.length(), bytes.size());
    // At its new end, as a DiskFile: a read comes short and sets eof().
    unsigned char rest[16];
    CHECK(file.read(rest, sizeof(rest)) == 0 && file.eof(), "growing ahead: ends at its new end");
    // Back to the start and through again.
    file.seek(0);
    std::vector<unsigned char> again(bytes.size());
    CHECK(file.read(again.data(), (unsigned int)again.size()) == bytes.size() && again == bytes, "growing ahead: again");
}

// A file still being written grows while its voice plays from the head and
// the ring, and the voice seeks into what was appended (a FLAC's seek table
// points there) before any read reached the length at open: the decoder's
// seek goes there, as through a DiskFile, which asks the file its length.
void testGrowingFileSeek() {
    std::printf("with a head and a reader, a decoder seeks into what a growing file appended, as a DiskFile\n");
    const std::string path = gDir + "/growing_seek.bin";
    std::vector<unsigned char> bytes = randomBytes(300 * 1024, 37);
    writeFile(path, bytes);
    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), headOf(path, 64 * 1024), 64 * 1024) == SoLoud::SO_NO_ERROR, "growing seek: open");
    CHECK(file.isReadingAhead(), "growing seek: a reader");
    // Its start from the head, as a decoder reads its header.
    std::vector<unsigned char> got(4096);
    CHECK(file.read(got.data(), 4096) == 4096 && std::memcmp(got.data(), bytes.data(), 4096) == 0,
          "growing seek: its start");
    CHECK(file.length() == bytes.size(), "growing seek: length %u at open", file.length());
    const std::vector<unsigned char> more = randomBytes(100 * 1024, 38);
    appendToFile(path, more);
    const unsigned int atOpen = (unsigned int)bytes.size();
    bytes.insert(bytes.end(), more.begin(), more.end());

    const unsigned int target = atOpen + 50 * 1024 + 7;
    CHECK(SoLoud::drflac_seek_func(&file, (int)target, DRFLAC_SEEK_SET) == DRFLAC_TRUE,
          "growing seek: a seek to %u, past the length at open (%u), refused", target, atOpen);
    CHECK(file.pos() == target, "growing seek: at %u, not %u", file.pos(), target);
    unsigned int n = file.read(got.data(), 4096);
    CHECK(n == 4096 && std::memcmp(got.data(), bytes.data() + target, n) == 0,
          "growing seek: read %u bytes, not those appended", n);
    CHECK(file.length() == bytes.size(), "growing seek: length %u of %zu", file.length(), bytes.size());
    // From the end, as a decoder looks for a tag there: the end now.
    CHECK(SoLoud::drflac_seek_func(&file, -1000, DRFLAC_SEEK_END) == DRFLAC_TRUE && file.pos() == bytes.size() - 1000,
          "growing seek: 1000 bytes from the end at %u, not %zu", file.pos(), bytes.size() - 1000);
    n = file.read(got.data(), 4096);
    CHECK(n == 1000 && std::memcmp(got.data(), bytes.data() + bytes.size() - 1000, n) == 0 && file.eof(),
          "growing seek: read %u bytes up to its end", n);
}

// What the open hook (gWavStreamReadAheadTestOpened) does to the file, once:
// appends these bytes to it, or puts the file at gReplacement in its place.
std::vector<unsigned char> gAppendWhileOpening;
std::string gReplacement;
bool gChangedWhileOpening = false;

void changeWhileOpening(const char *path) {
    SoLoud::gWavStreamReadAheadTestOpened.store(nullptr);
    if (!gReplacement.empty()) {
        std::error_code error;
        fs::rename(gReplacement, path, error);
        gChangedWhileOpening = !error;
    } else {
        appendToFile(path, gAppendWhileOpening);
        gChangedWhileOpening = true;
    }
}

// A file still being written (a download) grows while a voice opens it,
// after the open asked its length and before it asked which file it is
// (the hook appends then): the voice holds it at one size, with its ring
// and its reader, and reads it through them, not as a file it can't read
// ahead. Its source's head is
// of the file before it grew, so not used. A file put in its place at that
// point is another file than the one the voice opened: no reader of it
// runs, and the voice reads the file it opened.
void testChangedWhileOpening() {
    std::printf("a file that grows while it opens is read ahead; one replaced then isn't\n");
    const std::string path = gDir + "/grows_while_opening.bin";
    std::vector<unsigned char> bytes = randomBytes(300 * 1024, 47);
    writeFile(path, bytes);
    auto head = headOf(path, 64 * 1024);
    waitForReaders("before growing while opening");
    const unsigned long long ringBefore = SoLoud::gWavStreamReadAheadRingBytes.load();
    gAppendWhileOpening = randomBytes(100 * 1024, 48);
    gReplacement.clear();
    gChangedWhileOpening = false;
    {
        SoLoud::ReadAheadFile file;
        SoLoud::gWavStreamReadAheadTestOpened.store(changeWhileOpening);
        CHECK(file.open(path.c_str(), head, 64 * 1024) == SoLoud::SO_NO_ERROR, "grows while opening: open");
        SoLoud::gWavStreamReadAheadTestOpened.store(nullptr);
        CHECK(gChangedWhileOpening, "grows while opening: setup: the open never asked which file it is");
        bytes.insert(bytes.end(), gAppendWhileOpening.begin(), gAppendWhileOpening.end());
        const unsigned long long ring = SoLoud::gWavStreamReadAheadRingBytes.load() - ringBefore;
        CHECK(file.isReadingAhead() && SoLoud::gWavStreamReadAheadReaders.load() == 1 && ring == 64 * 1024,
              "grows while opening: %s, %d readers, a ring of %llu bytes: every read goes to the file",
              file.isReadingAhead() ? "reading ahead" : "not reading ahead", SoLoud::gWavStreamReadAheadReaders.load(),
              ring);
        CHECK(file.length() == bytes.size(), "grows while opening: length %u of %zu", file.length(), bytes.size());
        std::vector<unsigned char> got(bytes.size());
        const unsigned long long directBefore = SoLoud::gWavStreamReadAheadDirectReads.load();
        // The head, of the file before it grew, isn't used. Once the
        // reader has filled its ring, the ring holds the start: read without
        // a read from the file. The rest is read from the file, past it.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        const unsigned long long missesBefore = SoLoud::gWavStreamReadAheadMisses.load();
        unsigned int n = file.read(got.data(), 64 * 1024);
        const unsigned long long misses = SoLoud::gWavStreamReadAheadMisses.load() - missesBefore;
        n += file.read(got.data() + n, (unsigned int)got.size() - n);
        const unsigned long long directReads = SoLoud::gWavStreamReadAheadDirectReads.load() - directBefore;
        CHECK(n == bytes.size() && got == bytes, "grows while opening: read %u of %zu bytes", n, bytes.size());
        // The reads go through the ring and the head, not around them.
        CHECK(directReads == 0, "grows while opening: the file was read directly %llu times", directReads);
        CHECK(misses == 0, "grows while opening: %llu reads of the start missed the ring", misses);
    }
    waitForReaders("grows while opening");

    const std::string next = gDir + "/grows_while_opening.next";
    const std::vector<unsigned char> before = readWholeFile(path);
    head = headOf(path, 64 * 1024);
    writeFile(next, randomBytes(before.size(), 49));
    gReplacement = next;
    gChangedWhileOpening = false;
    SoLoud::ReadAheadFile file;
    SoLoud::gWavStreamReadAheadTestOpened.store(changeWhileOpening);
    CHECK(file.open(path.c_str(), head, 64 * 1024) == SoLoud::SO_NO_ERROR, "replaced while opening: open");
    SoLoud::gWavStreamReadAheadTestOpened.store(nullptr);
    gReplacement.clear();
    if (!gChangedWhileOpening) {
        // Windows may refuse to replace a file that is open.
        std::printf("  replaced while opening: skipped, the file couldn't be replaced while open\n");
        return;
    }
    CHECK(!file.isReadingAhead(), "replaced while opening: a reader of the file put in its place");
    std::vector<unsigned char> got(before.size());
    const unsigned int n = file.read(got.data(), (unsigned int)got.size());
    CHECK(n == before.size() && got == before, "replaced while opening: read %u bytes, %s", n,
          got == before ? "the file it opened" : "not the file it opened");
}

void testFileGoneUnderHead() {
    std::printf("a file whose head holds all of it plays from memory, even once deleted\n");
    const std::string path = gDir + "/gone.bin";
    const std::vector<unsigned char> bytes = randomBytes(10 * 1024, 7);
    writeFile(path, bytes);
    SoLoud::ReadAheadFile file;
    CHECK(file.open(path.c_str(), headOf(path, 64 * 1024), 4096) == SoLoud::SO_NO_ERROR, "gone: open");
    CHECK(!file.isReadingAhead(), "gone: no reader for a file all in its head");
    // Windows keeps a file that is open: the head serves it all the same.
    std::error_code error;
    fs::remove(path, error);
    for (int loop = 0; loop < 3; ++loop) {
        std::vector<unsigned char> got(bytes.size());
        file.seek(0);
        CHECK(file.read(got.data(), (unsigned int)got.size()) == bytes.size() && got == bytes, "gone: loop %d", loop);
    }
}

// A ReadAheadFile opened again, on another file: its first reader stops,
// and it reads the second file, not the first one's head. Opened again
// on a file it can't open, it reads nothing of the first. The readers end
// once it is destroyed.
void testReopen() {
    std::printf("a ReadAheadFile opened again lets go of its first file, head and reader\n");
    const std::string first = gDir + "/reopen_first.bin";
    const std::string second = gDir + "/reopen_second.bin";
    const std::vector<unsigned char> firstBytes = randomBytes(300 * 1024, 41);
    const std::vector<unsigned char> secondBytes = randomBytes(300 * 1024, 42);
    writeFile(first, firstBytes);
    writeFile(second, secondBytes);
    // The readers of the tests before end soon after their files, not at
    // once: one still running would be counted as this test's.
    waitForReaders("before reopen");
    const int baseline = SoLoud::gWavStreamReadAheadReaders.load();
    const int shapes[][2] = {{1, 0}, {1, 1}, {0, 1}}; // the second open with a head, a ring
    for (const auto &shape : shapes) {
        {
            SoLoud::ReadAheadFile file;
            CHECK(file.open(first.c_str(), headOf(first, 64 * 1024), 64 * 1024) == SoLoud::SO_NO_ERROR &&
                      file.isReadingAhead(),
                  "reopen: the first open, with a reader");
            std::vector<unsigned char> got(4096);
            file.read(got.data(), (unsigned int)got.size());
            CHECK(file.open(second.c_str(), shape[0] ? headOf(second, 64 * 1024) : nullptr,
                            shape[1] ? 64 * 1024 : 0) == SoLoud::SO_NO_ERROR,
                  "reopen: the second open");
            CHECK(file.isReadingAhead() == (shape[1] != 0), "reopen (head %d, ring %d): reader %d", shape[0],
                  shape[1], file.isReadingAhead());
            // Its first reader stops at once: only the second's runs.
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (SoLoud::gWavStreamReadAheadReaders.load() != baseline + shape[1] &&
                   std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            CHECK(SoLoud::gWavStreamReadAheadReaders.load() == baseline + shape[1],
                  "reopen (head %d, ring %d): %d readers, %d before", shape[0], shape[1],
                  SoLoud::gWavStreamReadAheadReaders.load(), baseline);
            got.assign(secondBytes.size(), 0);
            const unsigned int n = file.read(got.data(), (unsigned int)got.size());
            CHECK(n == secondBytes.size() && got == secondBytes && file.length() == secondBytes.size(),
                  "reopen (head %d, ring %d): read %u bytes of the second file, %s", shape[0], shape[1], n,
                  std::memcmp(got.data(), firstBytes.data(), 4096) == 0 ? "the first one's head" : "not its own");
            // A third open fails: nothing of the second is left to read.
            CHECK(file.open((gDir + "/reopen_missing.bin").c_str(), nullptr, 64 * 1024) != SoLoud::SO_NO_ERROR,
                  "reopen: a missing file opens");
            file.seek(0);
            CHECK(file.read(got.data(), 4096) == 0 && file.length() == 0, "reopen: a failed open reads %s",
                  "what was open before");
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (SoLoud::gWavStreamReadAheadReaders.load() != baseline && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        CHECK(SoLoud::gWavStreamReadAheadReaders.load() == baseline, "reopen: %d readers once destroyed, %d before",
              SoLoud::gWavStreamReadAheadReaders.load(), baseline);
    }
}

// ---- Steady state: nothing is read on the reading thread --------------------

// Reads the whole file in 4 KiB reads, one every paceUs (at 4 MB/s by
// default), as a voice would (only faster), and returns how many reads the
// ring couldn't serve.
unsigned long long pacedPass(SoLoud::ReadAheadFile &file, const std::vector<unsigned char> &bytes, const char *what,
                             unsigned int paceUs = 1000) {
    const unsigned long long missesBefore = SoLoud::gWavStreamReadAheadMisses.load();
    std::vector<unsigned char> got(4096);
    unsigned int at = file.pos();
    bool same = true;
    while (at < bytes.size()) {
        const unsigned int n = file.read(got.data(), 4096);
        if (n == 0 || std::memcmp(got.data(), bytes.data() + at, n) != 0) {
            same = false;
            break;
        }
        at += n;
        std::this_thread::sleep_for(std::chrono::microseconds(paceUs));
    }
    CHECK(same && at == bytes.size(), "%s: read back %u of %zu bytes", what, at, bytes.size());
    return SoLoud::gWavStreamReadAheadMisses.load() - missesBefore;
}

// Streams a file longer than its head and ring twice, back to the start in
// between, and checks no read missed the ring: the reader streams ahead, and
// the head covers the loop back to the start while it starts again.
void steadyStream(const char *name, unsigned int fileBytes, unsigned int headBytes, unsigned int ringBytes) {
    const std::string path = gDir + "/stream_" + name + ".bin";
    const std::vector<unsigned char> bytes = randomBytes(fileBytes, fileBytes + ringBytes);
    writeFile(path, bytes);
    SoLoud::ReadAheadFile file;
    file.open(path.c_str(), headOf(path, headBytes), ringBytes);
    CHECK(file.isReadingAhead(), "%s: a reader", name);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const unsigned long long first = pacedPass(file, bytes, name);
    file.seek(0);
    const unsigned long long loop = pacedPass(file, bytes, name);
    std::printf("  %-12s %llu and %llu reads missed the ring\n", name, first, loop);
    if (!SANITIZED) {
        CHECK(first == 0, "%s: %llu reads missed the ring on the first pass", name, first);
        CHECK(loop == 0, "%s: %llu reads missed the ring after the loop", name, loop);
    }
}

void testSteadyState() {
    std::printf("steady state: paced reads never touch the disk once the reader runs\n");
    // Every read the reader makes waits 2 ms first, as slow storage waking
    // would: the voice reads 8 KB meanwhile, an eighth of the smallest ring
    // (a voice's 8 s of ring at its bitrate are 16 ms here).
    SoLoud::gWavStreamReadAheadTestDelayUs.store(2000);
    steadyStream("big_ring", 4 * 1024 * 1024, 256 * 1024, 1024 * 1024);
    // The smallest ring a voice gets (a long file at a low bitrate): no
    // bigger than one of the reader's reads at their largest.
    steadyStream("min_ring", 2 * 1024 * 1024, 64 * 1024, 64 * 1024);
    steadyStream("odd_ring", 2 * 1024 * 1024, 64 * 1024, 100 * 1024 + 7);
    SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
    {
        // Fits the ring past its head: once read, every loop is in memory.
        const std::string path = gDir + "/loop.bin";
        const std::vector<unsigned char> bytes = randomBytes(600 * 1024, 12);
        writeFile(path, bytes);
        SoLoud::ReadAheadFile file;
        file.open(path.c_str(), headOf(path, 64 * 1024), 600 * 1024 - 64 * 1024);
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        pacedPass(file, bytes, "loop, first pass");
        const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
        std::vector<unsigned char> got(bytes.size());
        bool same = true;
        for (int loop = 0; loop < 50; ++loop) {
            file.seek(0);
            same = same && file.read(got.data(), (unsigned int)got.size()) == bytes.size() && got == bytes;
            // A loop region that starts part way through, as a loop point.
            file.seek(100000 + loop);
            same = same && file.read(got.data(), 1000) == 1000 &&
                   std::memcmp(got.data(), bytes.data() + 100000 + loop, 1000) == 0;
        }
        const unsigned long long misses = SoLoud::gWavStreamReadAheadMisses.load() - before;
        CHECK(same, "loop: 50 loops read back");
        CHECK(misses == 0, "loop: %llu reads missed the ring over 50 loops", misses);
    }
    waitForReaders("steady state");
}

// Reads the file as dr_mp3 does: whenever its buffer holds under 16 KB, it
// tops it up to 64 KB in one read, and it decodes 4 KB a tick. Returns how
// many reads the ring couldn't serve.
unsigned long long burstPass(SoLoud::ReadAheadFile &file, const std::vector<unsigned char> &bytes, const char *what) {
    const unsigned long long missesBefore = SoLoud::gWavStreamReadAheadMisses.load();
    std::vector<unsigned char> got(64 * 1024);
    unsigned int at = file.pos();
    unsigned int buffered = 0;
    bool same = true;
    while (at < bytes.size() || buffered > 0) {
        if (buffered < 16 * 1024 && at < bytes.size()) {
            const unsigned int n = file.read(got.data(), 64 * 1024 - buffered);
            if (n == 0 || std::memcmp(got.data(), bytes.data() + at, n) != 0) {
                same = false;
                break;
            }
            at += n;
            buffered += n;
        }
        buffered -= std::min(buffered, 4096u);
        std::this_thread::sleep_for(std::chrono::microseconds(1000));
    }
    CHECK(same && at == bytes.size(), "%s: read back %u of %zu bytes", what, at, bytes.size());
    return SoLoud::gWavStreamReadAheadMisses.load() - missesBefore;
}

void testDecoderBursts() {
    std::printf("a decoder's 64 KB refills never miss the smallest ring a voice gets\n");
    const std::string path = gDir + "/bursts.bin";
    const std::vector<unsigned char> bytes = randomBytes(3 * 1024 * 1024, 20);
    writeFile(path, bytes);
    SoLoud::gWavStreamReadAheadTestDelayUs.store(2000);
    SoLoud::ReadAheadFile file;
    file.open(path.c_str(), headOf(path, 64 * 1024), 256 * 1024);
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    const unsigned long long misses = burstPass(file, bytes, "bursts");
    SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
    std::printf("  bursts: %llu reads missed the ring\n", misses);
    if (!SANITIZED)
        CHECK(misses == 0, "bursts: %llu reads missed the ring", misses);
}

void testSeekWakesReader() {
    std::printf("a seek ahead within the ring wakes the reader to fill behind it\n");
    const std::string path = gDir + "/seek_wake.bin";
    const std::vector<unsigned char> bytes = randomBytes(1024 * 1024, 19);
    writeFile(path, bytes);
    SoLoud::ReadAheadFile file;
    file.open(path.c_str(), headOf(path, 64 * 1024), 64 * 1024);
    // The ring fills (64 to 128 KB) and its reader sleeps.
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    // Just short of the fill's end: the rest of the ring is free now.
    file.seek(128 * 1024 - 1024);
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
    const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
    std::vector<unsigned char> got(4096);
    const unsigned int n = file.read(got.data(), 4096);
    CHECK(n == 4096 && std::memcmp(got.data(), bytes.data() + 128 * 1024 - 1024, 4096) == 0, "seek wake: bytes");
    const unsigned long long misses = SoLoud::gWavStreamReadAheadMisses.load() - before;
    if (!SANITIZED)
        CHECK(misses == 0, "seek wake: %llu reads missed the ring after the seek", misses);
}

void testLifetime() {
    std::printf("lifetime: every reader ends once its voice is gone\n");
    const std::string path = gDir + "/lifetime.bin";
    const std::vector<unsigned char> bytes = randomBytes(2 * 1024 * 1024, 13);
    writeFile(path, bytes);
    auto head = headOf(path, 64 * 1024);
    Rng rng(14);
    std::vector<unsigned char> got(65536);
    for (int i = 0; i < 300; ++i) {
        auto file = std::make_unique<SoLoud::ReadAheadFile>();
        file->open(path.c_str(), head, 64 * 1024 + rng.below(4096));
        const unsigned int reads = rng.below(4);
        for (unsigned int r = 0; r < reads; ++r) {
            file->seek((int)rng.below((unsigned int)bytes.size()));
            const unsigned int at = file->pos();
            const unsigned int n = file->read(got.data(), rng.below(65536));
            CHECK(std::memcmp(got.data(), bytes.data() + at, n) == 0, "lifetime %d: bytes", i);
        }
        if (rng.below(3) == 0)
            std::this_thread::sleep_for(std::chrono::microseconds(rng.below(2000)));
    }
    waitForReaders("lifetime");
}

// ---- Decode level: a voice decodes the same samples -------------------------

constexpr unsigned int kBlock = 512;

enum class Mode { ReadAhead, Direct, Memory };

// Decodes the file through one voice: playback with a seek forward, a seek
// back, then two rewinds (loops) with some playback each. Paced, the reader
// keeps ahead; unpaced, the voice outruns it and reads the file itself.
std::vector<float> decode(const std::string &path, Mode mode, bool pace) {
    SoLoud::WavStream stream;
    std::vector<unsigned char> memory;
    if (mode == Mode::Memory) {
        memory = readWholeFile(path);
        if (stream.loadMem(memory.data(), (unsigned int)memory.size(), false, false) != SoLoud::SO_NO_ERROR)
            return {};
    } else if (stream.load(path.c_str()) != SoLoud::SO_NO_ERROR) {
        return {};
    }
    SoLoud::gWavStreamReadAhead.store(mode == Mode::ReadAhead);
    SoLoud::AudioSourceInstance *inst = stream.createInstance();
    SoLoud::gWavStreamReadAhead.store(true);
    inst->init(stream, 0);
    const unsigned int channels = stream.mChannels;
    const double seconds = stream.getLength();
    std::vector<float> out;
    std::vector<float> block(kBlock * MAX_CHANNELS);
    std::vector<float> scratch(kBlock * MAX_CHANNELS);
    auto play = [&](unsigned int blocks) {
        for (unsigned int b = 0; b < blocks; ++b) {
            const unsigned int n = inst->getAudio(block.data(), kBlock, kBlock);
            for (unsigned int i = 0; i < n; ++i)
                for (unsigned int c = 0; c < channels; ++c)
                    out.push_back(block[c * kBlock + i]);
            if (pace)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            if (n < kBlock || inst->hasEnded())
                break;
        }
    };
    play(400);
    inst->seek(seconds * 0.6, scratch.data(), (unsigned int)scratch.size());
    play(300);
    inst->seek(seconds * 0.3, scratch.data(), (unsigned int)scratch.size());
    play(300);
    for (int loop = 0; loop < 2; ++loop) {
        inst->rewind();
        play(200);
    }
    // Then to the end.
    play(100000);
    delete inst;
    return out;
}

void testDecode(const char *const *files, size_t count) {
    std::printf("decode level: the same samples with read-ahead on, off and from memory\n");
    for (size_t i = 0; i < count; ++i) {
        const std::string path = files[i];
        const std::vector<float> memory = decode(path, Mode::Memory, false);
        if (memory.empty()) {
            std::printf("  %-40s skipped (doesn't load)\n", path.c_str());
            continue;
        }
        const std::vector<float> direct = decode(path, Mode::Direct, false);
        const std::vector<float> ahead = decode(path, Mode::ReadAhead, false);
        const std::vector<float> paced = decode(path, Mode::ReadAhead, true);
        auto same = [](const std::vector<float> &a, const std::vector<float> &b) {
            return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
        };
        CHECK(same(direct, memory), "%s: direct (%zu samples) differs from memory (%zu)", path.c_str(), direct.size(),
              memory.size());
        CHECK(same(ahead, memory), "%s: read-ahead (%zu samples) differs from memory (%zu)", path.c_str(), ahead.size(),
              memory.size());
        CHECK(same(paced, memory), "%s: paced read-ahead (%zu samples) differs from memory (%zu)", path.c_str(),
              paced.size(), memory.size());
        std::printf("  %-40s %zu samples, same three ways\n", path.c_str(), memory.size());
    }
    waitForReaders("decode level");
}

// The MP3 at path with an ID3v2 tag of tagBytes of padding in place of its
// own tag (if any), as big artwork would be.
std::string withLongTag(const std::string &path, unsigned int tagBytes) {
    std::vector<unsigned char> mp3 = readWholeFile(path);
    // dr_mp3 skips only the first tag: a second would be read as audio.
    if (mp3.size() > 10 && mp3[0] == 'I' && mp3[1] == 'D' && mp3[2] == '3') {
        const size_t own = 10 + (((size_t)mp3[6] & 0x7F) << 21 | ((size_t)mp3[7] & 0x7F) << 14 |
                                 ((size_t)mp3[8] & 0x7F) << 7 | ((size_t)mp3[9] & 0x7F));
        mp3.erase(mp3.begin(), mp3.begin() + (long)std::min(own, mp3.size()));
    }
    std::vector<unsigned char> bytes = {'I', 'D', '3', 3, 0, 0,
                                        (unsigned char)((tagBytes >> 21) & 0x7F), (unsigned char)((tagBytes >> 14) & 0x7F),
                                        (unsigned char)((tagBytes >> 7) & 0x7F), (unsigned char)(tagBytes & 0x7F)};
    bytes.resize(10 + tagBytes, 0);
    bytes.insert(bytes.end(), mp3.begin(), mp3.end());
    const std::string out = gDir + "/tagged.mp3";
    writeFile(out, bytes);
    return out;
}

// The most audio a mix takes from a voice: SoLoud's 2048 frames at 44.1 kHz.
constexpr double kMixSeconds = 0.05;

// The most a file's decoder reads for one mix, if more than usual: a FLAC's
// biggest frames, uncompressed, from its STREAMINFO (the blocks it must start
// with: its biggest, of every channel, at its depth, and a stereo side
// channel's extra bit), as many as 50 ms of its audio takes; the biggest an
// Ogg page can be, and the 4 KB read that finishes it. 0 for any other file.
unsigned int largestRead(const std::string &path) {
    const std::vector<unsigned char> bytes = readWholeFile(path);
    if (bytes.size() >= 4 && std::memcmp(bytes.data(), "OggS", 4) == 0)
        return 27 + 255 + 255 * 255 + 4096;
    if (bytes.size() < 8 + 18 || std::memcmp(bytes.data(), "fLaC", 4) != 0 || (bytes[4] & 0x7F) != 0)
        return 0;
    const unsigned char *info = bytes.data() + 8;
    const unsigned int maxBlock = (unsigned int)info[2] << 8 | info[3];
    const unsigned int rate = (unsigned int)info[10] << 12 | (unsigned int)info[11] << 4 | info[12] >> 4;
    const unsigned int channels = ((info[12] >> 1) & 0x07) + 1;
    const unsigned int bits = (((unsigned int)info[12] & 0x01) << 4 | info[13] >> 4) + 1;
    const unsigned int mix = (unsigned int)std::ceil(rate * kMixSeconds);
    const unsigned int frames = maxBlock ? (mix + maxBlock - 1) / maxBlock : 1;
    return (maxBlock * (channels * bits + 1) + 7) / 8 * (frames ? frames : 1);
}

// What follows a file's audio in testTrailingTag.
enum class Trailing { Zeros, Id3v1, Ape };

void put32(std::vector<unsigned char> &out, uint32_t v) {
    for (int i = 0; i < 4; ++i)
        out.push_back((unsigned char)(v >> (8 * i)));
}

// An APEv2 tag (a header, one binary item: the cover, a footer), as
// foobar2000 or Mp3tag writes one.
std::vector<unsigned char> apeTag(size_t coverBytes) {
    std::vector<unsigned char> items;
    put32(items, (uint32_t)coverBytes);
    put32(items, 1u << 1);  // binary
    const char key[] = "Cover Art (Front)";
    items.insert(items.end(), key, key + sizeof(key));
    items.insert(items.end(), coverBytes, 0xD8);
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

// Plays a voice of an MP3 or a FLAC to its end, paced, with the reader held
// back for the last second, with something after its audio: 2.4 MB of zeros,
// an ID3v1 tag, or an APEv2 tag with a 2.4 MB cover. Its decoder never scans
// what follows for another frame (dr_mp3 finds an ID3v1 or APEv2 tag; any
// decoder is asked for nothing past the source's count), so nothing is read
// on the voice's thread, and the voice plays all of the source's count and
// ends: an MP3 the whole of its audio, as with no tag.
void testTrailingTag(const std::string &path, Trailing trailing) {
    SoLoud::WavStream plain;
    if (plain.load(path.c_str()) != SoLoud::SO_NO_ERROR ||
        (plain.mFiletype != SoLoud::WAVSTREAM_MP3 && plain.mFiletype != SoLoud::WAVSTREAM_FLAC))
        return;
    const char *const name = trailing == Trailing::Zeros ? "zeros" : trailing == Trailing::Id3v1 ? "an ID3v1 tag" : "an APE tag";
    std::vector<unsigned char> bytes = readWholeFile(path);
    if (trailing == Trailing::Zeros) {
        bytes.insert(bytes.end(), 2400 * 1024, 0);
    } else if (trailing == Trailing::Id3v1) {
        const char tag[] = "TAG";
        bytes.insert(bytes.end(), tag, tag + 3);
        bytes.insert(bytes.end(), 125, 0);
    } else {
        const std::vector<unsigned char> tag = apeTag(2400 * 1024);
        bytes.insert(bytes.end(), tag.begin(), tag.end());
    }
    const std::string out = gDir + "/trailing_tag" + path.substr(path.rfind('.'));
    writeFile(out, bytes);
    SoLoud::WavStream stream;
    if (stream.load(out.c_str()) != SoLoud::SO_NO_ERROR) {
        CHECK(false, "%s with %s: loads", path.c_str(), name);
        return;
    }
    // After zeros (no tag dr_mp3 knows) an MP3's count may be short of the
    // file's alone: minimp3 drops a last frame that isn't followed by
    // another's header.
    if (trailing != Trailing::Zeros)
        CHECK(stream.mSampleCount == plain.mSampleCount, "%s with %s: %u samples, not %u", path.c_str(), name,
              stream.mSampleCount, plain.mSampleCount);
    // An MP3 counted from its Info or Xing frame keeps its count after zeros,
    // but dr_mp3 scans them for a header after its last frame (and, finding
    // none, drops it): the voice ends a frame short, having read them in the
    // mix. Not this test's.
    if (trailing == Trailing::Zeros && stream.mFiletype == SoLoud::WAVSTREAM_MP3 &&
        stream.mSampleCount == plain.mSampleCount) {
        std::printf("  %-40s with zeros: skipped (counted from its Info frame)\n", path.c_str());
        return;
    }
    SoLoud::AudioSourceInstance *inst = stream.createInstance();
    inst->init(stream, 0);
    std::vector<float> block(kBlock * MAX_CHANNELS);
    const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
    // For its last second the reader is held back, as on storage slow to
    // wake, once it has caught up with the voice (played here at many times
    // its speed): a decoder that scanned the tag would outrun the ring.
    const unsigned long long rate = (unsigned long long)stream.mBaseSamplerate;
    const unsigned long long lastSecond = stream.mSampleCount > rate ? stream.mSampleCount - rate : 0;
    unsigned long long total = 0;
    bool heldBack = false;
    for (;;) {
        if (!heldBack && total >= lastSecond) {
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            SoLoud::gWavStreamReadAheadTestDelayUs.store(50000);
            heldBack = true;
        }
        const unsigned int n = inst->getAudio(block.data(), kBlock, kBlock);
        total += n;
        if (n < kBlock)
            break;
        std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
    const unsigned long long misses = SoLoud::gWavStreamReadAheadMisses.load() - before;
    CHECK(total == stream.mSampleCount, "%s with %s: played %llu of %u samples", path.c_str(), name, total,
          stream.mSampleCount);
    CHECK(inst->hasEnded(), "%s with %s: ended", path.c_str(), name);
    if (!SANITIZED)
        CHECK(misses == 0, "%s with %s: %llu reads missed the ring by its end", path.c_str(), name, misses);
    delete inst;
    std::printf("  %-40s with %s ends, reading nothing past its audio\n", path.c_str(), name);

    // Held in memory (loadMem, its own copy, as Player::loadMem makes it):
    // its tag found as from disk, the same count, played to its end.
    if (trailing == Trailing::Zeros)
        return;
    SoLoud::WavStream held;
    if (held.loadMem(bytes.data(), (unsigned int)bytes.size(), true, true) != SoLoud::SO_NO_ERROR) {
        CHECK(false, "%s with %s in memory: loads", path.c_str(), name);
        return;
    }
    std::fill(bytes.begin(), bytes.end(), 0); // Its own copy plays: the bytes given are gone
    std::vector<unsigned char>().swap(bytes);
    CHECK(held.mSampleCount == plain.mSampleCount, "%s with %s in memory: %u samples, not %u", path.c_str(), name,
          held.mSampleCount, plain.mSampleCount);
    SoLoud::AudioSourceInstance *voice = held.createInstance();
    voice->init(held, 0);
    unsigned long long played = 0;
    for (;;) {
        const unsigned int n = voice->getAudio(block.data(), kBlock, kBlock);
        played += n;
        if (n < kBlock)
            break;
    }
    CHECK(played == held.mSampleCount, "%s with %s in memory: played %llu of %u samples", path.c_str(), name, played,
          held.mSampleCount);
    CHECK(voice->hasEnded(), "%s with %s in memory: ended", path.c_str(), name);
    delete voice;
    std::printf("  %-40s with %s ends, held in memory\n", path.c_str(), name);
}

void testTrailingTags(const std::string &path) {
    testTrailingTag(path, Trailing::Zeros);
    testTrailingTag(path, Trailing::Id3v1);
    testTrailingTag(path, Trailing::Ape);
}

// Plays a voice of the file well past its head, then loops it back to its
// start as SoLoud does (a seek to 0) and plays on, three times: after each
// loop nothing is read from the file on the voice's thread, the restart
// coming from the head while the reader starts again behind it. The first
// mix after each loop takes 50 ms of audio in one go while the reader is held
// back, so it all comes from the head.
void testLoops(const std::string &path, unsigned int minAudioStart) {
    SoLoud::WavStream stream;
    if (stream.load(path.c_str()) != SoLoud::SO_NO_ERROR) {
        std::printf("  %-40s skipped (doesn't load)\n", path.c_str());
        return;
    }
    CHECK(stream.mHead != nullptr, "%s: a head", path.c_str());
    if (!stream.mHead)
        return;
    CHECK(stream.mAudioStart >= minAudioStart, "%s: audio starts at %u", path.c_str(), stream.mAudioStart);
    // Past a long tag the head starts where the audio does.
    const unsigned int expectedStart = stream.mAudioStart > 64 * 1024 ? stream.mAudioStart : 0;
    CHECK(stream.mHead->start == expectedStart, "%s: head starts at %u, not %u", path.c_str(), stream.mHead->start,
          expectedStart);
    // A head that holds two of its decoder's biggest reads, and a ring
    // (for a file longer than a megabyte past its head) that holds four, and
    // that a decoder's refill can't empty.
    const unsigned int headEnd = stream.mHead->start + (unsigned int)stream.mHead->bytes.size();
    // Two and four of them, up to 2 and 4 MB.
    const unsigned int largest = largestRead(path);
    const size_t headLeast = std::min<size_t>(2ull * largest, 2 * 1024 * 1024);
    const size_t ringLeast = std::min<size_t>(4ull * largest, 4 * 1024 * 1024);
    CHECK(stream.mHead->bytes.size() >= std::min<size_t>(headLeast, stream.mFileLength - stream.mHead->start),
          "%s: a head of %zu bytes, a read of up to %u", path.c_str(), stream.mHead->bytes.size(), largest);
    if (stream.mFileLength - headEnd > 1024 * 1024)
        CHECK(stream.readAheadBytes() >= 256 * 1024 && stream.readAheadBytes() >= ringLeast,
              "%s: a ring of %u bytes, a read of up to %u", path.c_str(), stream.readAheadBytes(), largest);

    SoLoud::AudioSourceInstance *inst = stream.createInstance();
    inst->init(stream, 0);
    std::vector<float> block(kBlock * MAX_CHANNELS);
    std::vector<float> scratch(kBlock * MAX_CHANNELS);
    auto play = [&](unsigned int blocks) {
        for (unsigned int b = 0; b < blocks; ++b) {
            inst->getAudio(block.data(), kBlock, kBlock);
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    };
    play(1000);
    const unsigned int mix = (unsigned int)std::ceil(stream.mBaseSamplerate * kMixSeconds);
    for (int loop = 0; loop < 3; ++loop) {
        const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
        SoLoud::gWavStreamReadAheadTestDelayUs.store(20000);
        inst->seek(0, scratch.data(), (unsigned int)scratch.size());
        for (unsigned int done = 0; done < mix; done += kBlock)
            inst->getAudio(block.data(), kBlock, kBlock);
        SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
        // The next mix comes a mix later.
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
        play(1000);
        const unsigned long long misses = SoLoud::gWavStreamReadAheadMisses.load() - before;
        if (!SANITIZED)
            CHECK(misses == 0, "%s: %llu reads missed the ring after loop %d", path.c_str(), misses, loop + 1);
    }
    delete inst;
    std::printf("  %-40s loops from memory\n", path.c_str());
}

// ---- In the mixer ------------------------------------------------------------

constexpr unsigned int kMixRate = 44100;
constexpr unsigned int kMixBlock = 512;

// A source of [path] from disk (read ahead) or from memory, played in an
// engine of its own on the null backend, mixed by hand.
struct MixRig {
    // The engine outlives the source, and the bytes a source in memory
    // reads outlive it too.
    SoLoud::Soloud engine;
    std::vector<unsigned char> bytes;
    SoLoud::WavStream stream;
    SoLoud::handle voice = 0;

    MixRig(const std::string &path, bool fromDisk, bool renderAhead = false) {
        if (renderAhead)
            engine.setRenderAheadConfig(512, 4096);
        CHECK(engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER, kMixRate, kMixBlock, 2) ==
                  SoLoud::SO_NO_ERROR,
              "%s: the engine starts", path.c_str());
        if (fromDisk) {
            CHECK(stream.load(path.c_str()) == SoLoud::SO_NO_ERROR, "%s: loads", path.c_str());
        } else {
            bytes = readWholeFile(path);
            CHECK(stream.loadMem(bytes.data(), (unsigned int)bytes.size(), false, false) == SoLoud::SO_NO_ERROR,
                  "%s: loads into memory", path.c_str());
        }
    }
    ~MixRig() {
        // The voices first: they read the source.
        engine.deinit();
    }

    // Mixes [blocks] blocks into [out], paced so the reader keeps ahead.
    void mix(std::vector<float> &out, unsigned int blocks, unsigned int paceUs = 300) {
        std::vector<float> buffer(kMixBlock * 2);
        for (unsigned int b = 0; b < blocks; ++b) {
            engine.mix(buffer.data(), kMixBlock);
            out.insert(out.end(), buffer.begin(), buffer.end());
            if (paceUs)
                std::this_thread::sleep_for(std::chrono::microseconds(paceUs));
        }
    }
};

bool sameSamples(const std::vector<float> &a, const std::vector<float> &b) {
    return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(float)) == 0;
}

// A looping voice with a loop fade, wrapping at the source's end (to its
// start) and then at a loop end point (to a loop point inside the head):
// the mixer seeks it there under the audio mutex. From disk it sounds as
// from memory, and each wrap to the start, with the reader held back, reads
// nothing from the file: the head serves it. Nor does a wrap ask the file
// its size (a call into the file system in the mix): its decoder's seek is
// checked against the length the voice knows. A read that reaches the
// file's end does ask, once, whether it grew (a download): a FLAC's decoder
// reads ahead to the end before the wrap (endQueriesPerWrap 1), a WAV's no
// further than its audio (0). The voice's reader runs through it all, and
// the voice reads through it: a voice whose reader didn't start reads past
// its head from the file, and one with neither head nor reader reads every
// byte from the file, none of which counts as a miss.
void testMixerLoops(const std::string &path, unsigned int endQueriesPerWrap) {
    std::printf("mixer: a looping disk voice with a loop fade, as from memory\n");
    std::vector<float> outputs[2];
    unsigned long long wrapMisses = 0, endSizeQueries = 0, regionSizeQueries = 0;
    unsigned int wraps = 0, endWraps = 0, windowsWithoutReader = 0;
    unsigned long long directReads = 0;
    for (int fromDisk = 0; fromDisk < 2; ++fromDisk) {
        MixRig rig(path, fromDisk != 0);
        const double length = rig.stream.getLength();
        const unsigned long long directBefore = SoLoud::gWavStreamReadAheadDirectReads.load();
        rig.voice = rig.engine.play(rig.stream);
        rig.engine.setLooping(rig.voice, true);
        rig.engine.setLoopFadeTime(rig.voice, 0.02);
        std::vector<float> &out = outputs[fromDisk];
        // Its last second, then the wrap to the start, three times.
        for (int pass = 0; pass < 3; ++pass) {
            rig.engine.seek(rig.voice, length - 1.0);
            rig.mix(out, 40);
            // The reader reads the rest of the file meanwhile, whatever it
            // was doing (held back) before the seek.
            if (fromDisk)
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
            const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
            const unsigned long long queriesBefore = SoLoud::gWavStreamReadAheadSizeQueries.load();
            const unsigned int loopsBefore = rig.engine.getLoopCount(rig.voice);
            SoLoud::gWavStreamReadAheadTestDelayUs.store(50000);
            rig.mix(out, 80, 0); // the wrap, and a second from the start
            SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
            if (fromDisk) {
                wrapMisses += SoLoud::gWavStreamReadAheadMisses.load() - before;
                endSizeQueries += SoLoud::gWavStreamReadAheadSizeQueries.load() - queriesBefore;
                endWraps += rig.engine.getLoopCount(rig.voice) - loopsBefore;
                windowsWithoutReader += SoLoud::gWavStreamReadAheadReaders.load() != 1;
            }
        }
        wraps += endWraps;
        // A loop region inside the head, with a fade at its end point.
        rig.engine.setLoopPoint(rig.voice, 0.25);
        rig.engine.setLoopEndPoint(rig.voice, 0.75);
        rig.engine.seek(rig.voice, 0.5);
        const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
        const unsigned long long queriesBefore = SoLoud::gWavStreamReadAheadSizeQueries.load();
        const unsigned int loopsBefore = rig.engine.getLoopCount(rig.voice);
        SoLoud::gWavStreamReadAheadTestDelayUs.store(50000);
        rig.mix(out, 200, 0); // 2.3 s: four wraps
        SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
        if (fromDisk) {
            wrapMisses += SoLoud::gWavStreamReadAheadMisses.load() - before;
            regionSizeQueries += SoLoud::gWavStreamReadAheadSizeQueries.load() - queriesBefore;
            wraps += rig.engine.getLoopCount(rig.voice) - loopsBefore;
            windowsWithoutReader += SoLoud::gWavStreamReadAheadReaders.load() != 1;
            directReads = SoLoud::gWavStreamReadAheadDirectReads.load() - directBefore;
        }
    }
    CHECK(wraps >= 7, "loops: %u wraps", wraps);
    CHECK(windowsWithoutReader == 0,
          "loops: the disk voice ran without its one reader in %u of its 4 windows, so its reads past the head "
          "went to the file uncounted",
          windowsWithoutReader);
    CHECK(directReads == 0,
          "loops: the disk voice made %llu reads with neither head nor reader, all of them from the file, uncounted",
          directReads);
    CHECK(sameSamples(outputs[0], outputs[1]), "loops: the disk voice (%zu samples) differs from memory (%zu)",
          outputs[1].size(), outputs[0].size());
    CHECK(wrapMisses == 0, "loops: %llu reads at the wraps missed the head", wrapMisses);
    CHECK(endSizeQueries <= endQueriesPerWrap * endWraps, "loops: %llu size queries at %u wraps at the end",
          endSizeQueries, endWraps);
    CHECK(regionSizeQueries == 0, "loops: %llu size queries at the wraps of a loop region", regionSizeQueries);
    std::printf("  %-40s %u wraps, %llu reads from the file at them, the same as from memory; %llu and %llu size "
                "queries\n",
                path.c_str(), wraps, wrapMisses, endSizeQueries, regionSizeQueries);
    waitForReaders("mixer loops");
}

// Seeks of a playing disk voice (Soloud::seek, under the audio mutex), with
// the reader held back for a second after each: one past the head into what
// the ring holds (its MP3's head is 64 KB, 4 s; its ring 256 KB, 15 s past
// that) reads nothing from the file, nor asks it its size; one far ahead and
// one back (outside it) read the file directly. The voice sounds as from memory through all of
// them.
void testMixerSeeks(const std::string &path) {
    std::printf("mixer: seeks inside and outside what the ring holds, as from memory\n");
    std::vector<float> outputs[2];
    unsigned long long insideMisses = 0, outsideMisses = 0, insideSizeQueries = 0;
    for (int fromDisk = 0; fromDisk < 2; ++fromDisk) {
        MixRig rig(path, fromDisk != 0);
        const double length = rig.stream.getLength();
        rig.voice = rig.engine.play(rig.stream);
        std::vector<float> &out = outputs[fromDisk];
        rig.mix(out, 100); // 1.2 s
        // The reader fills the ring meanwhile.
        if (fromDisk)
            std::this_thread::sleep_for(std::chrono::milliseconds(300));
        const double targets[] = {10.0, length * 0.8, length * 0.1};
        for (int i = 0; i < 3; ++i) {
            const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
            const unsigned long long queriesBefore = SoLoud::gWavStreamReadAheadSizeQueries.load();
            SoLoud::gWavStreamReadAheadTestDelayUs.store(1000000);
            rig.engine.seek(rig.voice, targets[i]);
            rig.mix(out, 40, 0);
            SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
            if (fromDisk)
                (i == 0 ? insideMisses : outsideMisses) += SoLoud::gWavStreamReadAheadMisses.load() - before;
            if (fromDisk && i == 0)
                insideSizeQueries += SoLoud::gWavStreamReadAheadSizeQueries.load() - queriesBefore;
            rig.mix(out, 40);
            if (fromDisk)
                std::this_thread::sleep_for(std::chrono::milliseconds(300));
        }
    }
    CHECK(sameSamples(outputs[0], outputs[1]), "seeks: the disk voice (%zu samples) differs from memory (%zu)",
          outputs[1].size(), outputs[0].size());
    if (!SANITIZED)
        CHECK(insideMisses == 0, "seeks: %llu reads from the file after a seek inside the ring", insideMisses);
    CHECK(outsideMisses > 0, "seeks: no read from the file after the seeks outside the ring");
    // Nor does its decoder's seek there ask the file its size.
    CHECK(insideSizeQueries == 0, "seeks: %llu size queries at a seek inside the ring", insideSizeQueries);
    std::printf("  %-40s %llu reads from the file after a seek inside the ring, %llu outside\n", path.c_str(),
                insideMisses, outsideMisses);
    waitForReaders("mixer seeks");
}

// With the render-ahead ring: the device reads part of the rendered window,
// then a play() lands inside it. A WavStream voice can't be restored to a
// checkpoint, so the engine doesn't roll back over it (the new voice starts
// going forward), from disk or from memory: the disk voice sounds as from
// memory, its render-ahead mixes reading ahead of the device.
void testRenderAhead(const std::string &path, const std::string &other) {
    std::printf("mixer: render-ahead and a play() inside its window, as from memory\n");
    std::vector<float> outputs[2];
    for (int fromDisk = 0; fromDisk < 2; ++fromDisk) {
        MixRig rig(path, fromDisk != 0, true);
        CHECK(rig.engine.isRenderAheadEnabled(), "render-ahead: enabled");
        SoLoud::WavStream second;
        const std::vector<unsigned char> secondBytes = readWholeFile(other);
        second.loadMem(secondBytes.data(), (unsigned int)secondBytes.size(), false, false);
        rig.voice = rig.engine.play(rig.stream);
        std::vector<float> &out = outputs[fromDisk];
        std::vector<float> frames(4096 * 2);
        for (int step = 0; step < 60; ++step) {
            rig.engine.renderRingTopUp_internal();
            const unsigned int n = std::min(1024u, rig.engine.mRenderRing.availableToRead());
            rig.engine.mRenderRing.read(frames.data(), n);
            out.insert(out.end(), frames.begin(), frames.begin() + n * 2);
            if (step == 20 || step == 40)
                rig.engine.play(second, 0.5f);
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
        rig.engine.stopAudioSource(second);
    }
    CHECK(sameSamples(outputs[0], outputs[1]), "render-ahead: the disk voice (%zu samples) differs from memory (%zu)",
          outputs[1].size(), outputs[0].size());
    waitForReaders("render-ahead");
}

// A FLAC still being written (a download) whose STREAMINFO already counts
// every frame: its source loads, and its voice opens, with the first 40% of
// the file. The rest is appended while the voice plays from its head and its
// ring, before it reaches the part not yet written: it plays all of it, as
// the whole file from memory, as a DiskFile read on through a growing file.
// (A WAV doesn't: dr_wav counts its frames to the end of the file at load.)
void testGrowingVoice(const std::string &asset) {
    std::printf("mixer: a disk voice of a file still being written plays what is appended\n");
    const std::vector<unsigned char> whole = readWholeFile(asset);
    const std::string path = gDir + "/growing.flac";
    const size_t part = whole.size() * 2 / 5;
    writeFile(path, std::vector<unsigned char>(whole.begin(), whole.begin() + part));
    std::vector<float> outputs[2];
    for (int fromDisk = 0; fromDisk < 2; ++fromDisk) {
        MixRig rig(fromDisk ? path : asset, fromDisk != 0);
        rig.voice = rig.engine.play(rig.stream);
        if (fromDisk) {
            CHECK(rig.stream.mHead && rig.stream.mHead->fileLength == part, "growing: a head of the file at its load");
            CHECK(SoLoud::gWavStreamReadAheadReaders.load() == 1, "growing: %d readers",
                  SoLoud::gWavStreamReadAheadReaders.load());
        }
        std::vector<float> &out = outputs[fromDisk];
        rig.mix(out, 100); // 1.2 s, of about 6 s written
        if (fromDisk)
            appendToFile(path, std::vector<unsigned char>(whole.begin() + part, whole.end()));
        for (int b = 0; b < 4000 && rig.engine.isValidVoiceHandle(rig.voice); ++b)
            rig.mix(out, 1, 0);
        CHECK(!rig.engine.isValidVoiceHandle(rig.voice), "growing: the voice ends");
    }
    CHECK(sameSamples(outputs[0], outputs[1]), "growing: the disk voice (%zu samples) differs from memory (%zu)",
          outputs[1].size(), outputs[0].size());
    std::printf("  %zu samples from disk, %zu from memory\n", outputs[1].size(), outputs[0].size());
    waitForReaders("growing");
}

// A FLAC still being written whose STREAMINFO counts every frame, loaded
// with only its start written: so little that its head holds all of it (its
// source gives its voices no ring), or a few KB more than its head (a ring of
// those few KB). The rest is appended before it plays. Its voice opens the
// whole file, so doesn't use the head (the file's size changed), and reads
// it through a ring sized for the file it opened, as for a source loaded
// with the whole file: once the reader has filled it, the mix reads nothing
// from the file for seconds with the reader held back, and the voice sounds
// as the whole file from memory.
void testGrownBeforePlay(const std::string &asset) {
    std::printf("mixer: a disk voice of a file that grew between its load and its play reads it ahead\n");
    const std::vector<unsigned char> whole = readWholeFile(asset);
    SoLoud::WavStream complete;
    CHECK(complete.load(asset.c_str()) == SoLoud::SO_NO_ERROR, "grown: the whole file loads");
    const unsigned int ring = complete.readAheadBytes();
    // The head of a short start of the file: the least a head of this FLAC
    // holds (two of its biggest reads for one mix), more than its first
    // two seconds at so few bytes.
    const std::string path = gDir + "/grown_before_play.flac";
    writeFile(path, std::vector<unsigned char>(whole.begin(), whole.begin() + 400 * 1024));
    unsigned int headEnd = 0;
    {
        SoLoud::WavStream probe;
        CHECK(probe.load(path.c_str()) == SoLoud::SO_NO_ERROR && probe.mHead, "grown: its start loads, with a head");
        if (probe.mHead)
            headEnd = probe.mHead->start + (unsigned int)probe.mHead->bytes.size();
    }
    const struct {
        const char *name;
        unsigned int written;
        unsigned int sourceRing;
    } cases[] = {{"all in its head", headEnd - 4 * 1024, 0}, {"8 KB past its head", headEnd + 8 * 1024, 8 * 1024}};
    for (const auto &c : cases) {
        writeFile(path, std::vector<unsigned char>(whole.begin(), whole.begin() + c.written));
        std::vector<float> outputs[2];
        unsigned long long misses = 0, directReads = 0;
        for (int fromDisk = 0; fromDisk < 2; ++fromDisk) {
            MixRig rig(fromDisk ? path : asset, fromDisk != 0);
            if (fromDisk) {
                CHECK(rig.stream.mHead && rig.stream.mHead->fileLength == c.written &&
                          rig.stream.readAheadBytes() == c.sourceRing,
                      "grown, %s: its source gives a ring of %u bytes, not %u", c.name, rig.stream.readAheadBytes(),
                      c.sourceRing);
                appendToFile(path, std::vector<unsigned char>(whole.begin() + c.written, whole.end()));
            }
            const unsigned long long ringBytesBefore = SoLoud::gWavStreamReadAheadRingBytes.load();
            const unsigned long long directBefore = SoLoud::gWavStreamReadAheadDirectReads.load();
            rig.voice = rig.engine.play(rig.stream);
            std::vector<float> &out = outputs[fromDisk];
            if (fromDisk) {
                const unsigned long long voiceRing = SoLoud::gWavStreamReadAheadRingBytes.load() - ringBytesBefore;
                CHECK(SoLoud::gWavStreamReadAheadReaders.load() == 1, "grown, %s: %d readers", c.name,
                      SoLoud::gWavStreamReadAheadReaders.load());
                CHECK(voiceRing == ring, "grown, %s: a ring of %llu bytes, %u for a source of the whole file", c.name,
                      voiceRing, ring);
                // The reader fills its ring, then is held back, as on
                // storage slow to wake.
                std::this_thread::sleep_for(std::chrono::milliseconds(1000));
                SoLoud::gWavStreamReadAheadTestDelayUs.store(50000);
            }
            const unsigned long long before = SoLoud::gWavStreamReadAheadMisses.load();
            rig.mix(out, 300); // 3.5 s
            SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
            if (fromDisk) {
                misses = SoLoud::gWavStreamReadAheadMisses.load() - before;
                directReads = SoLoud::gWavStreamReadAheadDirectReads.load() - directBefore;
            }
        }
        CHECK(sameSamples(outputs[0], outputs[1]), "grown, %s: the disk voice (%zu samples) differs from memory (%zu)",
              c.name, outputs[1].size(), outputs[0].size());
        CHECK(misses == 0, "grown, %s: %llu reads in the mix missed the ring", c.name, misses);
        // A read past the ring straight from the file is no miss.
        CHECK(directReads == 0, "grown, %s: the disk voice read the file directly %llu times", c.name, directReads);
        std::printf("  %-20s %llu reads in the mix missed the ring\n", c.name, misses);
        waitForReaders("grown before play");
    }
}

// The voice's end, from the mixer and from Dart's calls, while its reader is
// in a slow read (held back 300 ms before each): none of them waits for it,
// and every reader ends afterwards.
void testVoiceEnds(const std::string &path) {
    std::printf("the end of a voice: nothing waits for its reader\n");
    const unsigned int slowUs = 300000;
    {
        // It plays to its end in the mix.
        MixRig rig(path, true);
        rig.voice = rig.engine.play(rig.stream);
        // Past its ring: its reader starts again from there, with a slow
        // read. The mixes are timed once it is inside that read: an idle
        // reader ends at once when woken, so a voice's end that waited for
        // it would pass.
        SoLoud::gWavStreamReadAheadTestDelayUs.store(slowUs);
        rig.engine.seek(rig.voice, rig.stream.getLength() - 0.3);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (SoLoud::gWavStreamReadAheadTestDelaying.load() < 1 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        CHECK(SoLoud::gWavStreamReadAheadTestDelaying.load() == 1, "end in the mix: %d of 1 reader in a slow read",
              SoLoud::gWavStreamReadAheadTestDelaying.load());
        std::vector<float> out;
        double worst = 0;
        for (int b = 0; b < 100 && rig.engine.isValidVoiceHandle(rig.voice); ++b) {
            const auto start = std::chrono::steady_clock::now();
            rig.mix(out, 1, 0);
            worst = std::max(worst, millisecondsSince(start));
        }
        SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
        CHECK(!rig.engine.isValidVoiceHandle(rig.voice), "end in the mix: the voice ended");
        CHECK(worst < 100, "end in the mix: a mix took %.1f ms", worst);
        std::printf("  ended in the mix: the slowest mix took %.2f ms\n", worst);
    }
    waitForReaders("end in the mix");
    {
        // It is stopped (SoLoud::stop), then its source is destroyed with
        // more voices playing (dispose).
        MixRig rig(path, true);
        auto stream = std::make_unique<SoLoud::WavStream>();
        CHECK(stream->load(path.c_str()) == SoLoud::SO_NO_ERROR, "stop: loads");
        const SoLoud::handle voices[] = {rig.engine.play(*stream), rig.engine.play(*stream), rig.engine.play(*stream)};
        rig.voice = voices[0];
        std::vector<float> out;
        rig.mix(out, 20);
        SoLoud::gWavStreamReadAheadTestDelayUs.store(slowUs);
        // Each voice seeks past its ring, so its reader starts again there
        // with a slow read: the stop and the destruction are timed with
        // every reader inside one, holding its file.
        for (int i = 0; i < 3; ++i)
            rig.engine.seek(voices[i], rig.stream.getLength() * (0.7 + 0.1 * i));
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (SoLoud::gWavStreamReadAheadTestDelaying.load() < 3 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        CHECK(SoLoud::gWavStreamReadAheadTestDelaying.load() == 3, "stop: %d of 3 readers in a slow read",
              SoLoud::gWavStreamReadAheadTestDelaying.load());
        auto start = std::chrono::steady_clock::now();
        rig.engine.stop(rig.voice);
        const double stopped = millisecondsSince(start);
        start = std::chrono::steady_clock::now();
        stream.reset();
        const double disposed = millisecondsSince(start);
        SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
        CHECK(stopped < 100, "stop: took %.1f ms", stopped);
        CHECK(disposed < 100, "dispose: took %.1f ms", disposed);
        std::printf("  stop took %.2f ms, destroying the source with two voices reading %.2f ms\n", stopped,
                    disposed);
    }
    waitForReaders("stop and dispose");
    {
        // The engine goes with voices still reading.
        double deinit = 0;
        {
            SoLoud::Soloud engine;
            engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER, kMixRate, kMixBlock, 2);
            SoLoud::WavStream stream;
            CHECK(stream.load(path.c_str()) == SoLoud::SO_NO_ERROR, "deinit: loads");
            // Every reader's first read is a slow one.
            SoLoud::gWavStreamReadAheadTestDelayUs.store(slowUs);
            for (int i = 0; i < 4; ++i)
                engine.seek(engine.play(stream), i * 2.0);
            std::vector<float> buffer(kMixBlock * 2);
            engine.mix(buffer.data(), kMixBlock);
            const int reading = SoLoud::gWavStreamReadAheadReaders.load();
            CHECK(reading == 4, "deinit: %d readers", reading);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (SoLoud::gWavStreamReadAheadTestDelaying.load() < 4 && std::chrono::steady_clock::now() < deadline)
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            CHECK(SoLoud::gWavStreamReadAheadTestDelaying.load() == 4, "deinit: %d of 4 readers in a slow read",
                  SoLoud::gWavStreamReadAheadTestDelaying.load());
            const auto start = std::chrono::steady_clock::now();
            engine.deinit();
            deinit = millisecondsSince(start);
            SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
        }
        CHECK(deinit < 100, "deinit: took %.1f ms", deinit);
        std::printf("  deinit with four voices reading took %.2f ms\n", deinit);
    }
    waitForReaders("deinit");
}

// A voice stopped while its reader is in a slow read: the reader keeps its
// own handle on the file until that read returns. The file can be deleted
// at once all the same, as when the voice's handle, closed by the stop, was
// its only one: on Windows the reader's handle shares deleting. So does the
// voice's own (a voice the render-ahead keeps after its stop keeps it): a
// file open in a ReadAheadFile can be deleted, and read on, as on other
// systems.
void testDeleteAfterStop(const std::string &asset) {
    std::printf("a file can be deleted as soon as its voice stops, its reader still reading it\n");
    {
        const std::string path = gDir + "/delete_while_open.bin";
        const std::vector<unsigned char> bytes = randomBytes(256 * 1024, 31);
        writeFile(path, bytes);
        SoLoud::ReadAheadFile file;
        CHECK(file.open(path.c_str(), nullptr, 64 * 1024) == SoLoud::SO_NO_ERROR, "delete while open: open");
        std::error_code error;
        const bool removed = fs::remove(path, error);
        CHECK(removed && !error, "delete while open: %s", error ? error.message().c_str() : "not removed");
        std::vector<unsigned char> got(bytes.size());
        const unsigned int n = file.read(got.data(), (unsigned int)got.size());
        CHECK(n == bytes.size() && got == bytes, "delete while open: read %u bytes", n);
    }
    waitForReaders("delete while open");
    const std::string path = gDir + "/delete_after_stop.flac";
    writeFile(path, readWholeFile(asset));
    {
        MixRig rig(path, true);
        rig.voice = rig.engine.play(rig.stream);
        std::vector<float> out;
        rig.mix(out, 20);
        SoLoud::gWavStreamReadAheadTestDelayUs.store(300000);
        // Past its ring: its reader starts again there, with a slow read.
        rig.engine.seek(rig.voice, rig.stream.getLength() * 0.7);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (SoLoud::gWavStreamReadAheadTestDelaying.load() < 1 && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        CHECK(SoLoud::gWavStreamReadAheadTestDelaying.load() == 1, "delete after stop: the reader in a slow read");
        rig.engine.stop(rig.voice);
        std::error_code error;
        const bool removed = fs::remove(path, error);
        CHECK(SoLoud::gWavStreamReadAheadTestDelaying.load() == 1, "delete after stop: the reader still reading");
        SoLoud::gWavStreamReadAheadTestDelayUs.store(0);
        CHECK(removed && !error, "delete after stop: %s", error ? error.message().c_str() : "not removed");
    }
    waitForReaders("delete after stop");
}

// A source held in memory (loadMem, as LoadMode.disk with bytes; loadToMem;
// loadFile over a File of the app's) reads no file in the mix: none of its
// voices starts a reader.
void testNoReaderInMemory(const std::string &path) {
    std::printf("a source in memory starts no reader\n");
    const std::vector<unsigned char> bytes = readWholeFile(path);
    SoLoud::Soloud engine;
    engine.init(SoLoud::Soloud::CLIP_ROUNDOFF, SoLoud::Soloud::NULLDRIVER, kMixRate, kMixBlock, 2);
    SoLoud::DiskFile file;
    SoLoud::WavStream fromBytes, toMemory, fromFile;
    CHECK(fromBytes.loadMem(bytes.data(), (unsigned int)bytes.size(), true, true) == SoLoud::SO_NO_ERROR,
          "loadMem: loads");
    CHECK(toMemory.loadToMem(path.c_str()) == SoLoud::SO_NO_ERROR, "loadToMem: loads");
    CHECK(file.open(path.c_str()) == SoLoud::SO_NO_ERROR, "loadFile: opens");
    CHECK(fromFile.loadFile(&file) == SoLoud::SO_NO_ERROR, "loadFile: loads");
    CHECK(!fromBytes.mHead && !toMemory.mHead && !fromFile.mHead, "in memory: no head");
    const unsigned long long missesBefore = SoLoud::gWavStreamReadAheadMisses.load();
    engine.play(fromBytes);
    engine.play(fromBytes);
    engine.play(toMemory);
    engine.play(fromFile);
    const int readers = SoLoud::gWavStreamReadAheadReaders.load();
    std::vector<float> buffer(kMixBlock * 2);
    for (int b = 0; b < 20; ++b)
        engine.mix(buffer.data(), kMixBlock);
    CHECK(readers == 0, "in memory: %d readers", readers);
    CHECK(SoLoud::gWavStreamReadAheadMisses.load() == missesBefore, "in memory: reads counted as missed");
    engine.deinit();
}

}  // namespace

int main(int argc, char **argv) {
    // Progress as it goes, through a pipe too.
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    gDir = makeTestTempDir("wavstream_read_ahead");
    if (gDir.empty()) {
        std::fprintf(stderr, "no temporary directory\n");
        return 2;
    }

    testByteLevel();
    testKnobOff();
    testStaleHead();
    testReplacedSameSizeAndTime();
    testRewrittenSameSecond();
    testTouchedFile();
    testUnknownFileIndex();
    testGrowingFileDirect();
    testGrowingFileReadAhead();
    testGrowingFileSeek();
    testChangedWhileOpening();
    testFileGoneUnderHead();
    testReopen();
    testSteadyState();
    testSeekWakesReader();
    testDecoderBursts();
    testLifetime();

    static const char *const kAssets[] = {
        "example/assets/audio/8_bit_mentality.mp3",
        "example/assets/audio/sample-MP3.mp3",
        "example/assets/audio/test_mpeg2_24khz_mono.mp3",
        "example/assets/audio/sample-WAV.wav",
        "example/assets/audio/sample-FLAC.flac",
        "example/assets/audio/sample-vorbis.ogg",
        "example/assets/audio/sample-OPUS.opus",
    };
    testDecode(kAssets, sizeof(kAssets) / sizeof(kAssets[0]));
    std::printf("an MP3 with a long tag (artwork)\n");
    const std::string tagged = withLongTag("example/assets/audio/8_bit_mentality.mp3", 300 * 1024);
    const char *const taggedFiles[] = {tagged.c_str()};
    testDecode(taggedFiles, 1);
    std::printf("loops: a voice back at its start reads nothing from the file\n");
    // Its own tag (its artwork) is about 100 KB.
    testLoops("example/assets/audio/8_bit_mentality.mp3", 64 * 1024);
    testLoops(tagged, 300 * 1024);
    waitForReaders("loops");
    std::printf("a trailing tag: a voice's decoder doesn't read it\n");
    testTrailingTags("example/assets/audio/8_bit_mentality.mp3");
    testTrailingTags("example/assets/audio/sample-FLAC.flac");
    waitForReaders("trailing tags");

    testMixerLoops("example/assets/audio/sample-FLAC.flac", 1);
    testMixerLoops("example/assets/audio/sample-WAV.wav", 0);
    testMixerSeeks("example/assets/audio/8_bit_mentality.mp3");
    testRenderAhead("example/assets/audio/sample-FLAC.flac", "example/assets/audio/explosion.mp3");
    testGrowingVoice("example/assets/audio/sample-FLAC.flac");
    testGrownBeforePlay("example/assets/audio/sample-FLAC.flac");
    testVoiceEnds("example/assets/audio/sample-FLAC.flac");
    testDeleteAfterStop("example/assets/audio/sample-FLAC.flac");
    testNoReaderInMemory("example/assets/audio/sample-FLAC.flac");

    // Longer files the run script made, if any (FLACs of big frames and of
    // a high rate, MP3s with and without a frame count, an Opus file of full
    // pages).
    if (argc > 1) {
        testDecode((const char *const *)argv + 1, (size_t)(argc - 1));
        for (int i = 1; i < argc; ++i) {
            testLoops(argv[i], 0);
            testTrailingTags(argv[i]);
        }
        waitForReaders("the run script's files");
    }

    std::error_code error;
    fs::remove_all(gDir, error);

    if (gFailures) {
        std::printf("%d of %d assertions failed.\n", gFailures, gAssertions);
        return 1;
    }
    std::printf("All %d assertions passed.\n", gAssertions);
    return 0;
}
