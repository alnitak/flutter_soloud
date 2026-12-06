// On the web, deinit() a few milliseconds after init() left an unhandled
// promise rejection in the console ("Uncaught (in promise) InvalidStateError:
// AudioContext is closed."). miniaudio starts its device with
// AudioContext.resume() and drops the promise; closing the context while that
// resume is pending rejects it, and nothing handled the rejection.
//
// Seen with the single-threaded build, whose teardown closes the context. The
// multi-threaded build only suspends it, so this passes there either way.
@TestOn('browser')
@Tags(['device'])
library;

import 'dart:js_interop';

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';
import 'package:web/web.dart' as web;

import '../support/sounds.dart';

void main() {
  prepareEngineHost();
  final soloud = SoLoud.instance;
  tearDown(deinitTestEngine);

  test(
    'deinit right after init leaves no unhandled promise rejection',
    () async {
      final rejections = <String>[];
      final listener = ((web.PromiseRejectionEvent event) {
        rejections.add('${event.reason}');
      }).toJS;
      web.window.addEventListener('unhandledrejection', listener);
      addTearDown(
        () => web.window.removeEventListener('unhandledrejection', listener),
      );

      for (var i = 0; i < 5; i++) {
        await soloud.init().timeout(const Duration(seconds: 10));
        soloud.deinit();
      }
      // The browser reports a rejection after the task that left it
      // unhandled.
      await Future<void>.delayed(const Duration(milliseconds: 300));
      expect(rejections, isEmpty);
    },
  );
}
