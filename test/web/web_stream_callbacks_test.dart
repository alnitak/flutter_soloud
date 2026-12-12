// Browser tests of when the web bindings run a stream's callbacks, against
// a stand-in for the module (Module_soloud). Run with:
//
//   flutter test --platform chrome test/web/web_stream_callbacks_test.dart
@TestOn('browser')
library;

import 'dart:js_interop';
import 'dart:js_interop_unsafe';

import 'package:flutter_soloud/src/bindings/bindings_player_web.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:flutter_test/flutter_test.dart';

/// Enough of the module for a pull stream and a teardown: an allocator
/// that never reuses memory, a pull stream that always gets the hash 7, a
/// teardown that counts its calls and, as the module's does, moves the
/// engine session counter on, and a disposal of a sound.
const _standIn = '''
(function () {
  const heap = new ArrayBuffer(1 << 16);
  const HEAP32 = new Int32Array(heap);
  let next = 16;
  const m = {
    HEAPU8: new Uint8Array(heap),
    disposes: 0,
    _malloc: function (n) {
      const p = next;
      next += (n + 15) & ~15;
      return p;
    },
    _free: function (p) {},
    getValue: function (p, type) { return HEAP32[p >> 2]; },
    _setPullBufferStream: function (hashPtr) {
      HEAP32[hashPtr >> 2] = 7;
      return 0;
    },
    generation: 0,
    _dispose: function () { m.disposes++; m.generation++; },
    _getEngineGeneration: function () { return m.generation; },
    _disposeSound: function (hash) {},
  };
  globalThis.Module_soloud = m;
})();
''';

/// Calls the stream callback [name] as the module does, from JS.
void _raise(String name, List<JSAny> args) {
  globalContext.callMethodVarArgs<JSAny?>(name.toJS, args);
}

int _moduleInt(String name) =>
    ((globalContext['Module_soloud']! as JSObject)[name]! as JSNumber)
        .toDartInt;

int get _disposes => _moduleInt('disposes');

int get _generation => _moduleInt('generation');

void main() {
  setUp(() {
    globalContext.callMethod<JSAny?>('eval'.toJS, _standIn.toJS);
  });

  /// A pull stream whose callbacks write what they get to [calls].
  /// [onDuration] runs after the duration is written.
  FlutterSoLoudWeb pullStream(
    List<String> calls, {
    void Function()? onDuration,
  }) {
    final web = FlutterSoLoudWeb();
    final ret = web.setPullBufferStream(
      1 << 16,
      0.5,
      44100,
      2,
      BufferType.auto.value,
      1 << 20,
      (isBuffering, handle, time) => calls.add('buffering $isBuffering'),
      null,
      (offset) => calls.add('more data $offset'),
      (duration) {
        calls.add('duration $duration');
        onDuration?.call();
      },
    );
    expect(ret.error, PlayerErrors.noError);
    expect(ret.soundHash.hash, 7);
    return web;
  }

  /// What one delivery raises: the duration, a request for more data and
  /// the start of buffering, in that order.
  void deliver() {
    _raise('dartOnAudioDurationCallback_7', [12.5.toJS]);
    _raise('dartOnMoreDataIsNeededCallback_7', [4096.toJS]);
    _raise('dartOnBufferingCallback_7', [true.toJS, 1.toJS, 0.5.toJS]);
  }

  test(
    "a stream's callbacks run after the call that raised them, in order",
    () async {
      final calls = <String>[];
      pullStream(calls);
      await Future<void>.delayed(Duration.zero);
      expect(calls, ['more data 0'], reason: 'the first request');
      calls.clear();

      deliver();
      expect(calls, isEmpty, reason: 'they ran inside the call');
      await Future<void>.delayed(Duration.zero);
      expect(calls, ['duration 12.5', 'more data 4096', 'buffering true']);
    },
  );

  test(
    'the callbacks queued behind one that deinitializes are dropped',
    () async {
      final calls = <String>[];
      late final FlutterSoLoudWeb web;
      web = pullStream(calls, onDuration: () => web.deinit());
      await Future<void>.delayed(Duration.zero);
      calls.clear();

      deliver();
      await Future<void>.delayed(Duration.zero);
      expect(_disposes, 1);
      expect(calls, [
        'duration 12.5',
      ], reason: 'the request and the buffering were of the engine it ended');
    },
  );

  test('a callback queued before a deinit is dropped', () async {
    final calls = <String>[];
    final web = pullStream(calls);
    deliver();
    web.deinit();
    await Future<void>.delayed(Duration.zero);
    expect(_disposes, 1);
    expect(calls, isEmpty);
  });

  test(
    'a callback posted by an engine that has gone since is dropped',
    () async {
      // Posted from the AudioWorklet thread by the first engine, delivered
      // after a new engine has set up a stream with the same hash.
      final calls = <String>[];
      final web = pullStream(<String>[]);
      final posted = _generation;
      web.deinit();
      pullStream(calls);
      await Future<void>.delayed(Duration.zero);
      calls.clear();

      _raise('dartOnAudioDurationCallback_7', [12.5.toJS, posted.toJS]);
      _raise('dartOnMoreDataIsNeededCallback_7', [4096.toJS, posted.toJS]);
      _raise('dartOnBufferingCallback_7', [
        true.toJS,
        1.toJS,
        0.5.toJS,
        posted.toJS,
      ]);
      await Future<void>.delayed(Duration.zero);
      expect(
        calls,
        isEmpty,
        reason: "the old engine's requests reached the new",
      );

      _raise('dartOnMoreDataIsNeededCallback_7', [4096.toJS, _generation.toJS]);
      await Future<void>.delayed(Duration.zero);
      expect(calls, ['more data 4096'], reason: "the new engine's own request");
    },
  );

  test(
    'the callbacks queued behind one that disposes the source are dropped',
    () async {
      final calls = <String>[];
      late final FlutterSoLoudWeb web;
      web = pullStream(
        calls,
        onDuration: () => web.disposeSound(SoundHash.fromValue(7)),
      );
      await Future<void>.delayed(Duration.zero);
      calls.clear();

      deliver();
      await Future<void>.delayed(Duration.zero);
      expect(calls, [
        'duration 12.5',
      ], reason: 'the request and the buffering were of the source disposed');
    },
  );
}
