import 'package:flutter/foundation.dart';
import 'package:flutter_soloud/src/helpers/native_library_load_error.dart';
import 'package:test/test.dart';

/// What the Dart VM throws when the first `@Native` call cannot load the
/// library, as on each platform.
ArgumentError _loadError(String reason) => ArgumentError(
  "Couldn't resolve native function 'isInited' in "
  "'package:flutter_soloud/src/bindings.cpp' : Failed to load dynamic "
  "library 'flutter_soloud_plugin.dll': $reason",
);

void main() {
  group('nativeLibraryLoadErrorMessage', () {
    test('ignores errors that are not a failure to load the library', () {
      expect(
        nativeLibraryLoadErrorMessage(
          StateError('something else'),
          TargetPlatform.windows,
        ),
        isNull,
      );
    });

    // Issue #630: with `no_xiph_libs: true` the message said the app had set
    // `<platform>_use_system_libs: true` and hid the loader's error.
    test('Windows 126: keeps the loader error, does not blame system libs '
        'as the only cause', () {
      final error = _loadError(
        'The specified module could not be found.\r\n (error code: 126)',
      );
      final message = nativeLibraryLoadErrorMessage(
        error,
        TargetPlatform.windows,
      )!;
      expect(message, contains('The specified module could not be found.'));
      expect(message, contains('error code: 126'));
      expect(message, isNot(contains('This typically occurs when')));
      expect(message, contains('msvcp140.dll'));
      // Issue #639: the DLL no longer depends on Media Foundation.
      expect(message, isNot(contains('mfplat.dll')));
      expect(message, contains('only with `windows_use_system_libs: true`'));
      expect(message, contains('dumpbin /dependents'));
    });

    test('Windows 127 points at an older Visual C++ runtime', () {
      final message = nativeLibraryLoadErrorMessage(
        _loadError(
          'The specified procedure could not be found.\r\n (error code: 127)',
        ),
        TargetPlatform.windows,
      )!;
      expect(message, contains('Error 127'));
      expect(message, contains('Visual C++ Redistributable'));
      expect(message, isNot(contains('vcpkg install')));
    });

    test('Windows, localized text: the error code still selects the hint', () {
      final message = nativeLibraryLoadErrorMessage(
        _loadError(
          'Impossibile trovare il modulo specificato.\r\n (error code: 126)',
        ),
        TargetPlatform.windows,
      )!;
      expect(message, contains('Error 126'));
    });

    test('Linux: names the Xiph libs only when the loader names one', () {
      final missingOgg = nativeLibraryLoadErrorMessage(
        _loadError(
          'libogg.so.0: cannot open shared object file: No such file or '
          'directory',
        ),
        TargetPlatform.linux,
      )!;
      expect(missingOgg, contains('linux_use_system_libs: true'));
      expect(missingOgg, contains('sudo apt'));

      final missingOther = nativeLibraryLoadErrorMessage(
        _loadError(
          'libasound.so.2: cannot open shared object file: No such file or '
          'directory',
        ),
        TargetPlatform.linux,
      )!;
      expect(missingOther, contains('libasound.so.2'));
      expect(missingOther, isNot(contains('use_system_libs')));
    });

    test('macOS: a missing Homebrew libvorbis gets the brew hint', () {
      final message = nativeLibraryLoadErrorMessage(
        _loadError(
          'dlopen(flutter_soloud_plugin.framework, 0x0001): Library not '
          'loaded: /opt/homebrew/opt/libvorbis/lib/libvorbis.0.dylib',
        ),
        TargetPlatform.macOS,
      )!;
      expect(message, contains('macos_use_system_libs: true'));
      expect(message, contains('brew install'));
    });
  });
}
