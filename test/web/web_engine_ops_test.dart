// Browser tests of what the web bindings do while an engine op is suspended,
// against a stand-in for the module (Module_soloud) whose ASYNCIFY calls
// stay suspended until the test resumes them. Run with:
//
//   flutter test --platform chrome test/web/web_engine_ops_test.dart
@TestOn('browser')
library;

import 'dart:js_interop';
import 'dart:js_interop_unsafe';

import 'package:flutter_soloud/src/bindings/bindings_player_web.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_test/flutter_test.dart';

/// `ccall` (the build with ASYNCIFY) returns a promise that `resume()`
/// settles with 0. `_disposeAllSound` and `_dispose` count their calls.
const _standIn = '''
(function () {
  let resolveCall = null;
  const m = {
    disposeAlls: 0,
    disposes: 0,
    ccall: function () {
      return new Promise(function (resolve) { resolveCall = resolve; });
    },
    resume: function () { resolveCall(0); },
    _disposeAllSound: function () { m.disposeAlls++; },
    _dispose: function () { m.disposes++; },
  };
  globalThis.Module_soloud = m;
  self.flutter_soloud_has_asyncify = true;
})();
''';

JSObject get _module => globalContext['Module_soloud']! as JSObject;

int _count(String name) => (_module[name]! as JSNumber).toDartInt;

void main() {
  setUp(() {
    globalContext.callMethod<JSAny?>('eval'.toJS, _standIn.toJS);
  });

  /// A [FlutterSoLoudWeb] with a changeDevice() suspended in the module.
  Future<(FlutterSoLoudWeb, Future<PlayerErrors>)> suspendedChange() async {
    final web = FlutterSoLoudWeb();
    final change = Future.value(web.changeDevice(1));
    // Lets the queued op start and reach the module.
    await Future<void>.delayed(Duration.zero);
    return (web, change);
  }

  test('disposeAllSound() disposes at once during a changeDevice()', () async {
    final (web, change) = await suspendedChange();

    web.disposeAllSound();
    expect(_count('disposeAlls'), 1, reason: 'the disposal waited');

    _module.callMethod<JSAny?>('resume'.toJS);
    expect(await change, PlayerErrors.noError);
    await Future<void>.delayed(Duration.zero);
    expect(_count('disposeAlls'), 1, reason: 'it ran again after the swap');
  });

  test('deinit() waits for a changeDevice() to finish', () async {
    final (web, change) = await suspendedChange();

    web.deinit();
    expect(_count('disposes'), 0, reason: 'the teardown ran mid-swap');

    _module.callMethod<JSAny?>('resume'.toJS);
    await change;
    await Future<void>.delayed(Duration.zero);
    expect(_count('disposes'), 1);
  });
}
