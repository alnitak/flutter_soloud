import 'dart:async';
import 'dart:collection';

import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:meta/meta.dart';

/// the type sent back to the user when a sound event occurs
///
/// With [SoundEventType.handleIsNoMoreValid], `handle` is the one that ended
/// and `position` is where it ended, as `SoLoud.getPosition()` would have
/// returned it: the end of the sound if it was played to its end, otherwise
/// where it was stopped. `SoLoud.getPosition(handle)` no longer knows it.
///
/// With [SoundEventType.soundDisposed] there is no single handle: `handle` is
/// not a valid one and `position` is [Duration.zero].
typedef StreamSoundEvent = ({
  SoundEventType event,
  AudioSource sound,
  SoundHandle handle,
  Duration position,
});

/// sound event types
enum SoundEventType {
  /// handle reached the end of playback
  handleIsNoMoreValid,

  /// the sound has been disposed
  soundDisposed,
}

/// A representation of an audio source: something that can be played.
///
/// Audio sources cannot be instantiated directly. The need to be loaded
/// (via something like `SoLoud.loadFile()`, for example).
/// Then they can be played once or several times.
/// Finally, the need to be disposed with something like
/// `SoLoud.disposeSource()` or `SoLoud.disposeAllSources()`.
///
/// Audio sources are uniquely identified by their [soundHash], which is
/// what you pass to methods such as `SoLoud.play()`.
///
/// Playing a sound in this way creates a new sound _instance_. There can
/// be several instances of one audio source playing simultaneously.
/// You can access the currently playing instances' handles via [handles].
///
/// You can listen to the broadcast stream of [soundEvents].
///
/// Every [AudioSource] can have their own filters, available through
/// [filters]. You can add, remove and query whether a filter is active with
/// its `activate()`, `deactivate()` and `isActive`, respectively. Parameters
/// are changed per voice, so after having a voice handle:
/// ```dart
///   final sound = await SoLoud.instance.loadAsset('...');
///   sound.filters.echoFilter.activate();
///   final handle = SoLoud.instance.play(sound, paused: true);
///   sound.filters.echoFilter.delay(soundHandle: handle).value = 0.2;
/// ```
class AudioSource {
  /// Constructs an instance of [AudioSource].
  @internal
  AudioSource(this.soundHash, {this.soundPath = '', this.tempFilePath = ''});

  /// The hash uniquely identifying this loaded sound.
  final SoundHash soundHash;

  /// The file path, asset key, URL address, or identifier used to load
  /// this audio source.
  ///
  /// For sounds loaded via `loadFile`, `loadMem`, or `joinTwoSources`, this is
  /// the `path` argument. For sounds loaded via `loadAsset`, this is the asset
  /// `key`. For sounds loaded via `loadUrl`, this is the `url`. For sounds
  /// generated without a path (e.g. `loadWaveform` or `speechText`), this is
  /// an empty string.
  String soundPath;

  /// The path to the temporary file created on disk when loading an asset or
  /// URL on native platforms.
  ///
  /// If no temporary file was created (for example with `loadFile`, `loadMem`,
  /// waveforms, speech, or on the Web platform), this is an empty string.
  String tempFilePath;

  /// The handles of currently playing instances of this sound.
  ///
  /// A sound (expressed as [AudioSource]) can be loaded once, but then
  /// played multiple times. It's even possible to play several instances
  /// of the sound simultaneously.
  ///
  /// Each time you `SoLoud.play()` a sound, you get back a [SoundHandle],
  /// and that same handle will be added to this [handles] set.
  /// When the sound finishes playing, its handle will be removed from this set.
  ///
  /// This set is unmodifiable.
  late final UnmodifiableSetView<SoundHandle> handles = UnmodifiableSetView(
    handlesInternal,
  );

  /// The [internal] backing of [handles]/ Use [handles] from outside
  /// the package.
  ///
  /// If you are removing a handle from this set, remember to check whether
  /// this was the last one (`handles.isEmpty`). If so, you should
  /// add an event to [allInstancesFinishedController].
  @internal
  final Set<SoundHandle> handlesInternal = {};

