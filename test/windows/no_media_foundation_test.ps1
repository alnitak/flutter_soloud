# The plugin on Windows without Media Foundation, as on the N editions of
# Windows 10 and 11 until the Media Feature Pack is installed (issue #639):
# the sources that use Media Foundation must not import mfplat.dll or
# mfreadwrite.dll (a DLL that does is not loaded at all there), and without
# it M4A/MP4, AAC and AC-3 loads fail as "format not supported" while the
# stream decoder does not initialize. Builds and runs
# test\windows\no_media_foundation_test.cpp, which hides Media Foundation by
# itself, so this runs on any edition of Windows. It links neither
# mfplat.lib nor mfreadwrite.lib.
#
#   powershell -ExecutionPolicy Bypass -File test\windows\no_media_foundation_test.ps1 [-Asan]
#
# Platform: Windows 10/11 x64/arm64. Needs: Visual Studio or Build Tools with
# the C++ workload; prints SKIPPED without it. No fixtures, no audio device.
#   -Asan  build with /fsanitize=address.
# Verification: Windows 11 ARM64 (a virtual machine), MSVC 19.44. Also
# cross-compiled with mingw-w64 and run under Wine
# (test/docker/windows_native.sh), where Wine's Media Foundation DLLs are
# disabled too (--really-missing).

param([switch]$Asan)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\support\native_build.ps1')
$RepoRoot = Get-RepoRoot
Set-Location $RepoRoot

if (-not (Initialize-Msvc)) { Skip 'MSVC (cl.exe) not found; install Visual Studio Build Tools with the C++ workload' }

$exe = Join-Path ([IO.Path]::GetTempPath()) ($(if ($Asan) { 'no_media_foundation_test_asan.exe' } else { 'no_media_foundation_test.exe' }))
Invoke-NativeBuild -Out $exe -Asan:$Asan `
    -Includes @('src', 'src\native_decoder', 'src\audiobuffer') `
    -Sources @(
        'test\windows\no_media_foundation_test.cpp',
        'src\audiobuffer\aac_stream_decoder.cpp',
        'src\audiobuffer\aac_stream_decoder_windows.cpp',
        'src\native_decoder\os_decoder_windows.cpp',
        'src\native_stream\m4a_gapless.cpp',
        'src\audiobuffer\m4a_metadata.cpp') `
    -Libs @('mfuuid.lib', 'shlwapi.lib', 'ole32.lib', 'uuid.lib')

& $exe
exit $LASTEXITCODE
