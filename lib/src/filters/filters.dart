import 'dart:async';

import 'package:flutter_soloud/src/audio_source.dart';
import 'package:flutter_soloud/src/bindings/bindings_player.dart';
import 'package:flutter_soloud/src/bindings/soloud_controller.dart';
import 'package:flutter_soloud/src/enums.dart';
import 'package:flutter_soloud/src/exceptions/exceptions.dart';
import 'package:flutter_soloud/src/filters/amplitude_modulator_filter.dart';
import 'package:flutter_soloud/src/filters/bassboost_filter.dart';
import 'package:flutter_soloud/src/filters/biquad_resonant_filter.dart';
import 'package:flutter_soloud/src/filters/compressor.dart';
import 'package:flutter_soloud/src/filters/custom_filter.dart';
import 'package:flutter_soloud/src/filters/echo_filter.dart';
import 'package:flutter_soloud/src/filters/flanger_filter.dart';
import 'package:flutter_soloud/src/filters/freeverb_filter.dart';
import 'package:flutter_soloud/src/filters/limiter.dart';
import 'package:flutter_soloud/src/filters/lofi_filter.dart';
import 'package:flutter_soloud/src/filters/parametric_eq.dart';
import 'package:flutter_soloud/src/filters/pitchshift_filter.dart';
import 'package:flutter_soloud/src/filters/robotize_filter.dart';
import 'package:flutter_soloud/src/filters/wave_shaper_filter.dart';
import 'package:flutter_soloud/src/helpers/argument_checks.dart';
import 'package:flutter_soloud/src/soloud.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:logging/logging.dart';
import 'package:meta/meta.dart';

const bool _kIsWeb = bool.fromEnvironment('dart.library.js_interop');

/// A filter that is fading out before it is removed.
class _FilterFadeOut {
  _FilterFadeOut(Duration fade)
    : fadeEnd = fade,
      limit = fade + _fadeOutTimeout;

  final Completer<void> completer = Completer<void>();

  /// Counts from the first request to fade the filter out.
  final Stopwatch watch = Stopwatch()..start();

  /// When, on [watch], the fade should be over.
  Duration fadeEnd;

  /// When, on [watch], the filter is removed even if its fade is not over.
  Duration limit;
}

/// The filters that are fading out before they are removed, by scope (sound
/// hash and bus id, both 0 for the global filters), type and custom slot.
final Map<(int, int, FilterType, int), _FilterFadeOut> _filterFadeOuts = {};

/// How long past its time a fade out is waited for. The fade advances with
/// the mixer: one that stopped (the audio device was stopped or interrupted)
/// must not keep the filter active.
const _fadeOutTimeout = Duration(milliseconds: 300);

/// How often a fade out is asked for: often when it should be over, less
/// often before that (a later request may have made it shorter).
const _fadeOutPollShort = Duration(milliseconds: 2);
const _fadeOutPollLong = Duration(milliseconds: 20);

/// Deactivates the filter [filterType] (the custom filter slot
/// [customFilterId] for [FilterType.customFilter]) of the scope [soundHash]
/// and [busId]: [remove] removes it, here when [fade] is zero or nothing
/// plays through the filter, otherwise at the end of its fade out.
///
/// The returned future completes when the filter has been removed, or when
/// its fade out has been turned back (see [FilterBase.deactivate]).
@internal
Future<void> deactivateFilter(
  FilterType filterType,
  SoundHash? soundHash,
  int? busId, {
  required Duration fade,
  required void Function() remove,
  int customFilterId = 0,
}) {
  if (_kIsWeb && soundHash != null) {
    throw const SoLoudFilterForSingleSoundOnWebDartException();
  }
  if (fade.isNegative) {
    throw ArgumentError.value(fade, 'fade', 'must not be negative');
  }
  // Also of a filter that is fading out: the wait for its fade then finds
  // that it is no longer there.
  if (fade == Duration.zero) {
    remove();
    return Future<void>.value();
  }

  final ffi = SoLoudController().soLoudFFI;
  ({PlayerErrors error, int state}) fadeOutState() => ffi.getFilterFadeOutState(
    filterType,
    soundHash: soundHash,
    busId: busId,
    customFilterId: customFilterId,
  );

  final error = ffi.fadeOutFilter(
    filterType,
    fade,
    soundHash: soundHash,
    busId: busId,
    customFilterId: customFilterId,
  );
  if (error != PlayerErrors.noError) {
    Logger.root.severe(() => '${filterType.name} deactivate(): $error');
    throw SoLoudCppException.fromPlayerError(error);
  }
  // Nothing plays through the filter: there is no fade to wait for.
  if (fadeOutState().state != _filterFadingOut) {
    remove();
    return Future<void>.value();
  }

  final key = (soundHash?.hash ?? 0, busId ?? 0, filterType, customFilterId);
  final pending = _filterFadeOuts[key];
  if (pending != null) {
    // The fade that was running goes on with the new time.
    pending
      ..fadeEnd = pending.watch.elapsed + fade
      ..limit = pending.watch.elapsed + fade + _fadeOutTimeout;
    return pending.completer.future;
  }

  final fadeOut = _FilterFadeOut(fade);
  _filterFadeOuts[key] = fadeOut;
  // A caller that does not wait for the removal must not get an unhandled
  // error from it: one that awaits the future still receives it.
  fadeOut.completer.future.ignore();
  unawaited(() async {
    Object? failure;
    StackTrace? stack;
    try {
      while (true) {
        final toEnd = fadeOut.fadeEnd - fadeOut.watch.elapsed;
        await Future<void>.delayed(
          toEnd < _fadeOutPollShort
              ? _fadeOutPollShort
              : (toEnd > _fadeOutPollLong ? _fadeOutPollLong : toEnd),
        );
        final state = fadeOutState();
        // No longer fading out: removed or activated again meanwhile, or
        // its sound, its bus or the engine is gone.
        if (state.error != PlayerErrors.noError ||
            state.state == _filterNotFadingOut) {
          break;
        }
        if (state.state == _filterFadedOut ||
            fadeOut.watch.elapsed >= fadeOut.limit) {
          remove();
          break;
        }
      }
    } on Object catch (e, s) {
      failure = e;
      stack = s;
    } finally {
      if (identical(_filterFadeOuts[key], fadeOut)) {
        _filterFadeOuts.remove(key);
      }
      if (failure == null) {
        fadeOut.completer.complete();
      } else {
        fadeOut.completer.completeError(failure, stack);
      }
    }
  }());
  return fadeOut.completer.future;
}

