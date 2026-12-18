import 'dart:async';
import 'dart:developer' as dev;

import 'package:flutter/foundation.dart';
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:logging/logging.dart';
import 'package:material_ui/material_ui.dart';

/// Pitch shift example.
///
/// Filters can be accessed globally using `SoLoud.instance.filters` or for
/// single [AudioSource] sounds with `sound.filters`:
// ```
// /// For global filters.
// final ps = SoLoud.instance.filters.pitchShiftFilter;
// ps.activate();
// ps.shift(soundHandle: soundHandle).value = 0.6; // set value.
// final shift = ps.shift(soundHandle: soundHandle).value; // get value.
// ps.fadeFilterParameter(to: 3, time: const Duration(milliseconds: 2500));
// ps.oscillateFilterParameter(
//   from: 0.5,
//   to: 1.5,
//   time: const Duration(milliseconds: 2500),
// );
// ps.queryShift.[min | max | def] // to get filter min, max and default values.

// /// For single sound filters.
// final ps = sound.filters.pitchShiftFilter;
// [as for global filters]

// ```

/// Use the filter globally or attached to the sound.
const bool useGlobalFilter = true;

void main() async {
  // The `flutter_soloud` package logs everything
  // (from severe warnings to fine debug messages)
  // using the standard `package:logging`.
  // You can listen to the logs as shown below.
  Logger.root.level = kDebugMode ? Level.FINE : Level.INFO;
  Logger.root.onRecord.listen((record) {
    dev.log(
      record.message,
      time: record.time,
      level: record.level.value,
      name: record.loggerName,
      zone: record.zone,
      error: record.error,
      stackTrace: record.stackTrace,
    );
  });
  WidgetsFlutterBinding.ensureInitialized();

  /// Initialize the player.
  await SoLoud.instance.init();

  runApp(
    const MaterialApp(
      home: PitchShift(),
    ),
  );
}

class PitchShift extends StatefulWidget {
  const PitchShift({super.key});

  @override
  State<PitchShift> createState() => _PitchShiftState();
}

class _PitchShiftState extends State<PitchShift> {
  final playSpeed = ValueNotifier<double>(1);
  final preservePitch = ValueNotifier<bool>(false);
  final preservePitchMode = ValueNotifier<PreservePitchMode>(
    PreservePitchMode.speech,
  );
  final wet = ValueNotifier<double>(1);
  final shift = ValueNotifier<double>(1);
  final semitones = ValueNotifier<int>(0);

  /// The sounds of the play voice and play music buttons.
  AudioSource? voice;
  AudioSource? music;

  /// The sound playing, the voice or the music.
  AudioSource? sound;
  SoundHandle? soundHandle;

  @override
  void initState() {
    super.initState();
    unawaited(loadSounds());
  }

  Future<void> loadSounds() async {
    try {
      voice = await SoLoud.instance.loadAsset(
        'assets/audio/IveSeenThings.mp3',
      );
      music = await SoLoud.instance.loadAsset(
        'assets/audio/8_bit_mentality.mp3',
      );
    } on Exception catch (e) {
      debugPrint(e.toString());
      return;
    }
    if (!mounted) return;

    /// Add the filter before playing the sound (the filter of a single
    /// sound is added by playSound()).
    if (useGlobalFilter) {
      SoLoud.instance.filters.pitchShiftFilter.activate();
    }

    /// start playing.
    playSound(voice);
  }

  /// Plays [next] from its start in place of the sound playing, at the same
  /// speed, keeping the pitch with the mode chosen while the switch is on,
  /// and with the same filter settings.
  void playSound(AudioSource? next) {
    /// Not loaded yet.
    if (next == null) return;
    final previous = sound;
    sound = next;
    double? previousShift;
    double? previousWet;
    if (useGlobalFilter) {
      if (soundHandle != null) {
        unawaited(
          SoLoud.instance.stop(
            soundHandle!,
            fadeOut: const Duration(milliseconds: 20),
          ),
        );
      }
    } else {
      /// The filter of a single sound is added before it plays: move it,
      /// with its settings, to the next sound. After Deactivate nothing
      /// plays until Activate.
      if (previous != null) {
        final ps = previous.filters.pitchShiftFilter;
        if (!ps.isActive) return;
        previousShift = ps.shift(soundHandle: soundHandle).value;
        previousWet = ps.wet(soundHandle: soundHandle).value;
        unawaited(SoLoud.instance.stop(soundHandle!));
        ps.deactivate();
      }
      next.filters.pitchShiftFilter.activate();
    }

    soundHandle = SoLoud.instance.play(
      next,
      looping: true,
      scale: playSpeed.value,
      preservePitch: preservePitch.value ? preservePitchMode.value : null,
    );
    if (previousShift != null && previousWet != null) {
      final ps = next.filters.pitchShiftFilter;
      ps.shift(soundHandle: soundHandle).value = previousShift;
      ps.wet(soundHandle: soundHandle).value = previousWet;
    }
  }

