// Voice handles of a sound and their end-of-playback events, with the real
// engine and a generated sound.
@Tags(['device'])
library;

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/sounds.dart';

void main() {
  setUpEngineTests();

  test('a handle ends with its sound and emits handleIsNoMoreValid', () async {
    final sound = await loadSine(duration: const Duration(milliseconds: 300));
    final events = <SoundEventType>[];
    sound.soundEvents.listen((event) => events.add(event.event));

    final handle = SoLoud.instance.play(sound);
    expect(sound.soundHash.isValid, isTrue);
    expect(sound.handles, [handle]);

    expect(
      await waitUntil(
        () => events.contains(SoundEventType.handleIsNoMoreValid),
      ),
      isTrue,
      reason: 'the end of playback was not reported',
    );
    expect(sound.handles, isEmpty);
    expect(SoLoud.instance.getIsValidVoiceHandle(handle), isFalse);

    await SoLoud.instance.disposeSource(sound);
    expect(
      await waitUntil(() => events.contains(SoundEventType.soundDisposed)),
      isTrue,
    );
  });

  test('a bus voice is valid with no sound loaded', () {
    final bus = SoLoud.instance.createMixingBus();
    final handle = bus.playOnEngine();
    expect(SoLoud.instance.getIsValidVoiceHandle(handle), isTrue);
    bus.dispose();
    expect(SoLoud.instance.getIsValidVoiceHandle(handle), isFalse);
  });

  test('several handles of one sound are tracked and released', () async {
    final sound = await loadSine(duration: const Duration(milliseconds: 300));
    final handles = [for (var i = 0; i < 4; i++) SoLoud.instance.play(sound)];
    expect(handles.toSet(), hasLength(4), reason: 'handles are distinct');
    expect(sound.handles, hasLength(4));
    expect(
      await waitUntil(() => sound.handles.isEmpty),
      isTrue,
      reason: '${sound.handles.length} handles left after the sound ended',
    );
  });

  // getPosition() gives 0 for a handle that has ended: its event carries the
  // position, for a seek bar to stay where the sound ended (#650).
  group('the position of an ended handle', () {
    const second = Duration(seconds: 1);

    Future<StreamSoundEvent> ended(AudioSource sound, SoundHandle handle) =>
        sound.soundEvents
            .firstWhere(
              (e) =>
                  e.event == SoundEventType.handleIsNoMoreValid &&
                  e.handle == handle,
            )
            .timeout(const Duration(seconds: 3));

    Matcher about(Duration expected, {int withinMs = 60}) =>
        predicate<Duration>(
          (d) => (d - expected).inMilliseconds.abs() <= withinMs,
          'within $withinMs ms of $expected',
        );

    test('played to its end: the length of the sound', () async {
      const duration = Duration(milliseconds: 310);
      final sound = await loadSine(duration: duration);
      final handle = SoLoud.instance.play(sound);
      final event = await ended(sound, handle);
      expect(event.position, about(duration, withinMs: 1));
      expect(
        event.position,
        lessThanOrEqualTo(SoLoud.instance.getLength(sound)),
      );
      expect(SoLoud.instance.getPosition(handle), Duration.zero);
    });

    test('stopped: where it was', () async {
      final sound = await loadSine(duration: second * 5);
      final handle = SoLoud.instance.play(sound);
      SoLoud.instance.seek(handle, second * 2).ignore();
      await Future<void>.delayed(const Duration(milliseconds: 200));
      final event = ended(sound, handle);
      final before = SoLoud.instance.getPosition(handle);
      await SoLoud.instance.stop(handle);
      expect(before, greaterThan(second * 2));
      expect((await event).position, about(before));
    });

    test('paused, then stopped: where it was paused', () async {
      final sound = await loadSine(duration: second * 5);
      final handle = SoLoud.instance.play(sound, paused: true);
      SoLoud.instance.seek(handle, second * 3).ignore();
      final event = ended(sound, handle);
      await SoLoud.instance.stop(handle);
      expect((await event).position, about(second * 3, withinMs: 1));
    });

    test('each handle of a sound has its own', () async {
      final sound = await loadSine(duration: second * 5);
      final first = SoLoud.instance.play(sound, paused: true);
      final last = SoLoud.instance.play(sound, paused: true);
      SoLoud.instance.seek(first, second).ignore();
      SoLoud.instance.seek(last, second * 4).ignore();
      final events = Future.wait([ended(sound, first), ended(sound, last)]);
      SoLoud.instance.stopAudioSource(sound);
      expect(
        [for (final e in await events) e.position.inMilliseconds],
        [1000, 4000],
      );
    });

    test('a disposed sound: zero, with no handle', () async {
      final sound = await loadSine();
      final event = sound.soundEvents.firstWhere(
        (e) => e.event == SoundEventType.soundDisposed,
      );
      await SoLoud.instance.disposeSource(sound);
      expect((await event).handle.isError, isTrue);
      expect((await event).position, Duration.zero);
    });
  });
}