/// The states [FlutterSoLoud.getFilterFadeOutState] reports.
const _filterNotFadingOut = 0;
const _filterFadingOut = 1;
const _filterFadedOut = 2;

/// This class serves as a base for all audio filter methods.
abstract class FilterBase {
  /// The base class common to all filters. It can be used to [activate],
  /// [deactivate] or query its status and its index in the filter list.
  const FilterBase(FilterType ft, this.soundHash, this.busId) : filterType = ft;

  /// The unique hash code of the sound.
  final SoundHash? soundHash;

  /// The unique id of the bus.
  final int? busId;

  /// The type of this filter. It can be used to get the number of its
  /// parameters or the name of the filter.
  final FilterType filterType;

  /// Activate this filter.
  ///
  /// The active filters of a sound, a bus or the global chain process the
  /// audio one after the other, in [index] order. Left out, [index] adds
  /// this filter last. Given, it puts this filter at that position, `0`
  /// first, and the filters from there move up by one: for example a limiter
  /// stays last when an equalizer is activated with `index: 0`.
  ///
  /// What is playing changes from the unfiltered to the filtered sound at
  /// once, which is often heard as a click. With [fade] greater than zero
  /// the filter fades in over that time instead:
  ///
  /// ```dart
  /// sound.filters.echoFilter.activate(
  ///   fade: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// Removing the click is what [fade] is for: 10 to 20 milliseconds are
  /// enough. How long it lasts is up to the caller: with a longer one the
  /// filter is heard coming in.
  ///
  /// The fade is a crossfade from the unfiltered to the filtered sound. It
  /// does not use the `wet` parameter of the filter, which keeps its value
  /// and can be set or faded at the same time. The sounds that start during
  /// the fade have the filter from their first sample.
  ///
  /// A filter that is fading out (see [deactivate]) is not removed: it
  /// fades back in over [fade], or is back at once without it, and keeps
  /// its place and its parameter values. [index] is not used then.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [SoLoudCppException] if the filter is already active, if 8
  /// filters are already active, or if [index] is negative or greater than
  /// the number of active filters.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  void activate({int? index, Duration fade = Duration.zero}) =>
      filterType.activate(soundHash, busId, index: index, fade: fade);

  /// Moves this active filter to [index], `0` first, and the filters between
  /// its old and new position by one. It keeps its parameter values and its
  /// running fades and oscillations.
  ///
  /// The whole change happens at once on the audio thread, so no audio is
  /// processed with a filter missing or twice. With the render-ahead ring,
  /// the audio a bus already mixed ahead keeps the old order.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [SoLoudCppException] if the filter is not active, or if [index]
  /// is not the index of an active filter.
  void moveTo(int index) => filterType.move(soundHash, busId, index);

