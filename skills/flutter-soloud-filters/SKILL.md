---
name: flutter-soloud-filters
version: 17
description: Teaches correct use of flutter_soloud's 14 DSP filters (echo, freeverb, biquad low/high/band-pass, bassboost, flanger, waveShaper, lofi, robotize, pitchShift, limiter, compressor, parametricEq, amplitudeModulator, multi-instance customFilter) at global, per-sound and per-bus scope (activation, the order of the chain with activate(index:) and moveTo, FilterParam value/fade/oscillate, exceptions and per-platform limits). Use when the user asks for audio effects, reverb or echo for caves and halls, a muffled/underwater/pause-menu/behind-a-wall sound, an equalizer, pitch shifting or time stretching, compression, radio/robot/lo-fi voices, ring modulation, or when many simultaneous sounds distort or clip (limiter), when a filter must go before or after another (an equalizer in front of a limiter), and when code steps a filter value from a Timer or uses per-sound filters on web.
---

flutter_soloud exposes the SoLoud engine's filter graph as typed Dart objects. Filters live at three scopes — global output (`SoLoud.instance.filters`), a single loaded sound (`audioSource.filters`), and a mixing bus (`bus.filters`). Every filter is activated with `activate()` and tuned through `FilterParam` objects (`param.value`, `fadeFilterParameter`, `oscillateFilterParameter`). The three scopes spell parameter access differently (getter, method with the voice handle, method without arguments): see "The API shape". There is no "node graph" to wire like the Web Audio API and no per-player effect config like just_audio — you activate a filter, then mutate its parameters live.

## Minimal example

```dart
import 'package:flutter_soloud/flutter_soloud.dart';

Future<void> main() async {
  await SoLoud.instance.init();

  // Global echo on the whole output.
  final echo = SoLoud.instance.filters.echoFilter;
  echo.activate();
  echo.delay.value = 0.2; // seconds
  echo.decay.value = 0.7;

  // Per-sound filter: activate on the source, then set the
  // parameters of each playing voice through its handle.
  final sound = await SoLoud.instance.loadAsset('assets/audio/track.mp3');
  sound.filters.pitchShiftFilter.activate();
  final handle = SoLoud.instance.play(sound, looping: true);
  sound.filters.pitchShiftFilter.semitones(soundHandle: handle).value = 3;
}
```

## The API shape

- `SoLoud.instance.filters` → `FiltersGlobal`. Getters: `biquadResonantFilter`, `echoFilter`, `lofiFilter`, `flangerFilter`, `bassBoostFilter`, `waveShaperFilter`, `robotizeFilter`, `freeverbFilter`, `pitchShiftFilter`, `limiterFilter`, `compressorFilter`, `parametricEqFilter`, `amplitudeModulatorFilter`, plus method `customFilter(int slotIndex)` (`0..7`). Params are **getters**: `filters.echoFilter.delay.value = 0.2`.
- `audioSource.filters` → `FiltersSingle`. Same filters and the same getter names (`biquadFilter` is the deprecated old name of `biquadResonantFilter` here). Params are **methods taking the playing voice's handle**: `sound.filters.echoFilter.delay(soundHandle: handle).value = 0.2`. Each voice has its own parameter values, starting from the defaults: set them after every `play()`. Not available on web.
- `bus.filters` → the same `FiltersSingle` class on a `Bus` from `SoLoud.instance.createMixingBus()`. Params are **methods called without arguments**: `bus.filters.echoFilter.delay().value = 0.2`. They work only once the bus is playing (`bus.playOnEngine()`); `activate()` can come before. Works on web. See **flutter-soloud-mixing-bus**.
- `FilterBase`: `activate({int? index, Duration fade})`, `moveTo(int index)`, `deactivate({Duration fade})`, `isActive` (bool), `index` (position in the chain, `0` first, `-1` when inactive), `filterType`. The active filters of a scope process the audio in `index` order. `activate()` adds the filter last; `activate(index: 0)` puts it first and the others move up by one; `moveTo(i)` moves an active filter, which keeps its parameter values and its running fades and oscillations (since 5.5.0). Since 5.5.3 `activate(fade:)` and `deactivate(fade:)` fade the filter in and out instead of switching it at once, and `deactivate` returns a `Future<void>` that completes when the filter has been removed (without `fade` that is before it returns: no `await` needed). Since 5.4.2 these types are exported by `package:flutter_soloud/flutter_soloud.dart`, so a filter or a parameter can be kept in a typed field or passed to a function: `FilterBase`, `FilterParam`, `FiltersGlobal`, `FiltersSingle`, each filter class (`EchoGlobal` for the global scope, `EchoSingle` for a sound or a bus, and so on) and the parameter enums the `queryXxx` getters return (`EchoEnum`, `LimiterEnum`, ...).
- `FilterParam`: `double get value` / `set value(double)`, `min`, `max`, `fadeFilterParameter({required double to, required Duration time})`, `oscillateFilterParameter({required double from, required double to, required Duration time})`.
- `queryXxx` getters on each filter (e.g. `filters.echoFilter.queryDelay`) expose the parameter's `min`, `max`, `def` (default) and a human-readable `toString()`: use these for slider ranges instead of hardcoding. `parametricEqFilter` and `customFilter` have none: use `param.min`/`param.max` (EQ ranges are in the table below) and your own `CustomFilterParamSpec`s.

