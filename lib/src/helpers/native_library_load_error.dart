import 'package:flutter/foundation.dart';

/// The Xiph library names, lower case, as they appear in the loader's
/// message when one of them is missing (`libogg.so.0`, `libvorbis.0.dylib`,
/// `libFLAC.so.12`, ...).
const _xiphLibNames = ['libogg', 'libvorbis', 'libopus', 'libflac'];

/// Returns the diagnostic to log when [error], thrown by the first call into
/// the native library, is a failure to load that library on [platform], or
/// null when it is some other error.
///
/// The message always carries the loader's own error, which names the
/// missing library on Linux, macOS and Android. On Windows it only gives an
/// error code, so the likely causes of that code are listed. The Xiph system
/// libraries are named as the cause only when the loader names one of them
/// (or, on Windows, among the other causes, for apps that set
/// `windows_use_system_libs: true`): the default build bundles the prebuilt
/// ones, and `no_xiph_libs: true` links none.
@internal
String? nativeLibraryLoadErrorMessage(Object error, TargetPlatform platform) {
  final text = error.toString();
  final msg = text.toLowerCase();
  final isLoadFailure =
      msg.contains('failed to load dynamic library') ||
      msg.contains('cannot open shared object') ||
      msg.contains('library not loaded') ||
      msg.contains('image not found') ||
      msg.contains('dlopen failed');
  if (!isLoadFailure) return null;

  final platformName = switch (platform) {
    TargetPlatform.android => 'Android',
    TargetPlatform.iOS => 'iOS',
    TargetPlatform.linux => 'Linux',
    TargetPlatform.macOS => 'macOS',
    TargetPlatform.windows => 'Windows',
    TargetPlatform.fuchsia => 'Fuchsia',
  };

  final buffer = StringBuffer()
    ..writeln(
      '\n[flutter_soloud] ERROR: the flutter_soloud native library could not '
      'be loaded on $platformName.',
    )
    ..writeln('The loader reported: $text\n');

  if (platform == TargetPlatform.windows) {
    final codeText = RegExp(r'error code:?\s*(\d+)').firstMatch(msg)?.group(1);
    final code = codeText == null ? null : int.tryParse(codeText);
    switch (code) {
      case 126:
        buffer.writeln(
          'Error 126: a DLL that flutter_soloud_plugin.dll depends on was not '
          'found. Usually one of:\n'
          '  - the Visual C++ runtime (msvcp140.dll, vcruntime140.dll, '
          'vcruntime140_1.dll): install the latest Visual C++ Redistributable '
          'or ship these DLLs next to the executable;\n'
          '  - Media Foundation (mfplat.dll, mfreadwrite.dll), missing on the '
          'Windows N and KN editions until the Media Feature Pack is '
          'installed;\n'
          '  - only with `windows_use_system_libs: true` in pubspec.yaml: the '
          'Xiph DLLs (ogg, vorbis, vorbisfile, vorbisenc, opus, FLAC), which '
          'must then be in PATH or next to the executable. Remove that option '
          'to bundle the prebuilt ones, or install them with vcpkg:\n'
          '      vcpkg install libogg:x64-windows libvorbis:x64-windows '
          'opus:x64-windows flac:x64-windows\n',
        );
      case 127:
        buffer.writeln(
          'Error 127: a DLL that flutter_soloud_plugin.dll depends on lacks a '
          'function it needs. Usually the Visual C++ runtime that is loaded '
          '(msvcp140.dll next to the executable, or in System32) is older '
          'than the Visual Studio that built the app: install the latest '
          'Visual C++ Redistributable, or ship the runtime DLLs of that '
          'Visual Studio next to the executable.\n',
        );
      case 193:
        buffer.writeln(
          'Error 193: the DLL was built for another architecture than the '
          'running app (x64 / arm64).\n',
        );
      default:
        break;
    }
    buffer.writeln(
      'To see which DLL is missing, run `dumpbin /dependents '
      'flutter_soloud_plugin.dll` in a Visual Studio developer prompt, or '
      'open the DLL in Dependencies (https://github.com/lucasg/Dependencies).',
    );
  } else if (_xiphLibNames.any(msg.contains)) {
    final osKey = switch (platform) {
      TargetPlatform.linux => 'linux',
      TargetPlatform.macOS => 'macos',
      _ => null,
    };
    buffer.writeln(
      'A Xiph library (Ogg, Vorbis, Opus, FLAC) is missing. This happens '
      'when the app links the system ones'
      '${osKey != null ? ' (`${osKey}_use_system_libs: true` in '
                'pubspec.yaml)' : ''} and they are not installed.',
    );
    switch (platform) {
      case TargetPlatform.linux:
        buffer.writeln(
          'To install them:\n'
          '  - Debian / Ubuntu / Raspberry Pi OS:\n'
          '      sudo apt update && sudo apt install libogg0 libvorbis0a '
          'libvorbisfile3 libvorbisenc2 libopus0 libflac12\n'
          '  - Arch Linux / Manjaro:\n'
          '      sudo pacman -S libogg libvorbis opus flac\n'
          '  - Fedora / RHEL:\n'
          '      sudo dnf install libogg libvorbis opus flac',
        );
      case TargetPlatform.macOS:
        buffer.writeln(
          'To install them (Homebrew):\n'
          '  brew install libogg libvorbis opus flac',
        );
      case TargetPlatform.android:
      case TargetPlatform.fuchsia:
      case TargetPlatform.iOS:
      case TargetPlatform.windows:
        break;
    }
    buffer.writeln(
      'Alternatively, remove `<platform>_use_system_libs: true` from '
      'pubspec.yaml to bundle the prebuilt Xiph libraries, or set '
      '`no_xiph_libs: true` if the app does not need Ogg, Opus or FLAC.',
    );
  }

  return buffer.toString();
}