  /// Deactivate this filter.
  ///
  /// What is playing changes from the filtered to the unfiltered sound at
  /// once, which is often heard as a click. With [fade] greater than zero
  /// the filter fades out over that time first, and is removed at the end
  /// of the fade:
  ///
  /// ```dart
  /// await sound.filters.echoFilter.deactivate(
  ///   fade: const Duration(milliseconds: 20),
  /// );
  /// ```
  ///
  /// Removing the click is what [fade] is for: 10 to 20 milliseconds are
  /// enough. How long it lasts is up to the caller: with a longer one the
  /// filter is heard going out.
  ///
  /// The fade is a crossfade from the filtered to the unfiltered sound, and
  /// does not use the `wet` parameter of the filter. During the fade the
  /// filter is still active ([isActive] is true and it keeps its [index]),
  /// and the sounds that start do not have it. [activate] during the fade
  /// keeps the filter and fades it back in.
  ///
  /// The fade advances with the audio that is mixed. When nothing plays
  /// through the filter, or the audio device is not running, there is
  /// nothing to fade and the filter is removed at once; a fade that cannot
  /// end (the device stops meanwhile) is given up shortly after its time.
  ///
  /// The returned future completes when the filter has been removed, or
  /// when it has been activated again. Without [fade] that happens before
  /// this method returns, so the future does not need to be awaited.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [SoLoudCppException] if the filter is not active.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  Future<void> deactivate({Duration fade = Duration.zero}) =>
      filterType.deactivate(soundHash, busId, fade: fade);

  /// Returns `-1` if the filter is not active. Otherwise, returns
  /// the index of this filter: its position in the order the active filters
  /// process the audio, `0` first.
  int get index => filterType.isActive(soundHash, busId);

  /// Checks whether this filter is active.
  bool get isActive => index >= 0;
}

/// These classes are not exposed to the APIs. They are used internally in
/// [AudioSource.filters] and [SoLoud.filters].

/// Filters instance used in [AudioSource.filters]. This differentiate from the
/// below [FiltersGlobal] class for the required [SoundHash] parameter used to
/// add a filter to that specific [AudioSource].
final class FiltersSingle {
  /// The class to get access to all the filters available to sounds.
  /// At least [soundHash] or [busId] must be provided.
  const FiltersSingle({this.soundHash, this.busId})
    : assert(
        soundHash != null || busId != null,
        'At least soundHash or busId must be provided',
      );

  /// The unique hash code of the sound.
  final SoundHash? soundHash;

  /// The unique id of the bus.
  final int? busId;

  /// The `Bass Boost` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/bassboostfilter.html)
  BassBoostSingle get bassBoostFilter => BassBoostSingle(soundHash, busId);

  /// The `Biquad Resonant` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/biquadfilter.html)
  BiquadResonantSingle get biquadResonantFilter =>
      BiquadResonantSingle(soundHash, busId);

  /// The old name of [biquadResonantFilter].
  @Deprecated('Use biquadResonantFilter, the same name as the global filter')
  BiquadResonantSingle get biquadFilter => biquadResonantFilter;

  /// The `Echo` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/echofilter.html)
  EchoSingle get echoFilter => EchoSingle(soundHash, busId);

  /// The `Flanger` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/flangerfilter.html)
  FlangerSingle get flangerFilter => FlangerSingle(soundHash, busId);

  /// The `Freeverb` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/freeverbfilter.html)
  ///
  /// **IMPORTANT**: freeverb supports only 2 channels. So using freeverb as
  /// global filter, the engine should be inited using the default 2 channels
  /// and when using it as sound filter the sound must be with 2 channels.
  FreeverbSingle get freeverbFilter => FreeverbSingle(soundHash, busId);

  /// The `Lofi` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/lofifilter.html)
  LofiSingle get lofiFilter => LofiSingle(soundHash, busId);

  /// The `Robotize` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/robotizefilter.html)
  RobotizeSingle get robotizeFilter => RobotizeSingle(soundHash, busId);

  /// The `Wave Shaper` filter for this sound.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/waveshaperfilter.html)
  WaveShaperSingle get waveShaperFilter => WaveShaperSingle(soundHash, busId);

  /// The `Pitch Shift` filter for this sound.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/pitch_shift_filter.cpp#L16)
  PitchShiftSingle get pitchShiftFilter => PitchShiftSingle(soundHash, busId);

  /// The `Limiter` filter for this sound.
  ///
  /// **Parameters**:
  /// - `wet`: Wet/dry mix ratio, 1.0 means fully wet, 0.0 means fully dry
  ///
  /// - `threshold`: The threshold in dB. Signals above this level are reduced
  /// in gain. A lower value means more aggressive limiting.
  ///
  /// - `outputCeiling`: The maximum output level in dB (should be < 0dB to
  /// prevent clipping)
  ///
  /// - `kneeWidth`: The width of the knee in dB. A larger value results in a
  /// softer transition into limiting.
  ///
  /// - `attackTime`: The attack time in milliseconds (0.1 to 200, default 1).
  /// It is the look-ahead window over which the gain reduction ramps in
  /// before a peak above the threshold, and it delays the signal by the same
  /// time.
  ///
  /// - `releaseTime`: The release time in milliseconds. Determines how quickly
  /// the gain reduction recovers after a signal drops below the threshold.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/limiter.cpp)
  LimiterSingle get limiterFilter => LimiterSingle(soundHash, busId);