Which params matter for the common use (full table in `references/filter-parameters.md`):

| Filter | Key params (range, default) |
|---|---|
| echo | `delay` 0.001–3 s (0.3), `decay` 0.001–1 (0.7), `filter` 0–1 (0) |
| freeverb | `roomSize` 0–1 (0.5), `damp` 0–1 (0.5), `width` 0–1 (1), `freeze` 0–1 (0) |
| biquadResonant | `type` 0/1/2 = lowpass/highpass/bandpass (0), `frequency` 10–20000 Hz (1000), `resonance` 0.1–20 (2) |
| lofi | `samplerate` 100–22000 (4000), `bitdepth` 0.5–16 (3) |
| flanger | `delay` 0.001–0.1 s (0.005), `freq` 0.001–100 Hz (10) |
| bassboost | `boost` 0–10 (2) |
| waveShaper | `amount` −1–1 (0) |
| robotize | `frequency` 0.1–100 Hz (30), `waveform` 0–6 (0), the index of the first 7 `WaveForm` values: square, saw, sin, triangle, bounce, jaws, humps |
| pitchShift | `shift` 0.1–3 (1), `semitones` −39.86–19.02 (0); linked: `semitones = 12 * log2(shift)`, setting one updates the other |
| limiter | `threshold` −60–0 dB (−3), `outputCeiling` −60–0 dB (−1), `attackTime` 0.1–200 ms (1), `releaseTime` 1–1000 ms (50), `kneeWidth` 0–30 dB (6) |
| compressor | `threshold` −80–0 dB (−6), `ratio` 1–10 (3), `makeupGain` −40–40 dB (0), `attackTime` 0–100 ms (10), `releaseTime` 0–1000 ms (100), `kneeWidth` 0–40 dB (2) |
| parametricEq | `numBands` 1–64 (3), `stftWindowSize` 32–4096 power of two (1024), `bandGain(i)` 0–4 (1), `bandFreq(i)` 10–24000 Hz, `bandQ(i)` 0.1–20; `i` in 0..63; transparent while every gain is 1 |
| amplitudeModulator | `frequency` 0.1–20000 Hz (440), `waveform` 0–3 (0 = Sine, 1 = Triangle, 2 = Square, 3 = Saw); bipolar amplitude modulation, clamped below Nyquist at runtime |
| customFilter(id) | `wet` 0–1 (1), `param(1)`..`param(15)` user-defined via `configureParameters(specs)`, up to 8 independent slots (`0..7`) per scope (see **flutter-soloud-custom-dsp** and **flutter-soloud-realtime-dsp**) |

