// Output devices with the real engine: listPlaybackDevices (before and after
// init: not empty, one default, unique ids), getPlaybackDeviceSampleRate
// (before and after init, for the default and for every listed device, for
// ids that do not exist; on Linux also with the PulseAudio and JACK backends)
// and changeDevice (to the default, to the listed default device, to every
// listed device, to ids that do not exist, while a sound plays). Tests that
// need a listed device, or a sound server, are skipped on hosts without one.
@Tags(['device'])
library;

import 'dart:io' show Platform;

import 'package:flutter/foundation.dart';
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

import '../support/mixer_capture.dart';
import '../support/sounds.dart';

// ignore_for_file: invalid_use_of_internal_member

void main() {
  prepareEngineHost();
  final soloud = SoLoud.instance;
  tearDown(deinitTestEngine);

  /// The listed devices, or null (and the test skipped) if there are none.
  List<PlaybackDevice>? devicesOrSkip() {
    final devices = soloud.listPlaybackDevices();
    if (devices.isEmpty) {
      markTestSkipped('no playback device on this host');
      return null;
    }
    return devices;
  }

  group('listPlaybackDevices', () {
    test('works before init', () {
      expect(soloud.isInitialized, isFalse);
      final devices = devicesOrSkip();
      if (devices == null) return;
      expect(devices, isNotEmpty);
    });

    test('lists exactly one default, with unique ids and names', () async {
      await initTestEngine();
      final devices = devicesOrSkip();
      if (devices == null) return;
      expect(devices.where((d) => d.isDefault), hasLength(1));
      expect(devices.map((d) => d.id).toSet(), hasLength(devices.length));
      for (final d in devices) {
        expect(d.name, isNotEmpty, reason: '$d');
        expect(d.id, greaterThanOrEqualTo(0));
      }
    });

    test('gives the same list before and after init', () async {
      final before = soloud.listPlaybackDevices();
      await initTestEngine();
      final after = soloud.listPlaybackDevices();
      expect(
        after.map((d) => (d.id, d.name, d.isDefault)),
        before.map((d) => (d.id, d.name, d.isDefault)),
      );
    });
  });

  group('getPlaybackDeviceSampleRate', () {
    /// A rate an output device can work at.
    final isDeviceRate = allOf(
      greaterThanOrEqualTo(8000),
      lessThanOrEqualTo(768000),
    );

    test('works before init', () async {
      expect(soloud.isInitialized, isFalse);
      if (devicesOrSkip() == null) return;
      expect(
        await soloud.getPlaybackDeviceSampleRate(),
        anyOf(isNull, isDeviceRate),
      );
    });

    test('is known where the system runs the device at its own rate', () async {
      if (devicesOrSkip() == null) return;
      // CoreAudio, WASAPI and Web Audio. On Linux it depends on the backend:
      // the tests below.
      final known = kIsWeb || Platform.isMacOS || Platform.isWindows;
      if (!known) {
        markTestSkipped('this host may not report a rate');
        return;
      }
      expect(await soloud.getPlaybackDeviceSampleRate(), isDeviceRate);
    });

    // A sound server runs its devices at a rate of its own, ALSA opens them
    // at the rate it is asked for (and reports null).
    for (final backend in [
      LinuxAudioBackend.pulseAudio,
      LinuxAudioBackend.jack,
    ]) {
      test('is known on Linux with ${backend.name}', () async {
        if (kIsWeb || !Platform.isLinux) {
          markTestSkipped('Linux only');
          return;
        }
        await soloud.setLinuxAudioBackend(backend);
        addTearDown(() => soloud.setLinuxAudioBackend(LinuxAudioBackend.auto));
        final devices = soloud.listPlaybackDevices();
        if (devices.isEmpty) {
          markTestSkipped('no ${backend.name} server');
          return;
        }

        final rate = await soloud.getPlaybackDeviceSampleRate();
        expect(rate, isDeviceRate);
        for (final d in devices) {
          expect(
            await soloud.getPlaybackDeviceSampleRate(device: d),
            isDeviceRate,
            reason: '$d',
          );
        }
        for (final d in devices.where((d) => d.isDefault)) {
          expect(await soloud.getPlaybackDeviceSampleRate(device: d), rate);
        }
        for (final engineRate in [44100, 48000]) {
          await soloud.init(sampleRate: engineRate, linuxAudioBackend: backend);
          expect(
            await soloud.getPlaybackDeviceSampleRate(),
            rate,
            reason: 'engine at $engineRate Hz',
          );
          deinitTestEngine();
        }
      });
    }

    test(
      'is the same before and after init, whatever the engine rate',
      () async {
        if (devicesOrSkip() == null) return;
        final before = await soloud.getPlaybackDeviceSampleRate();
        for (final engineRate in [44100, 48000]) {
          await soloud.init(sampleRate: engineRate);
          expect(soloud.sampleRate, engineRate);
          expect(
            await soloud.getPlaybackDeviceSampleRate(),
            before,
            reason: 'engine at $engineRate Hz',
          );
          deinitTestEngine();
        }
      },
    );

    test('of every listed device is null or a rate', () async {
      await initTestEngine();
      final devices = devicesOrSkip();
      if (devices == null) return;
      for (final d in devices) {
        expect(
          await soloud.getPlaybackDeviceSampleRate(device: d),
          anyOf(isNull, isDeviceRate),
          reason: '$d',
        );
      }
    });

    test('of the listed default device is the one of the default', () async {
      final devices = devicesOrSkip();
      if (devices == null) return;
      final defaults = devices.where((d) => d.isDefault);
      if (defaults.isEmpty) {
        markTestSkipped('no listed device is the default');
        return;
      }
      expect(
        await soloud.getPlaybackDeviceSampleRate(device: defaults.first),
        await soloud.getPlaybackDeviceSampleRate(),
      );
    });

    test('of a device that is not listed is null', () async {
      final count = soloud.listPlaybackDevices().length;
      expect(
        await soloud.getPlaybackDeviceSampleRate(
          device: PlaybackDevice(count + 100, false, 'nope'),
        ),
        isNull,
      );
      expect(
        await soloud.getPlaybackDeviceSampleRate(
          device: const PlaybackDevice(-5, false, 'x'),
        ),
        isNull,
      );
    });

    test('asked several times at once gives one answer', () async {
      if (devicesOrSkip() == null) return;
      final rates = await Future.wait([
        for (var i = 0; i < 4; i++) soloud.getPlaybackDeviceSampleRate(),
      ]);
      expect(rates.toSet(), hasLength(1));
    });

    test('can be asked while the engine is being initialized', () async {
      if (devicesOrSkip() == null) return;
      final initialized = soloud.init();
      final during = await soloud.getPlaybackDeviceSampleRate();
      await initialized;
      expect(await soloud.getPlaybackDeviceSampleRate(), during);
    });
  });

  group('changeDevice', () {
    setUp(initTestEngine);

    test('to the system default works', () async {
      await soloud.changeDevice();
      expect(soloud.isInitialized, isTrue);
    });

    test('to the listed default device works', () async {
      final devices = devicesOrSkip();
      if (devices == null) return;
      await soloud.changeDevice(
        newDevice: devices.firstWhere((d) => d.isDefault),
      );
      expect(soloud.isInitialized, isTrue);
    });

    test('to every listed device works, or on Linux throws and the engine '
        'recovers', () async {
      final devices = devicesOrSkip();
      if (devices == null) return;
      // ALSA also lists devices that cannot be opened as they are: PCM
      // plugins that need arguments (rate converters, upmix, OSS), hardware
      // that a sound server holds, HDMI outputs with nothing connected.
      // changeDevice then throws, as documented, and the engine stays up.
      final someMayFail = !kIsWeb && Platform.isLinux;
      final failed = <PlaybackDevice>[];
      for (final d in devices) {
        try {
          await soloud.changeDevice(newDevice: d);
        } on SoLoudAudioDeviceFailedToStartCppException {
          if (!someMayFail) rethrow;
          failed.add(d);
        }
        expect(soloud.isInitialized, isTrue, reason: '$d');
      }
      expect(failed.where((d) => d.isDefault), isEmpty);

      // Back on the default device, even after one that failed, the engine
      // plays again.
      await soloud.changeDevice();
      soloud.setGlobalVolume(0.05);
      final h = soloud.play(await loadTestWaveform());
      final before = soloud.getPosition(h);
      expect(
        await waitUntil(() => soloud.getPosition(h) > before),
        isTrue,
        reason: 'the voice advances on the default device',
      );
      final out = await captureOutput();
      expect(out.rms(0), greaterThan(0.005));
    });

    test('to an id that is not listed throws', () async {
      final count = soloud.listPlaybackDevices().length;
      await expectLater(
        soloud.changeDevice(
          newDevice: PlaybackDevice(count + 100, false, 'nope'),
        ),
        throwsA(isA<SoLoudNoPlaybackDevicesFoundCppException>()),
      );
      expect(soloud.isInitialized, isTrue);
    });

    test('to a negative id throws', () async {
      await expectLater(
        soloud.changeDevice(newDevice: const PlaybackDevice(-5, false, 'x')),
        throwsA(isA<SoLoudInvalidParameterException>()),
      );
    });

    test('while a sound plays keeps the voice playing and audible', () async {
      soloud.setGlobalVolume(0.05);
      final tone = await loadTestWaveform();
      final h = soloud.play(tone);
      await Future<void>.delayed(const Duration(milliseconds: 200));
      final before = soloud.getPosition(h);
      await soloud.changeDevice();
      expect(soloud.getIsValidVoiceHandle(h), isTrue);
      expect(soloud.getPause(h), isFalse);
      expect(
        await waitUntil(() => soloud.getPosition(h) > before),
        isTrue,
        reason: 'the voice advances on the new device',
      );
      final out = await captureOutput();
      expect(out.rms(0), greaterThan(0.005));
      expect(out.frequency(0), closeTo(440, 5));
    });
  });
}