  /// The `Compressor` filter for this sound.
  ///
  /// **Parameters**:
  /// 'wet`: Mix between original (dry) and compressed (wet) signal. 0.0 = 100%
  /// dry, 1.0 = 100% wet.
  ///
  /// `threshold`: The threshold in dB at which compression starts. Values
  /// lower than the threshold will be compressed.
  ///
  /// `makeupGain`: The make-up gain in dB applied to the compressed signal
  /// to compensate for loss in volume due to compression.
  ///
  /// `kneeWidth`: The width in dB of the soft knee where compression smoothly
  /// begins to take effect. A larger value smooths compression.
  ///
  /// `ratio`: The compression ratio. The amount by which input exceeding the
  /// threshold will be reduced. For example, 4:1 reduces 4 dB of input to 1 dB.
  ///
  /// `attackTime`: The time in ms for the compressor to react to a sudden
  /// increase in input level.
  ///
  /// `releaseTime`: The time in ms for the compressor to release the gain
  /// reduction after the input level falls below the threshold.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/compressor.cpp#L24)
  CompressorSingle get compressorFilter => CompressorSingle(soundHash, busId);

  /// The `Equalizer` filter used globally.
  ///
  /// **Parameters**:
  /// - `numBands`: the number of frequency bands (default: 3. 1 is the minimum
  ///   value and 64 is the maximum value)
  ///
  /// - `stftWindowSize`: the size of the FFT window (default: 1024, must be a
  ///   power of 2. 32 is the minimum value and 4096 is the maximum value).
  ///   A larger window size will provide more accurate frequency analysis but
  ///   will also increase the latency of the filter.
  ///
  /// - `bandGain`: the gain of each frequency band (default: 1. 0 means no
  ///   gain, values > 1. 0 increase the gain, values < 1. 0 decrease the gain)
  ///
  /// This filter is not documented in the SoLoud C++ lib, the source code is
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/soloud/src/filter/parametric_eq.cpp)
  ParametricEqSingle get parametricEqFilter =>
      ParametricEqSingle(soundHash, busId);

  /// The `Amplitude Modulator` filter for this sound.
  ///
  /// Bipolar amplitude modulation (ring modulation) with a carrier of
  /// selectable `waveform` (sine by default). At full wet the output is
  /// `input * carrier(t)`, which is `input * sin(2π * frequency * t)` for the
  /// sine: there is no DC bias on the carrier, so with the sine carrier a sine
  /// input at `f1` produces components at `frequency - f1` and
  /// `frequency + f1` instead of a tremolo.
  ///
  /// **Parameters**:
  /// - `wet`: Wet/dry mix ratio, 1.0 means fully modulated, 0.0 means fully
  /// dry (transparent).
  ///
  /// - `frequency`: The carrier frequency in Hz (0.1 to 20000, default 440).
  /// Requests at or above the Nyquist limit of the active sample rate are
  /// clamped just below it while processing.
  ///
  /// - `waveform`: The carrier waveform: 0 = sine (default), 1 = triangle,
  /// 2 = square, 3 = saw.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/amplitude_modulator_filter.cpp)
  AmplitudeModulatorSingle get amplitudeModulatorFilter =>
      AmplitudeModulatorSingle(soundHash, busId);

  /// Accesses a user-programmable real-time DSP filter slot (`0..7`) on this
  /// sound or mixing bus.
  ///
  /// Up to [CustomFilterSlot.maxSlots] (8) independent custom filters can be
  /// chained on the same scope.
  @experimental
  CustomFilterSingle customFilter(int slotIndex) =>
      CustomFilterSingle(slotIndex, soundHash, busId);

  /// All 8 [CustomFilterSingle] slots (`0..7`) available on this sound or bus.
  @experimental
  List<CustomFilterSingle> get customFilters =>
      List<CustomFilterSingle>.generate(
        CustomFilterSlot.maxSlots,
        (i) => CustomFilterSingle(i, soundHash, busId),
        growable: false,
      );
}

/// Filters instance used in [SoLoud.filters]. This differentiate from the
/// above [FiltersSingle] class for the unneeded [SoundHash] parameter because
/// the filter is managed globally.
final class FiltersGlobal {
  /// The class to get access to all the filters available globally.
  const FiltersGlobal();

  /// The `Bass Boost` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/bassboostfilter.html)
  BassBoostGlobal get bassBoostFilter => const BassBoostGlobal();