Every filter also has `wet` (0–1, default 1): 1 = fully processed, 0 = dry passthrough.

Recipes:

```dart
// Anti-clip safety: global limiter with defaults is usually enough.
// It must sit last in the chain.
final limiter = SoLoud.instance.filters.limiterFilter;
limiter.activate();

// A filter added later goes in front of it with an index (5.5.0):
SoLoud.instance.filters.parametricEqFilter.activate(index: limiter.index);

// Taming many simultaneous loud voices (from example/lib/filters/compressor.dart):
final comp = SoLoud.instance.filters.compressorFilter;
comp.activate();
comp.threshold.value = -6;   // dB
comp.ratio.value = 3;
comp.attackTime.value = 10;  // ms
comp.releaseTime.value = 100;

// Muffle everything (pause menu, underwater): low-pass, cutoff ramped by the
// engine.
final lowPass = SoLoud.instance.filters.biquadResonantFilter;
lowPass.activate(); // type 0 = low-pass is the default
lowPass.frequency.fadeFilterParameter(
  to: 400,
  time: const Duration(milliseconds: 300),
);
// ...leaving the menu: glide the cutoff open past what is heard (the range
// tops out at 20000 Hz), then deactivate the filter.
lowPass.frequency.fadeFilterParameter(
  to: 20000,
  time: const Duration(milliseconds: 300),
);

// Time stretch without pitch change, with the filter (per-sound scope only):
sound.filters.pitchShiftFilter.timeStretch(handle, 1.25); // 25% faster, same pitch
// Global scope: do it manually — setRelativePlaySpeed(handle, speed) then
// pitchShiftFilter.shift.value = 1 / speed.
// Usually no filter is needed: play(sound, scale: 1.25,
// preservePitch: PreservePitchMode.speech) (or .music), or on a voice that
// plays setPreservePitch(handle, PreservePitchMode.speech) (or .music) then
// setRelativePlaySpeed (see flutter-soloud-playback).

// Parametric EQ (smooth bell curves, default 30 Hz .. 12 kHz):
final eq = SoLoud.instance.filters.parametricEqFilter;
eq.activate();
eq.numBands.value = 10;
eq.stftWindowSize.value = 2048; // must be a power of two, 32..4096
eq.bandGain(0).value = 2;       // boost lowest band
eq.bandFreq(0).value = 45;      // tune center frequency to 45 Hz
eq.bandQ(0).value = 1.5;        // tune Q factor
final hz = eq.bandFrequency(0); // reads current center frequency (45 Hz)
```

## Proactively recommend

When the user's request or existing code matches the left column, propose the
approach on the right in one or two sentences (what it is and what they gain),
then apply it if they agree or if they asked you to decide. Do not silently
rewrite working code, and do not propose it when the simpler call is enough.

