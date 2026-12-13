# The COM state of the threads that drive the engine on Windows: initEngine(),
# dispose(), changeDevice() and stopAudioDevice() / startAudioDevice() must
# leave the calling thread's COM as they found it, whether it is an MTA
# thread, an OLE STA thread (as Flutter's platform thread) or a thread with no
# COM. Builds test\windows\com_apartment_test.cpp against the whole plugin
# (Get-PluginSources in test\support\native_build.ps1).
#
#   powershell -ExecutionPolicy Bypass -File test\windows\com_apartment_test.ps1 [-Asan]
#
# Platform: Windows 10/11 x64/arm64. Needs: Visual Studio or Build Tools with
# the C++ workload (SKIPPED without it) and an audio output device (SKIPPED
# without one). No assets.
#   -Asan  build with /fsanitize=address.
# Verification: Windows 11 x64, MSVC 19.44, Realtek and HDMI outputs.

param([switch]$Asan)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '..\support\native_build.ps1')
$RepoRoot = Get-RepoRoot
Set-Location $RepoRoot

if (-not (Initialize-Msvc)) { Skip 'MSVC (cl.exe) not found; install Visual Studio Build Tools with the C++ workload' }

$exe = Join-Path ([IO.Path]::GetTempPath()) ($(if ($Asan) { 'com_apartment_test_asan.exe' } else { 'com_apartment_test.exe' }))
Invoke-NativeBuild -Out $exe -Asan:$Asan `
    -Defines (Get-PluginDefines) -Includes (Get-PluginIncludes) `
    -Sources (@('test\windows\com_apartment_test.cpp') + (Get-PluginSources)) `
    -Libs (Get-PluginLibs)

& $exe
exit $LASTEXITCODE