  /// The `Biquad Resonant` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/biquadfilter.html)
  BiquadResonantGlobal get biquadResonantFilter => const BiquadResonantGlobal();

  /// The `Echo` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/echofilter.html)
  EchoGlobal get echoFilter => const EchoGlobal();

  /// The `Flanger` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/flangerfilter.html)
  FlangerGlobal get flangerFilter => const FlangerGlobal();

  /// The `Freeverb` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/freeverbfilter.html)
  ///
  /// **IMPORTANT**: freeverb supports only 2 channels. So using freeverb as
  /// global filter, the engine should be inited using the default 2 channels
  /// and when using it as sound filter the sound must be with 2 channels.
  FreeverbGlobal get freeverbFilter => const FreeverbGlobal();

  /// The `Lofi` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/lofifilter.html)
  LofiGlobal get lofiFilter => const LofiGlobal();

  /// The `Robotize` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/robotizefilter.html)
  RobotizeGlobal get robotizeFilter => const RobotizeGlobal();

  /// The `Wave Shaper` filter used globally.
  ///
  /// This filter is documented in the SoLoud C++ lib docs web page
  /// [here](https://solhsa.com/soloud/waveshaperfilter.html)
  WaveShaperGlobal get waveShaperFilter => const WaveShaperGlobal();

  /// The `Pitch Shift` filter used globally.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/pitch_shift_filter.cpp#L16)
  PitchShiftGlobal get pitchShiftFilter => const PitchShiftGlobal();

  /// The `Limiter` filter used globally.
  ///
  /// **Parameters**:
  /// - `wet`: Wet/dry mix ratio, 1.0 means fully wet, 0.0 means fully dry
  ///
  /// - `threshold`: The threshold in dB. Signals above this level are reduced
  /// in gain. A lower value means more aggressive limiting.
  ///
  /// - `outputCeiling`: The maximum output level in dB (should be < 0dB to
  /// prevent clipping)
  ///
  /// - `kneeWidth`: The width of the knee in dB. A larger value results in a
  /// softer transition into limiting.
  ///
  /// - `attackTime`: The attack time in milliseconds (0.1 to 200, default 1).
  /// It is the look-ahead window over which the gain reduction ramps in
  /// before a peak above the threshold, and it delays the signal by the same
  /// time.
  ///
  /// - `releaseTime`: The release time in milliseconds. Determines how quickly
  /// the gain reduction recovers after a signal drops below the threshold.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/limiter.cpp#L20)
  LimiterGlobal get limiterFilter => const LimiterGlobal();

  /// The `Compressor` filter used globally.
  ///
  /// **Parameters**:
  /// 'wet`: Mix between original (dry) and compressed (wet) signal. 0.0 = 100%
  /// dry, 1.0 = 100% wet.
  ///
  /// `threshold`: The threshold in dB at which compression starts. Values
  /// lower than the threshold will be compressed.
  ///
  /// `makeupGain`: The make-up gain in dB applied to the compressed signal
  /// to compensate for loss in volume due to compression.
  ///
  /// `kneeWidth`: The width in dB of the soft knee where compression smoothly
  /// begins to take effect. A larger value smooths compression.
  ///
  /// `ratio`: The compression ratio. The amount by which input exceeding the
  /// threshold will be reduced. For example, 4:1 reduces 4 dB of input to 1 dB.
  ///
  /// `attackTime`: The time in ms for the compressor to react to a sudden
  /// increase in input level.
  ///
  /// `releaseTime`: The time in ms for the compressor to release the gain
  /// reduction after the input level falls below the threshold.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/compressor.cpp#L24)
  CompressorGlobal get compressorFilter => const CompressorGlobal();

