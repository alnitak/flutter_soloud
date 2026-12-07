#ifndef MEDIA_FOUNDATION_WINDOWS_H
#define MEDIA_FOUNDATION_WINDOWS_H

#if defined(_WIN32) || defined(_WIN64)

// Media Foundation, loaded when it is first used.
//
// The N editions of Windows 10 and 11 have no Media Foundation until the
// Media Feature Pack is installed. A plugin DLL that imports mfplat.dll or
// mfreadwrite.dll does not load there at all, so nothing plays, also the
// formats that never touch Media Foundation (Ogg, MP3, WAV, FLAC). The plugin
// therefore must not link the two import libraries: every Media Foundation
// function goes through mediaFoundation(), and where it returns nullptr only
// M4A/MP4, AAC, AC-3 and E-AC-3 are not supported, as on Linux without
// FFmpeg. The GUIDs come from mfuuid, a static library.

#include <windows.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>

struct MediaFoundation {
    // mfplat.dll
    HRESULT (WINAPI *Startup)(ULONG version, DWORD flags);
    HRESULT (WINAPI *Shutdown)();
    HRESULT (WINAPI *CreateMediaType)(IMFMediaType **type);
    HRESULT (WINAPI *CreateMemoryBuffer)(DWORD maxLength, IMFMediaBuffer **buffer);
    HRESULT (WINAPI *CreateSample)(IMFSample **sample);
    HRESULT (WINAPI *TEnumEx)(GUID category, UINT32 flags,
                              const MFT_REGISTER_TYPE_INFO *inputType,
                              const MFT_REGISTER_TYPE_INFO *outputType,
                              IMFActivate ***activate, UINT32 *count);
    HRESULT (WINAPI *CreateMFByteStreamOnStream)(IStream *stream, IMFByteStream **byteStream);
    // mfreadwrite.dll
    HRESULT (WINAPI *CreateSourceReaderFromByteStream)(IMFByteStream *byteStream,
                                                      IMFAttributes *attributes,
                                                      IMFSourceReader **reader);
    HRESULT (WINAPI *CreateSourceReaderFromURL)(LPCWSTR url, IMFAttributes *attributes,
                                               IMFSourceReader **reader);
};

/// The error message of a decoder when Media Foundation is missing.
inline const char *mediaFoundationMissingMessage() {
    return "Media Foundation is not available on this system (a Windows N "
           "edition without the Media Feature Pack)";
}

/// For tests: makes mediaFoundation() return nullptr as on a Windows N
/// edition. Set it before the first call of mediaFoundation().
inline bool &mediaFoundationHiddenForTesting() {
    static bool hidden = false;
    return hidden;
}

/// Sets [function] to the export [name] of [module]. False if it has none.
template <typename Function>
bool resolveMediaFoundation(HMODULE module, const char *name, Function &function) {
    function = reinterpret_cast<Function>(
        reinterpret_cast<void *>(GetProcAddress(module, name)));
    return function != nullptr;
}

/// The Media Foundation functions the plugin uses, or nullptr when Media
/// Foundation is not installed. Loads the two DLLs from the system directory
/// on the first call, from any thread, and keeps them for the process's life.
inline const MediaFoundation *mediaFoundation() {
    static const MediaFoundation *const api = []() -> const MediaFoundation * {
        if (mediaFoundationHiddenForTesting()) return nullptr;
        const HMODULE plat =
            LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        const HMODULE readWrite =
            LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (plat == nullptr || readWrite == nullptr) return nullptr;

        static MediaFoundation functions = {};
        bool complete = true;
        complete &= resolveMediaFoundation(plat, "MFStartup", functions.Startup);
        complete &= resolveMediaFoundation(plat, "MFShutdown", functions.Shutdown);
        complete &= resolveMediaFoundation(plat, "MFCreateMediaType", functions.CreateMediaType);
        complete &= resolveMediaFoundation(plat, "MFCreateMemoryBuffer", functions.CreateMemoryBuffer);
        complete &= resolveMediaFoundation(plat, "MFCreateSample", functions.CreateSample);
        complete &= resolveMediaFoundation(plat, "MFTEnumEx", functions.TEnumEx);
        complete &= resolveMediaFoundation(plat, "MFCreateMFByteStreamOnStream",
                                           functions.CreateMFByteStreamOnStream);
        complete &= resolveMediaFoundation(readWrite, "MFCreateSourceReaderFromByteStream",
                                           functions.CreateSourceReaderFromByteStream);
        complete &= resolveMediaFoundation(readWrite, "MFCreateSourceReaderFromURL",
                                           functions.CreateSourceReaderFromURL);
        return complete ? &functions : nullptr;
    }();
    return api;
}

#endif // defined(_WIN32) || defined(_WIN64)

#endif // MEDIA_FOUNDATION_WINDOWS_H
