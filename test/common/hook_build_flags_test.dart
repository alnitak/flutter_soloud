// The compiler options of the build hook must keep the arithmetic that the
// native code is written for. With the options that let the compiler assume
// that there are no NaN, or reorder sums, its NaN checks disappear, and so
// does the rounding of soloud_simd::fast_exp2() (`(x + c) - c`).
@TestOn('vm')
library;

import 'dart:io';

import 'package:test/test.dart';

void main() {
  const breaking = [
    '/fp:fast',
    '-Ofast',
    '-ffast-math',
    '-ffinite-math-only',
    '-fassociative-math',
    '-funsafe-math-optimizations',
  ];

  for (final path in ['hook/build.dart', 'web/compile_wasm.sh']) {
    test('$path has no option that breaks the arithmetic', () {
      final code = File(path)
          .readAsLinesSync()
          .where((line) => !RegExp(r'^\s*(//|#)').hasMatch(line))
          .join('\n');
      expect([
        for (final option in breaking)
          if (code.contains(option)) option,
      ], isEmpty);
    });
  }

  // Nobody would notice otherwise: the options of the plugin and those of the
  // native tests are written in different places.
  test('the native tests on Windows have the options of the plugin', () {
    final options = RegExp('/fp:[a-z]+')
        .allMatches(
          File('hook/build.dart')
              .readAsLinesSync()
              .where((line) => !line.trimLeft().startsWith('//'))
              .join('\n'),
        )
        .map((m) => m.group(0))
        .toSet();
    expect(options, isNotEmpty);
    for (final path in [
      'test/CMakeLists.txt',
      'test/support/native_build.ps1',
      'test/windows/msvc_build_test.ps1',
      'test/common/native_bench/CMakeLists.txt',
    ]) {
      final text = File(path).readAsStringSync();
      for (final option in options) {
        expect(text, contains(option), reason: path);
      }
    }
  });
}