  /// The `Equalizer` filter used globally.
  ///
  /// **Parameters**:
  /// - `numBands`: the number of frequency bands (default: 3. 1 is the minimum
  ///   value and 64 is the maximum value)
  ///
  /// - `stftWindowSize`: the size of the FFT window (default: 1024, must be a
  ///   power of 2. 32 is the minimum value and 4096 is the maximum value).
  ///   A larger window size will provide more accurate frequency analysis but
  ///   will also increase the latency of the filter.
  ///
  /// - `bandGain`: the gain of each frequency band (default: 1. 0 means no
  ///   gain, values > 1. 0 increase the gain, values < 1. 0 decrease the gain)
  ///
  /// This filter is not documented in the SoLoud C++ lib, the source code is
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/soloud/src/filter/parametric_eq.cpp)
  ParametricEqGlobal get parametricEqFilter => const ParametricEqGlobal();

  /// The `Amplitude Modulator` filter used globally.
  ///
  /// Bipolar amplitude modulation (ring modulation) with a carrier of
  /// selectable `waveform` (sine by default). At full wet the output is
  /// `input * carrier(t)`, which is `input * sin(2π * frequency * t)` for the
  /// sine: there is no DC bias on the carrier, so with the sine carrier a sine
  /// input at `f1` produces components at `frequency - f1` and
  /// `frequency + f1` instead of a tremolo.
  ///
  /// **Parameters**:
  /// - `wet`: Wet/dry mix ratio, 1.0 means fully modulated, 0.0 means fully
  /// dry (transparent).
  ///
  /// - `frequency`: The carrier frequency in Hz (0.1 to 20000, default 440).
  /// Requests at or above the Nyquist limit of the active sample rate are
  /// clamped just below it while processing.
  ///
  /// - `waveform`: The carrier waveform: 0 = sine (default), 1 = triangle,
  /// 2 = square, 3 = saw.
  ///
  /// This filter is not part of SoLoud C++ lib and the source code can be found
  /// [here](https://github.com/alnitak/flutter_soloud/blob/main/src/filters/amplitude_modulator_filter.cpp)
  AmplitudeModulatorGlobal get amplitudeModulatorFilter =>
      const AmplitudeModulatorGlobal();

  /// Accesses a user-programmable real-time DSP filter slot (`0..7`) on the
  /// global mixer.
  ///
  /// Up to [CustomFilterSlot.maxSlots] (8) independent custom filters can be
  /// chained globally.
  @experimental
  CustomFilterGlobal customFilter(int slotIndex) =>
      CustomFilterGlobal(slotIndex);

  /// All 8 [CustomFilterGlobal] slots (`0..7`) available on the global mixer.
  @experimental
  List<CustomFilterGlobal> get customFilters =>
      List<CustomFilterGlobal>.generate(
        CustomFilterSlot.maxSlots,
        CustomFilterGlobal.new,
        growable: false,
      );
}

/// Common class for single and global filters.
class FilterParam {
  /// Every filter parameter values can be set/get/fade/oscillate.
  FilterParam(
    this._soundHandle,
    this._busId,
    this._type,
    this._attributeId,
    this._min,
    this._max,
  ) : _ofSource = false;

  /// A parameter of a filter that belongs to a sound or to a bus
  /// ([FiltersSingle]): it needs a target, the handle of a voice of the sound
  /// or the bus, and throws [ArgumentError] when used without one (it would
  /// otherwise address the global filter of the same type).
  ///
  /// Used by the filter classes of this package, not by app code.
  @internal
  FilterParam.ofSource(
    this._soundHandle,
    this._busId,
    this._type,
    this._attributeId,
    this._min,
    this._max,
  ) : _ofSource = true;

  final bool _ofSource;

  /// Throws [ArgumentError] if this parameter belongs to the filter of a
  /// sound and no voice handle was given.
  @internal
  @protected
  void checkTarget() {
    if (_ofSource && _soundHandle == null && _busId == null) {
      throw ArgumentError.notNull('soundHandle');
    }
  }

  final SoundHandle? _soundHandle;
  final int? _busId;
  final FilterType _type;
  final int _attributeId;
  final double _min;
  final double _max;

  /// The filter type this parameter belongs to.
  FilterType get type => _type;

  /// The attribute/parameter index.
  int get attributeId => _attributeId;

  /// Minimum value allowed for this parameter.
  double get min => _min;

  /// Maximum value allowed for this parameter.
  double get max => _max;

  /// Get the parameter value.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// [FiltersSingle] on the Web platform.
  /// Throws [SoLoudFilterNotFoundException] if the filter is not active.
  /// Throws [SoLoudInvalidParameterException] if the parameter index is not
  /// valid for the filter.
  /// Throws another [SoLoudCppException] if the value can't be read for a
  /// different reason, for example an invalid voice handle.
  double get value {
    checkTarget();
    if (_kIsWeb && _soundHandle != null) {
      throw const SoLoudFilterForSingleSoundOnWebDartException();
    }
    final ret = SoLoudController().soLoudFFI.getFilterParams(
      handle: _soundHandle,
      busId: _busId,
      _type,
      _attributeId,
    );

    if (ret.error != PlayerErrors.noError) {
      Logger(
        'flutter_soloud.${_type.name}Filter',
      ).severe(() => 'get value: ${ret.error}');
      throw SoLoudCppException.fromPlayerError(ret.error);
    }
    return ret.value;
  }

  bool _isPowerOfTwo(int val) => (val & (val - 1)) == 0;