| When you see | Recommend | Why |
|---|---|---|
| Many sounds at once distort or crackle (explosions, gunfire over music), or every `play()` volume is lowered by hand to avoid it | `SoLoud.instance.filters.limiterFilter.activate()`, last in the chain: activate it after the other global filters, and activate later ones in front of it with `activate(index: limiter.index)`; the defaults are enough | No clipping when voices pile up and quiet moments keep their level. Costs one of the 8 global filter slots; it only shapes the peaks, so a mix that is far too loud still needs lower volumes. |
| A muffled sound: underwater, pause menu, behind a wall or door, "hearing loss" after an explosion | `biquadResonantFilter` (global, or `bus.filters.biquadResonantFilter` on a music/SFX bus) as low-pass, with `frequency.fadeFilterParameter(to:, time:)` to enter and to glide back open (`to: 20000`) to leave | One filter on the mix or on a bus instead of separate muffled assets; the transition is ramped inside the engine. The cutoff reaches 20000 Hz, so the filter can glide fully open before `deactivate()`. |
| A click or pop when a filter is switched on or off, or a hand-made cure for it (`wet` faded to 0, a `Timer` or `Future.delayed`, then `deactivate()`) | `filter.activate(fade: const Duration(milliseconds: 20))` and `await filter.deactivate(fade: const Duration(milliseconds: 20))`; longer times (0.5 to 2 s) for a transition | The engine crossfades between the unfiltered and the filtered sound sample by sample, and removes the filter when the fade has ended. `wet` keeps its value, and nothing is left to restore. A `wet` fade moves once per audio buffer (about 46 ms by default), so a short one is a step. |
| A `Timer.periodic`, `AnimationController` or game-loop tick that writes `param.value` step by step (cutoff sweeps, wet fades, wobbles) | `param.fadeFilterParameter(to:, time:)` for a ramp, `param.oscillateFilterParameter(from:, to:, time:)` for a continuous sweep | The engine moves the value on the audio thread: no stepping that follows the UI frame rate, no jank when the UI isolate is busy, and one call instead of many. |
| Caves, halls, tunnels, a big room, a "distant" announcer | `echoFilter` (`delay`, `decay`) or `freeverbFilter` (`roomSize`, `damp`) on the SFX or voice bus, fading `wet` when the player enters and leaves (**flutter-soloud-mixing-bus**) | The space is applied to a whole category at once and can be turned up and down at runtime; no pre-baked reverb in the assets. freeverb needs stereo (engine with 2 channels, stereo sound). |
| `setRelativePlaySpeed` used to change only the pitch (voice variations, transposing music) or only the speed (podcast at 1.5x, slow motion that must not drop in pitch) | Speed at the same pitch, no filter: `preservePitch: PreservePitchMode.speech` on the play for speech, `PreservePitchMode.music` for music; on a voice that already plays, `SoLoud.instance.setPreservePitch(handle, PreservePitchMode.speech)` (or `.music`) before `setRelativePlaySpeed`. For pitch at the same duration: `pitchShiftFilter`, with `semitones`/`shift` | `setRelativePlaySpeed` alone changes both. The speech mode costs little CPU, but above ~2x it skips short hits in music; the music mode keeps chords and drums clean, costs more CPU and plays its first 60 ms at speed 1. The filter's `timeStretch(handle, speed)` does the same per sound, FFT-based: more CPU than the other filters (on Android consider `init(lowLatency: false)`), and late (120 ms at speed 1, 240 ms at 0.5x, 60 ms at 2x). |
| Radio, walkie-talkie, robot, alien or retro-console voices recorded as separate assets, or asked for as an effect | `lofiFilter` (`samplerate`, `bitdepth`), `robotizeFilter`, `amplitudeModulatorFilter` (ring modulation), `waveShaperFilter` (distortion) on that sound or on a voice bus | One clean recording serves every variant and the effect can be switched or faded at runtime; less asset size. |
| Dialogue drowned by effects, or very uneven loudness between assets, fixed by re-exporting files or by per-sound volume tables | `compressorFilter` on that bus or globally (`threshold`, `ratio`, `makeupGain`), activated before the limiter | Evens out the levels at runtime with one filter. It reduces dynamics on purpose: keep the ratio moderate for music. |
| The same filter activated on many `AudioSource`s of one category | A mixing bus with `bus.filters` (**flutter-soloud-mixing-bus**), or the global filter | One filter instance for the category costs less CPU than one per voice, and switches the whole category at once. |
| Filters deactivated and activated again only to change their order, or a limiter that is no longer last after another filter was added | `filter.moveTo(index)` to move one, `activate(index:)` to insert one at a position | One call, done at once on the audio thread: the filter keeps its parameter values, fades and oscillations, with no gap where the audio is unfiltered. Re-activating resets every parameter to its default. |

## Traps