  @override
  void dispose() {
    SoLoud.instance.deinit();
    super.dispose();
  }

  /// Sets the shift slider, and the shift of the filter and the semitones
  /// slider while the filter is active (after Deactivate there is no filter
  /// to set).
  void setShift(double value) {
    shift.value = value;
    final double semis;
    if (useGlobalFilter) {
      final ps = SoLoud.instance.filters.pitchShiftFilter;
      if (!ps.isActive) return;
      ps.shift.value = value;
      semis = ps.semitones.value;
    } else {
      final ps = sound!.filters.pitchShiftFilter;
      if (!ps.isActive) return;
      ps.shift(soundHandle: soundHandle).value = value;
      semis = ps.semitones(soundHandle: soundHandle).value;
    }

    /// Changing the shift value also changes the semitones.
    final range = SoLoud.instance.filters.pitchShiftFilter.querySemitones;
    semitones.value = semis.toInt().clamp(range.min.toInt(), range.max.toInt());
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      body: Stack(
        children: [
          Padding(
            padding: const EdgeInsets.all(16),
            child: Center(
              child: Column(
                mainAxisSize: MainAxisSize.min,
                children: [
                  const Text(
                    'Pitch Shift Tempo example',
                    textScaler: TextScaler.linear(3),
                  ),
                  const SizedBox(height: 32),

                  /// The sound to play: a voice, for the speech mode, or
                  /// music, for the music mode.
                  Row(
                    mainAxisAlignment: MainAxisAlignment.center,
                    spacing: 24,
                    children: [
                      OutlinedButton(
                        onPressed: () => playSound(voice),
                        child: const Text('play voice'),
                      ),
                      OutlinedButton(
                        onPressed: () => playSound(music),
                        child: const Text('play music'),
                      ),
                    ],
                  ),
                  const SizedBox(height: 32),

                  /// Play Speed
                  ValueListenableBuilder<double>(
                    valueListenable: playSpeed,
                    builder: (_, speed, __) {
                      return Row(
                        children: [
                          Text('speed: ${(speed * 100).toInt()}%'),
                          Expanded(
                            child: Slider.adaptive(
                              max: 5,
                              value: speed,
                              onChanged: (value) {
                                if (soundHandle == null) return;
                                playSpeed.value = value;
                                SoLoud.instance
                                    .setRelativePlaySpeed(soundHandle!, value);
                              },
                            ),
                          ),
                        ],
                      );
                    },
                  ),

                  /// The speed keeps the pitch, with no filter: the speech
                  /// mode is made for speech, the music mode for music.
                  ValueListenableBuilder<bool>(
                    valueListenable: preservePitch,
                    builder: (_, preserve, __) {
                      return Row(
                        children: [
                          const Text('speed keeps the pitch'),
                          Switch.adaptive(
                            value: preserve,
                            onChanged: (value) {
                              if (soundHandle == null) return;
                              preservePitch.value = value;
                              SoLoud.instance.setPreservePitch(
                                soundHandle!,
                                value ? preservePitchMode.value : null,
                              );
                            },
                          ),
                        ],
                      );
                    },
                  ),

                  /// The mode, and the algorithm that keeps the pitch with it.
                  ValueListenableBuilder<PreservePitchMode>(
                    valueListenable: preservePitchMode,
                    builder: (_, mode, __) {
                      return Column(
                        spacing: 8,
                        children: [
                          SegmentedButton<PreservePitchMode>(
                            segments: const [
                              ButtonSegment(
                                value: PreservePitchMode.speech,
                                label: Text('speech'),
                              ),
                              ButtonSegment(
                                value: PreservePitchMode.music,
                                label: Text('music'),
                              ),
                            ],
                            selected: {mode},
                            onSelectionChanged: (selected) {
                              preservePitchMode.value = selected.first;
                              if (soundHandle == null || !preservePitch.value) {
                                return;
                              }
                              SoLoud.instance.setPreservePitch(
                                soundHandle!,
                                selected.first,
                              );
                            },
                          ),
                          Text(
                            switch (mode) {
                              PreservePitchMode.speech =>
                                'speech mode uses Sonic',
                              PreservePitchMode.music =>
                                'music mode uses Signalsmith Stretch',
                            },
                          ),
                        ],
                      );
                    },
                  ),
                  const SizedBox(height: 32),

                  /// Pitch Shift Wet parameter
                  ValueListenableBuilder<double>(
                    valueListenable: wet,
                    builder: (_, w, __) {
                      return Row(
                        children: [
                          Text('wet: ${w.toStringAsFixed(2)}'),
                          Expanded(
                            child: Slider.adaptive(
                              value: w,
                              onChanged: (value) {
                                if (soundHandle == null || sound == null) {
                                  return;
                                }
                                wet.value = value;
                                if (useGlobalFilter) {
                                  SoLoud.instance.filters.pitchShiftFilter.wet
                                      .value = w;
                                } else {
                                  sound!.filters.pitchShiftFilter
                                      .wet(soundHandle: soundHandle)
                                      .value = w;
                                }
                              },
                            ),
                          ),
                        ],
                      );
                    },
                  ),

                  /// Pitch Shift shift parameter
                  ValueListenableBuilder<double>(
                    valueListenable: shift,
                    builder: (_, s, __) {
                      return Row(
                        children: [
                          Text('shift: ${s.toStringAsFixed(2)}'),
                          Expanded(
                            child: Slider.adaptive(
                              value: s,
                              min: SoLoud.instance.filters.pitchShiftFilter
                                  .queryShift.min,
                              max: SoLoud.instance.filters.pitchShiftFilter
                                  .queryShift.max,
                              onChanged: (value) {
                                if (soundHandle == null || sound == null) {
                                  return;
                                }
                                setShift(value);
                              },
                            ),
                          ),
                        ],
                      );
                    },
                  ),

                  /// Pitch Shift semitones parameter
                  ValueListenableBuilder<int>(
                    valueListenable: semitones,
                    builder: (_, s, __) {
                      return Row(
                        children: [
                          Text('semitones: $s'),
                          Expanded(
                            child: Slider.adaptive(
                              value: s.toDouble(),
                              min: SoLoud.instance.filters.pitchShiftFilter
                                  .querySemitones.min,
                              max: SoLoud.instance.filters.pitchShiftFilter
                                  .querySemitones.max,
                              divisions: 49,
                              onChanged: (value) {
                                if (soundHandle == null || sound == null) {
                                  return;
                                }
                                semitones.value = value.toInt();
                                if (useGlobalFilter) {
                                  SoLoud
                                      .instance
                                      .filters
                                      .pitchShiftFilter
                                      .semitones
                                      .value = semitones.value.toDouble();
                                } else {
                                  sound!.filters.pitchShiftFilter
                                      .semitones(soundHandle: soundHandle)
                                      .value = semitones.value.toDouble();
                                }

                                /// Changing the semitones value also the shift
                                /// changes. Update the shift slider.
                                if (useGlobalFilter) {
                                  shift.value = SoLoud.instance.filters
                                      .pitchShiftFilter.shift.value
                                      .clamp(
                                    SoLoud.instance.filters.pitchShiftFilter
                                        .queryShift.min,
                                    SoLoud.instance.filters.pitchShiftFilter
                                        .queryShift.max,
                                  );
                                } else {
                                  shift.value = sound!.filters.pitchShiftFilter
                                      .shift(soundHandle: soundHandle)
                                      .value
                                      .clamp(
                                        SoLoud.instance.filters.pitchShiftFilter
                                            .queryShift.min,
                                        SoLoud.instance.filters.pitchShiftFilter
                                            .queryShift.max,
                                      );
                                }
                              },
                            ),
                          ),
                        ],
                      );
                    },
                  ),
                  const SizedBox(height: 32),

                  Row(
                    mainAxisAlignment: MainAxisAlignment.center,
                    spacing: 24,
                    children: [
                      OutlinedButton(
                        onPressed: () {
                          if (soundHandle == null || sound == null) return;

                          /// Oscillate shift parameter
                          /// from 0.4 to 1.6 in 1500ms
                          if (useGlobalFilter) {
                            SoLoud.instance.filters.pitchShiftFilter.shift
                                .oscillateFilterParameter(
                              from: 0.4,
                              to: 1.6,
                              time: const Duration(milliseconds: 1500),
                            );
                          } else {
                            sound!.filters.pitchShiftFilter
                                .shift(soundHandle: soundHandle)
                                .oscillateFilterParameter(
                                  from: 0.4,
                                  to: 1.6,
                                  time: const Duration(milliseconds: 1500),
                                );
                          }
                        },
                        child: const Text('Oscillate shift'),
                      ),
                      OutlinedButton(
                        onPressed: () {
                          if (soundHandle == null || sound == null) return;

                          /// Fade shift parameter from the current value to 3.0
                          /// in 1500ms
                          if (useGlobalFilter) {
                            SoLoud.instance.filters.pitchShiftFilter.shift
                                .value = 0.5;
                            SoLoud.instance.filters.pitchShiftFilter.shift
                                .fadeFilterParameter(
                              to: 3,
                              time: const Duration(milliseconds: 1500),
                            );
                          } else {
                            sound!.filters.pitchShiftFilter
                                .shift(soundHandle: soundHandle)
                                .value = 0.5;
                            sound!.filters.pitchShiftFilter
                                .shift(soundHandle: soundHandle)
                                .fadeFilterParameter(
                                  to: 3,
                                  time: const Duration(milliseconds: 1500),
                                );
                          }

                          /// Restore shift, on the filter that faded it
                          /// (global or of the sound) if it is still active.
                          Future.delayed(const Duration(milliseconds: 1500),
                              () {
                            if (!mounted) return;
                            setShift(1);
                          });
                        },
                        child: const Text('Fade shift'),
                      ),
                    ],
                  ),

                  /// Activate / Deactivate filter
                  Row(
                    mainAxisAlignment: MainAxisAlignment.center,
                    spacing: 24,
                    children: [
                      OutlinedButton(
                        onPressed: () async {
                          if (sound == null) return;
                          if (useGlobalFilter) {
                            if (SoLoud
                                .instance.filters.pitchShiftFilter.isActive) {
                              return;
                            }
                            SoLoud.instance.filters.pitchShiftFilter.activate();
                          } else {
                            if (sound!.filters.pitchShiftFilter.isActive) {
                              return;
                            }

                            /// Add the filter to this sound handle before
                            /// playing it.
                            sound!.filters.pitchShiftFilter.activate();

                            /// start playing, keeping the pitch from the first
                            /// sample when it is asked.
                            soundHandle = SoLoud.instance.play(
                              sound!,
                              looping: true,
                              preservePitch: preservePitch.value
                                  ? preservePitchMode.value
                                  : null,
                            );
                          }
                        },
                        child: const Text('Activate'),
                      ),
                      OutlinedButton(
                        onPressed: () {
                          if (sound == null) return;
                          if (useGlobalFilter) {
                            if (!SoLoud
                                .instance.filters.pitchShiftFilter.isActive) {
                              return;
                            }
                            SoLoud.instance.filters.pitchShiftFilter
                                .deactivate();
                          } else {
                            if (!sound!.filters.pitchShiftFilter.isActive) {
                              return;
                            }
                            sound!.filters.pitchShiftFilter.deactivate();

                            /// Since the filter must attached to the sound
                            /// before playing it, stop it.
                            SoLoud.instance.stop(soundHandle!);
                            soundHandle = null;
                          }
                        },
                        child: const Text('Deactivate'),
                      ),
                    ],
                  ),
                ],
              ),
            ),
          ),
        ],
      ),
    );
  }
}