  /// Set the parameter value.
  ///
  /// A value outside [min]..[max], or NaN, is not applied: a warning is
  /// logged and the parameter keeps its value.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// [FiltersSingle] on the Web platform.
  set value(double val) {
    checkTarget();
    if (_kIsWeb && _soundHandle != null) {
      throw const SoLoudFilterForSingleSoundOnWebDartException();
    }
    if (val.isNaN || val < _min || val > _max) {
      Logger(
        'flutter_soloud.${_type.name}Filter',
      ).warning(() => 'value [$val] out of accepted range [$_min, $_max]');
      return;
    }
    // Check if the filter is the parametric EQ and if we are setting
    // the `stftWindowSize` parameter it must be a power of 2 in [32-4096] range
    if (_type == FilterType.parametricEq &&
        _attributeId == ParametricEqParam.stftWindowSize) {
      if (!_isPowerOfTwo(val.toInt()) || val < 32 || val > 4096) {
        Logger('flutter_soloud.${_type.name}Filter').warning(
          () =>
              'value [$val] out of accepted range [32, 4096] or '
              'not a power of 2',
        );
        return;
      }
    }

    final error = SoLoudController().soLoudFFI.setFilterParams(
      handle: _soundHandle,
      busId: _busId,
      _type,
      _attributeId,
      val,
    );
    if (error != PlayerErrors.noError) {
      Logger(
        'flutter_soloud.${_type.name}Filter',
      ).severe(() => 'set value: $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Fade a parameter value to a new value [to] in [time] time duration.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// [FiltersSingle] on the Web platform.
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  void fadeFilterParameter({required double to, required Duration time}) {
    checkTarget();
    _type.fadeFilterParameter(_soundHandle, _busId, _attributeId, to, time);
  }

  /// Oscillate a parameter value from [from] value to a new value [to]
  /// in [time] time duration.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// [FiltersSingle] on the Web platform.
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  void oscillateFilterParameter({
    required double from,
    required double to,
    required Duration time,
  }) {
    checkTarget();
    _type.oscillateFilterParameter(
      _soundHandle,
      _busId,
      _attributeId,
      from,
      to,
      time,
    );
  }
}

/// The different types of audio filters.
/// WARNING: Keep these in sync with `src/enums.h`.
enum FilterType {
  /// A biquad resonant filter.
  biquadResonantFilter,

  /// An echo filter.
  echoFilter,

  /// A lo-fi filter.
  lofiFilter,

  /// A flanger filter.
  flangerFilter,

  /// A bass-boost filter.
  bassboostFilter,

  /// A wave shaper filter.
  waveShaperFilter,

  /// A robotize filter.
  robotizeFilter,

  /// A reverb filter.
  freeverbFilter,

  /// A pitch shift filter.
  pitchShiftFilter,

  /// A limiter filter.
  limiterFilter,

  /// A compressor filter.
  compressorFilter,

  /// A parametric N bands equalizer filter.
  parametricEq,

  /// A sine ring (bipolar amplitude) modulator filter.
  amplitudeModulatorFilter,

  /// A user-programmable custom DSP filter.
  @experimental
  customFilter;

  @override
  String toString() => switch (this) {
    FilterType.biquadResonantFilter => 'Biquad Resonant',
    FilterType.echoFilter => 'Echo',
    FilterType.lofiFilter => 'Lofi',
    FilterType.flangerFilter => 'Flanger',
    FilterType.bassboostFilter => 'Bassboost',
    FilterType.waveShaperFilter => 'Wave Shaper',
    FilterType.robotizeFilter => 'Robotize',
    FilterType.freeverbFilter => 'Freeverb',
    FilterType.pitchShiftFilter => 'Pitchshift',
    FilterType.limiterFilter => 'Limiter',
    FilterType.compressorFilter => 'Compressor',
    FilterType.parametricEq => 'Parametric EQ',
    FilterType.amplitudeModulatorFilter => 'Amplitude Modulator',
    FilterType.customFilter => 'Custom Filter',
  };

  /// The number of parameters this filter owns.
  int get numParameters => switch (this) {
    FilterType.biquadResonantFilter => 4,
    FilterType.echoFilter => 4,
    FilterType.lofiFilter => 3,
    FilterType.flangerFilter => 3,
    FilterType.bassboostFilter => 2,
    FilterType.waveShaperFilter => 2,
    FilterType.robotizeFilter => 3,
    FilterType.freeverbFilter => 5,
    FilterType.pitchShiftFilter => 3,
    FilterType.limiterFilter => 6,
    FilterType.compressorFilter => 7,
    FilterType.parametricEq => 195,
    FilterType.amplitudeModulatorFilter => 3,
    FilterType.customFilter => 8,
  };

  /// Activate this filter. If [soundHash] is null this filter is applied
  /// globally, else to the given [soundHash]. [index] is its position in the
  /// stack (see [FilterBase.activate]); null adds it last. [fade] is the
  /// time of its fade in.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  @internal
  void activate(
    SoundHash? soundHash,
    int? busId, {
    int? index,
    Duration fade = Duration.zero,
  }) {
    if (_kIsWeb && soundHash != null) {
      throw const SoLoudFilterForSingleSoundOnWebDartException();
    }
    if (fade.isNegative) {
      throw ArgumentError.value(fade, 'fade', 'must not be negative');
    }
    final error = SoLoudController().soLoudFFI.addFilter(
      this,
      soundHash: soundHash ?? const SoundHash.invalid(),
      busId: busId,
      index: index ?? -1,
      fade: fade,
    );
    if (error != PlayerErrors.noError) {
      Logger.root.severe(
        () =>
            '$name activate() '
            '${soundHash == null ? 'global ' : 'single '} filter: $error',
      );
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Moves this active filter to [index] in its stack (see
  /// [FilterBase.moveTo]). [customFilterId] is the slot of a custom filter.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  @internal
  void move(
    SoundHash? soundHash,
    int? busId,
    int index, {
    int customFilterId = 0,
  }) {
    if (_kIsWeb && soundHash != null) {
      throw const SoLoudFilterForSingleSoundOnWebDartException();
    }
    final error = SoLoudController().soLoudFFI.moveFilter(
      this,
      index,
      soundHash: soundHash ?? const SoundHash.invalid(),
      busId: busId,
      customFilterId: customFilterId,
    );
    if (error != PlayerErrors.noError) {
      Logger.root.severe(() => '$name moveTo($index): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Checks whether this filter is active.
  ///
  /// Returns `-1` if the filter is not active. Otherwise, returns
  /// the index of the given filter.
  @internal
  int isActive(SoundHash? soundHash, int? busId) => SoLoudController().soLoudFFI
      .isFilterActive(this, soundHash: soundHash, busId: busId)
      .index;

  /// Deactivate this filter. If [soundHash] is null this filter is removed
  /// globally, else from the given [soundHash]. With [fade] greater than
  /// zero it fades out first (see [FilterBase.deactivate]).
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [ArgumentError] if [fade] is negative.
  @internal
  Future<void> deactivate(
    SoundHash? soundHash,
    int? busId, {
    Duration fade = Duration.zero,
  }) {
    return deactivateFilter(
      this,
      soundHash,
      busId,
      fade: fade,
      remove: () {
        final error = SoLoudController().soLoudFFI.removeFilter(
          this,
          soundHash: soundHash ?? const SoundHash.invalid(),
          busId: busId ?? 0,
        );
        if (error != PlayerErrors.noError) {
          final scope = soundHash == null
              ? (busId == null ? 'global ' : 'bus ')
              : 'single ';
          Logger.root.severe(() => '$name deactivate() $scope filter: $error');
          throw SoLoudCppException.fromPlayerError(error);
        }
      },
    );
  }

  /// Fade a parameter with index [attributeId], to a value [to] in [time] time.
  /// If [soundHandle] is null the fade is applied to this global filter else
  /// to the given sound handle.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [ArgumentError] if [to] is NaN or infinite.
  @internal
  void fadeFilterParameter(
    SoundHandle? soundHandle,
    int? busId,
    int attributeId,
    double to,
    Duration time,
  ) {
    if (_kIsWeb && soundHandle != null) {
      throw const SoLoudFilterForSingleSoundOnWebDartException();
    }
    if (!SoLoud.instance.isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(to, 'to');
    final error = SoLoudController().soLoudFFI.fadeFilterParameter(
      this,
      attributeId,
      to,
      time.toDouble(),
      handle: soundHandle,
      busId: busId,
    );
    if (error != PlayerErrors.noError) {
      Logger.root.severe(() => 'fadeFilterParameter(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }

  /// Oscillate a parameter with index [attributeId], to a value [to] in
  /// [time] time.
  /// If [soundHandle] is null the fade is applied to this global filter else
  /// to the given sound handle.
  ///
  /// Throws [SoLoudFilterForSingleSoundOnWebDartException] if trying to use
  /// a filter for a single sound on the Web platform.
  ///
  /// Throws [ArgumentError] if [from] or [to] is NaN or infinite.
  @internal
  void oscillateFilterParameter(
    SoundHandle? soundHandle,
    int? busId,
    int attributeId,
    double from,
    double to,
    Duration time,
  ) {
    if (_kIsWeb && soundHandle != null) {
      throw const SoLoudFilterForSingleSoundOnWebDartException();
    }
    if (!SoLoud.instance.isInitialized) {
      throw const SoLoudNotInitializedException();
    }
    checkFinite(from, 'from');
    checkFinite(to, 'to');
    final error = SoLoudController().soLoudFFI.oscillateFilterParameter(
      this,
      attributeId,
      from,
      to,
      time.toDouble(),
      handle: soundHandle,
      busId: busId,
    );
    if (error != PlayerErrors.noError) {
      Logger.root.severe(() => 'oscillateFilterParameter(): $error');
      throw SoLoudCppException.fromPlayerError(error);
    }
  }
}
