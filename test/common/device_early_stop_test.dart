// The output device stopped while it is still starting, right after init() or
// right after the play that has started it: a sound played later is heard.
//
// In Chrome an AudioContext that is suspended while it starts can say that it
// runs, and nothing could resume it anymore: the device counted as started,
// but no sound was ever heard again.
@Tags(['device'])
library;

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/sounds.dart';

const _ms = Duration(milliseconds: 1);

void main() {
  prepareEngineHost();
  final soloud = SoLoud.instance;
  tearDown(deinitTestEngine);

  /// Whether every voice comes to its end, which takes a running device.
  Future<void> expectHeard(String reason) async => expect(
    await waitUntil(() => soloud.getActiveVoiceCount() == 0),
    isTrue,
    reason: reason,
  );

  // The start takes some milliseconds, so the stop does not always find it
  // pending: hence the rounds, and the different waits.
  const rounds = 12;

  test('a stop right after init', () async {
    for (var i = 0; i < rounds; i++) {
      await initTestEngine();
      final sound = await loadSine(duration: _ms * 20);
      await soloud.stopAudioDevice();
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      await Future<void>.delayed(_ms * (i % 4 * 5));
      soloud.play(sound);
      await expectHeard('round $i');
      soloud.deinit();
    }
  });

  test('a stop right after the play that starts the device', () async {
    await initTestEngine();
    final sound = await loadSine(duration: _ms * 20);
    await Future<void>.delayed(_ms * 100);
    for (var i = 0; i < rounds; i++) {
      await soloud.stopAudioDevice();
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      soloud.play(sound);
      await Future<void>.delayed(_ms * (i % 3 * 3));
      await soloud.stopAudioDevice(force: true);
      expect(soloud.getAudioDeviceState(), AudioDeviceState.stopped);
      await Future<void>.delayed(_ms * (i % 4 * 5));
      soloud.play(sound);
      await expectHeard('round $i');
    }
  });
}
