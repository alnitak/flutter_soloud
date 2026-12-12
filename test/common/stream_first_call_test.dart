// The first setBufferStream / setPullBufferStream of a process with an
// `onMetadata` must not block (#650). In debug mode Dart compiles what a
// native callback needs the first time it is made, and for one that takes the
// metadata struct (about 100 KB) by value it took more than 2 seconds, again
// after each hot restart. The native side passes a pointer instead.
//
// Only the first call of a process shows it: keep this the only test here.
@TestOn('vm')
@Tags(['device'])
library;

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/sounds.dart';

void main() {
  prepareEngineHost();

  test('the first stream with onMetadata is set up at once', () async {
    await SoLoud.instance.init();
    addTearDown(SoLoud.instance.deinit);

    final watch = Stopwatch()..start();
    SoLoud.instance.setPullBufferStream(
      audioSizeBytes: 1024 * 1024,
      onBuffering: (_, _, _) {},
      onMetadata: (_) {},
      onMoreDataIsNeeded: (_) {},
      onAudioDuration: (_) {},
    );
    // A few milliseconds with the pointer.
    expect(watch.elapsedMilliseconds, lessThan(500));
  });
}