- **Three spellings for a parameter.** Global: getter (`filters.echoFilter.wet.value`). Sound: method with the handle (`sound.filters.echoFilter.wet(soundHandle: handle).value`). Bus: method without arguments (`bus.filters.echoFilter.wet().value`). On a sound, a parameter used without `soundHandle` throws `ArgumentError` (it does not fall back to the global filter).
- **Per-sound parameters are per voice.** `activate()` on a sound reaches the voices already playing and the ones started later; every voice starts with the default parameter values, so set them after each `play()`. The filter set belongs to the `AudioSource`, not to a handle: all its voices get it.
- **Bus filter parameters need a playing bus.** Before `bus.playOnEngine()`, value/fade/oscillate throw `SoLoudSoundHandleNotFoundCppException`. `activate()`/`deactivate()` work at any time.
- **Per-sound filters work on web too** (5.7.0). `SoLoudFilterForSingleSoundOnWebDartException` is deprecated and no longer thrown: a `catch` for it, or a bus used only because the web had no per-sound filters, can go.
- **Max 8 filters per scope** (global, each sound, each bus). Each built-in type can be active once per scope; `customFilter(0..7)` slots are separate filters sharing the same 8. A second `activate()` throws `SoLoudFilterAlreadyAddedException`, a ninth filter throws `SoLoudMaxFilterNumberReachedException`.
- **What a `seek` does to the sound's filters (since 5.5.3).** The ones that play their input late (pitchShift, parametricEq, limiter, flanger, bassBoost) drop the audio from before the seek; the tail of an echo or a freeverb goes on. A custom filter or a VST3 effect is not told of the seek, and bus and global filters are not touched: the audio they hold still plays.
- **How a sound with filters ends (since 5.5.3).** The voice first plays what its late filters hold, so it ends (`handleIsNoMoreValid`, `allInstancesFinished`) later than its length: 120 ms with pitchShift (at another speed 120 ms divided by the speed: 240 ms at 0.5x), the look-ahead with the limiter, up to a window with parametricEq. `getPosition` stays at the end meanwhile. The tail of an echo or a freeverb is not waited for: it fades out with the sound. To let it ring, put the filter on a bus and play the sound there.
- **`deactivate(fade:)` has not removed the filter when it returns.** During the fade the filter is still active (`isActive` is true, it keeps its `index` and its place among the 8, its parameters can be read and set): `await` the future before code that needs the filter gone. `activate()` during the fade keeps the filter, with its parameter values, and fades it back in (at once without `fade`). Sounds that start during the fade out do not get the filter. With nothing playing through the filter, or with the audio device stopped, there is nothing to fade and the filter is removed at once. A custom filter keeps its callback until it is removed. A negative `fade` throws `ArgumentError`.
- **A filter must be active before touching its parameters.** Reading, setting, fading or oscillating a parameter of an inactive filter throws `SoLoudFilterNotFoundException`, and so does `deactivate()` on an inactive filter. Guard with `isActive`. `deactivate()` + `activate()` resets the parameters to their defaults.
- **Out-of-range and NaN `param.value` sets are ignored**: the setter logs a warning and returns without throwing. Check bounds with `param.min/max` or the `queryXxx` getters. `fadeFilterParameter`/`oscillateFilterParameter` throw `ArgumentError` for NaN or infinite targets; since 5.6.2 they bring a target outside `min`..`max` to the nearest of the two (not for `customFilter` parameters).
- **The filter classes are not exported.** `FilterParam`, `FilterBase`, `FiltersSingle`, `FiltersGlobal`, the per-filter classes and enums (`EchoGlobal`, `BiquadResonantEnum`, `ParametricEqParam`, ...) are not part of `package:flutter_soloud/flutter_soloud.dart` (only `FilterType` and the custom-filter classes are). Reach them through `SoLoud.instance.filters` / `sound.filters` / `bus.filters` and let Dart infer the types (`final echo = ...echoFilter;`); don't write those type names in fields or signatures, and don't import from `package:flutter_soloud/src/`.
- **Naming inconsistencies vs. intuition:** the biquad getter is `biquadResonantFilter` (`biquadFilter` on sounds and buses is deprecated); freeverb's damping param is `damp` (not `damping`); lofi's params are `samplerate`/`bitdepth` (all lowercase). Trust the code in `lib/src/filters/`.
- **freeverb is 2-channel only.** As a global filter, init the engine with the default 2 channels (don't pass `channels:` to `SoLoud.instance.init`); as a per-sound filter the sound itself must be stereo.
- **parametricEq `stftWindowSize` must be a power of two in 32..4096**, otherwise the set is ignored with a log warning. Larger window = more frequency accuracy, more latency and CPU. `bandGain(i)`/`bandFreq(i)`/`bandQ(i)` throw `ArgumentError` for `i` outside 0..63.
- **`timeStretch(handle, speed)` only compensates while `1 / speed` fits the `shift` range 0.1..3** (speed from 1/3 to 10). Outside it the shift set is ignored and the pitch follows the speed. Don't use it on a voice that keeps its pitch (`preservePitch` on its play, or `setPreservePitch`): the speed already keeps the pitch, and the filter's `1 / speed` shift then moves it (an octave down at 2x).
- **Engine state.** Before `init()`, `activate()` and `param.value` throw `SoLoudBackendNotInitedException`; fades and oscillations throw `SoLoudNotInitializedException`. `deinit()` (also the one inside a second `init()`) drops every filter, and `disposeAllSources()` deactivates all global filters: reactivate them afterwards.
- **Filter order matters:** the filters process in `index` order, which is the activation order unless `activate(index:)` or `moveTo(index)` changed it. Put gain-reducing filters (compressor, then limiter) last (tip from `example/lib/filters/limiter.dart`). `activate(index:)` takes `0` to the number of active filters, `moveTo` takes the index of an active filter: anything else throws `SoLoudInvalidParameterException`, and `moveTo` on an inactive filter throws `SoLoudFilterNotFoundException`. With `init(renderAheadFrames:)` the audio already mixed ahead keeps the old order, so a move is heard after the ring. With `init(renderAheadFrames:)` the global volume is applied before the global filters instead of after them, which a limiter or compressor can make audible.
- On Android, the default low-latency output profile leaves little CPU headroom for heavy filters (FFT pitch shift, large-EQ windows); pass `lowLatency: false` to `SoLoud.instance.init` if you hear underruns.

## More depth

- `references/filter-parameters.md` — every parameter of all 14 filters with min/max/default and the matching `queryXxx` getter.
- Custom synchronous DSP filters (`customFilter(id)`) are covered in depth by **flutter-soloud-custom-dsp** (`skills/flutter-soloud-custom-dsp/SKILL.md`) and **flutter-soloud-realtime-dsp** (`skills/flutter-soloud-realtime-dsp/SKILL.md`).
- Interactive demos in the plugin repo: `example/lib/filters/` (`amplitude_modulator.dart`, `compressor.dart`, `limiter.dart`, `parametric_eq.dart`, `pitchshift.dart`), `example/lib/realtime_audio/custom_dsp/`, and the automated examples under `example/tests/tests/` (`global_filters.dart`, `sound_filters.dart`, `equalizer_filter.dart`, `compressor_filter.dart`, `limiter_filter.dart`, `pitch_shifter_filter.dart`, `amplitude_modulator_filter.dart`).

## Keeping this skill current

This skill ships inside the flutter_soloud package, so upgrading flutter_soloud can carry a newer revision of it than the copy installed in the project. To check, run:

```sh
dart run flutter_soloud:skills --check
```

It reports the installed and bundled skill versions and exits non-zero when an update is available. Offer to update with `dart run flutter_soloud:skills` (which touches only the skills, never pubspec or build files).