  /// Backing controller for [soundEvents].
  @internal
  late final StreamController<StreamSoundEvent> soundEventsController =
      StreamController.broadcast();

  /// the user can listen when a sound ends
  Stream<StreamSoundEvent> get soundEvents => soundEventsController.stream;

  /// Backing controller for [allInstancesFinished].
  @internal
  late final StreamController<void> allInstancesFinishedController =
      StreamController.broadcast();

  /// A stream that adds an event every time the number of concurrently
  /// playing instances of this [AudioSource] reaches zero.
  ///
  /// This can be used to await times when an audio source can be safely
  /// disposed. For example:
  ///
  /// ```dart
  /// final source = await soloud.loadAsset('...');
  /// // Wait for the first time all the instances of the sound are finished
  /// // (finished playing or were stopped with soloud.stop()).
  /// source.allInstancesFinished.first.then(
  ///   // Dispose of the sound.
  ///   (_) => soloud.disposeSource(source),
  /// );
  /// soloud.play(source);
  /// ```
  Stream<void> get allInstancesFinished =>
      allInstancesFinishedController.stream;

  /// This can be used to access all the available filter functionalities
  /// for this [AudioSource].
  ///
  /// **IMPORTANT**: filters for individual sounds are not supported on the
  /// web platform.
  ///
  /// A filter can be activated before or while playing: activating it also
  /// applies it to the voices of this sound that are already playing, and
  /// deactivating it removes it from them.
  ///
  /// **IMPORTANT**: freeverb supports only 2 channels. So using freeverb as
  /// global filter, the engine should be inited using the default 2 channels
  /// and when using it as sound filter the sound must be with 2 channels.
  ///
  /// ```dart
  /// AudioSource sound = await SoLoud.instance.loadAsset(...);
  /// /// activate the filter.
  /// sound.filters.pitchShiftFilter.activate();
  /// /// start playing it.
  /// final soundHandle = SoLoud.instance.play(sound, looping: true);
  /// /// deactivate it.
  /// sound.filters.pitchShiftFilter.deactivate();
  /// ```
  ///
  /// It's possible to get and set filter parameters:
  /// ```dart
  /// /// Set
  /// sound.filters.pitchShiftFilter.wet(soundHandle: soundHandle).value = 0.6;
  /// /// Get
  /// final shiftValue = sound.filters.pitchShiftFilter.wet(
  ///   soundHandle: soundHandle,
  /// ).value;
  /// ```
  /// or fade/oscillate a parameter:
  /// ```dart
  /// /// Fade
  /// sound.filters.pitchShiftFilter.shift(soundHandle: soundHandle)
  ///     .fadeFilterParameter(
  ///       to: 3,
  ///       time: const Duration(milliseconds: 2500),
  ///     );
  /// /// Oscillate
  /// sound.filters.pitchShiftFilter.shift(soundHandle: soundHandle)
  ///     .oscillateFilterParameter(
  ///       from: 0.4,
  ///       to: 1.8,
  ///       time: const Duration(milliseconds: 2500),
  ///     );
  /// ```
  ///
  /// It's possible to query filter parameters:
  /// ```dart
  /// final shiftParams = sound.filters.pitchShiftFilter.queryShift;
  /// ```
  ///
  /// Now with "shiftParams" you have access to:
  /// - `toString()` gives the "human readable" parameter name.
  /// - `min` which represent the "shift" minimum accepted value.
  /// - `max` which represent the "shift" maximum accepted value.
  /// - `def` which represent the "shift" default value.
  ///
  late final filters = FiltersSingle(soundHash: soundHash);

  /// Wheter the sound should be disposed when all instances are finished.
  ///
  /// If true, the sound will be disposed when all instances are finished.
  ///
  /// ```dart
  /// AudioSource sound = await SoLoud.instance.loadAsset(...);
  /// sound.autoDispose = true;
  ///
  /// // or just
  /// AudioSource sound =
  ///     await SoLoud.instance.loadAsset(..., autoDispose: true);
  /// ```
  bool autoDispose = false;

  @override
  String toString() {
    final pathStr = soundPath.isNotEmpty ? ' ($soundPath)' : '';
    return 'soundHash: $soundHash$pathStr has ${handles.length} active handles';
  }
}
