// The plugin on Windows without Media Foundation: the N editions of Windows
// 10 and 11 have none until the Media Feature Pack is installed (issue #639).
//
// 1. This executable holds the two sources that use Media Foundation
//    (os_decoder_windows.cpp, aac_stream_decoder_windows.cpp) and must not
//    import mfplat.dll or mfreadwrite.dll: Windows does not load a module
//    whose imports are missing, so the plugin DLL did not load at all on an
//    N edition and nothing played, also Ogg, MP3, WAV and FLAC.
// 2. Without Media Foundation, M4A/MP4, AAC and AC-3 loads fail with
//    formatNotSupported and a message that names the cause, and the stream
//    decoder does not initialize. Nothing crashes.
//
// Media Foundation is hidden with mediaFoundationHiddenForTesting(), so this
// runs on any Windows. With --really-missing it is not hidden and the system
// must have none: an N edition, or Wine with
// WINEDLLOVERRIDES="mfplat,mfreadwrite=" (test/docker/windows_native.sh).
//
// Built and run by test/windows/no_media_foundation_test.ps1.
//
//   no_media_foundation_test.exe [--really-missing]

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "../../src/audiobuffer/aac_stream_decoder.h"
#include "../../src/native_decoder/media_foundation_windows.h"
#include "../../src/native_decoder/native_audio_decoder.h"

#include <windows.h>

#include <cctype>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int gChecks = 0;
int gFailures = 0;

#define EXPECT(condition, ...) do { \
    ++gChecks; \
    if (!(condition)) { \
        ++gFailures; \
        std::printf("  FAIL [%s:%d] ", __FILE__, __LINE__); \
        std::printf(__VA_ARGS__); \
        std::printf("\n"); \
    } \
} while (0)

std::string lower(std::string text) {
    for (char &c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

/// The DLLs in the import table of this executable, in lower case. Windows
/// loads every one of them before the first instruction runs.
std::vector<std::string> importedDlls() {
    std::vector<std::string> names;
    const BYTE *base = reinterpret_cast<const BYTE *>(GetModuleHandleW(nullptr));
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS *>(base + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY &directory =
        nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (directory.VirtualAddress == 0) return names;
    const auto *descriptor =
        reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR *>(base + directory.VirtualAddress);
    for (; descriptor->Name != 0; ++descriptor) {
        names.push_back(lower(reinterpret_cast<const char *>(base + descriptor->Name)));
    }
    return names;
}

bool contains(const std::vector<std::string> &names, const char *name) {
    for (const std::string &n : names) {
        if (n == name) return true;
    }
    return false;
}

// The first bytes of an M4A file, an ADTS AAC stream and an AC-3 stream:
// enough for the decoder to tell the format.
std::vector<unsigned char> m4aHeader() {
    std::vector<unsigned char> bytes = {0, 0, 0, 0x20, 'f', 't', 'y', 'p', 'M', '4', 'A', ' '};
    bytes.resize(64, 0);
    return bytes;
}

std::vector<unsigned char> adtsHeader() {
    // AAC-LC, 44.1 kHz, stereo, a frame of 64 bytes.
    std::vector<unsigned char> bytes = {0xFF, 0xF1, 0x50, 0x80, 0x08, 0x1F, 0xFC};
    bytes.resize(64, 0);
    return bytes;
}

std::vector<unsigned char> ac3Header() {
    // Syncword, CRC, 48 kHz, bsid 8.
    std::vector<unsigned char> bytes = {0x0B, 0x77, 0, 0, 0x00, 0x40};
    bytes.resize(64, 0);
    return bytes;
}

void expectNotSupported(const char *what, DecodedAudioData result) {
    EXPECT(!result.success, "%s: decoded without Media Foundation", what);
    EXPECT(result.formatNotSupported, "%s: not reported as a format that is not supported (%s)",
           what, result.errorMessage.c_str());
    EXPECT(result.errorMessage.find("Media Foundation") != std::string::npos,
           "%s: the message does not name Media Foundation: %s", what,
           result.errorMessage.c_str());
    EXPECT(result.samples == nullptr, "%s: samples returned", what);
    result.freeSamples();
}

void testNoStaticImport() {
    std::printf("Test: the executable does not import Media Foundation\n");
    const std::vector<std::string> names = importedDlls();
    // The table was read: every executable imports kernel32.
    EXPECT(contains(names, "kernel32.dll"), "kernel32.dll is not in the import table (%u DLLs)",
           static_cast<unsigned>(names.size()));
    EXPECT(!contains(names, "mfplat.dll"), "mfplat.dll is imported at load time");
    EXPECT(!contains(names, "mfreadwrite.dll"), "mfreadwrite.dll is imported at load time");
    EXPECT(!contains(names, "mf.dll"), "mf.dll is imported at load time");
}

void testLoadsFailCleanly(const std::string &tempDir) {
    std::printf("Test: without Media Foundation the loads fail as not supported\n");
    EXPECT(mediaFoundation() == nullptr, "Media Foundation is available");

    const std::vector<unsigned char> m4a = m4aHeader();
    const std::vector<unsigned char> adts = adtsHeader();
    const std::vector<unsigned char> ac3 = ac3Header();
    expectNotSupported("decodeMemory(M4A)", NativeAudioDecoder::decodeMemory(m4a.data(), m4a.size()));
    expectNotSupported("decodeMemory(AAC)", NativeAudioDecoder::decodeMemory(adts.data(), adts.size()));
    expectNotSupported("decodeMemory(AC-3)", NativeAudioDecoder::decodeMemory(ac3.data(), ac3.size()));

    const std::string path = tempDir + "no_media_foundation_test.m4a";
    FILE *file = std::fopen(path.c_str(), "wb");
    EXPECT(file != nullptr, "cannot write %s", path.c_str());
    if (file != nullptr) {
        std::fwrite(m4a.data(), 1, m4a.size(), file);
        std::fclose(file);
        expectNotSupported("decodeFile(M4A)", NativeAudioDecoder::decodeFile(path.c_str()));
        std::remove(path.c_str());
    }
}

void testStreamDecoderDoesNotInitialize() {
    std::printf("Test: without Media Foundation the stream decoder does not initialize\n");
    for (DetectedType type : {DetectedType::BUFFER_AAC, DetectedType::BUFFER_AC3,
                              DetectedType::BUFFER_EAC3}) {
        AACDecoderWrapper decoder(type);
        EXPECT(!decoder.initializeDecoder(44100, 2), "the decoder of type %d initialized",
               static_cast<int>(type));
        // And again: a failed initialization leaves nothing behind.
        EXPECT(!decoder.initializeDecoder(44100, 2), "the decoder of type %d initialized the second time",
               static_cast<int>(type));
    }
}

} // namespace

int main(int argc, char **argv) {
    const bool reallyMissing = argc > 1 && std::strcmp(argv[1], "--really-missing") == 0;
    if (reallyMissing) {
        const HMODULE module = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (module != nullptr) {
            std::printf("FAIL: --really-missing, but mfplat.dll loads on this system\n");
            return 1;
        }
        std::printf("Media Foundation is missing on this system\n");
    } else {
        mediaFoundationHiddenForTesting() = true;
        std::printf("Media Foundation hidden for the test\n");
    }

    char tempDir[MAX_PATH] = {0};
    if (GetTempPathA(MAX_PATH, tempDir) == 0) std::strcpy(tempDir, ".\\");

    testNoStaticImport();
    testLoadsFailCleanly(tempDir);
    testStreamDecoderDoesNotInitialize();

    std::printf("\n%d checks, %d failures\n", gChecks, gFailures);
    return gFailures == 0 ? 0 : 1;
}
