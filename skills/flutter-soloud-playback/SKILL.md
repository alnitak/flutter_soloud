---
name: flutter-soloud-playback
version: 28
description: Teaches everyday playback control in the flutter_soloud package — play()/playSource, pause/stop/seek, looping regions, play speed, playing backwards, scratching like a DJ, per-play pitch/volume variation, voice limit and protection, and voice groups. Use when the user asks to play a sound or sound effect, play the same sound many times (gunshots, footsteps, hits, UI clicks), loop music or an engine hum, pause/resume/stop playback or build a pause menu, seek or show position, loop a region of a track, change playback speed, play a sound in reverse, build a turntable or jog wheel that scratches a sound, or manage concurrent voices with flutter_soloud. For repeated sounds on a regular cadence, the lowest latency on a tap, or sample-accurate timing (playClocked, playScheduled), see flutter-soloud-scheduling.
---

flutter_soloud is not a "player object" API like audioplayers or just_audio. You load audio once into an `AudioSource` (the sample data, kept in RAM or on disk), then start any number of playing instances of it with `play()`. Each instance is a `SoundHandle` — an ephemeral voice that becomes invalid the moment it stops or ends. All control methods (`setPause`, `seek`, `setVolume`, ...) take a `SoundHandle`, not the source.

## Minimal example

```dart
import 'package:flutter_soloud/flutter_soloud.dart';

Future<void> main() async {
  await SoLoud.instance.init();

  final source = await SoLoud.instance.loadAsset('assets/music.mp3');

  // play() is synchronous and returns immediately.
  final handle = SoLoud.instance.play(
    source,
    volume: 0.8,
    pan: 0.0, // -1.0 left .. 0.0 center .. 1.0 right
  );

  await SoLoud.instance.seek(handle, const Duration(seconds: 10));
  SoLoud.instance.setPause(handle, true);   // pause
  SoLoud.instance.setPause(handle, false);  // resume
  await SoLoud.instance.stop(handle);       // completes when the voice really ends

  await SoLoud.instance.disposeSource(source);
}
```

## The API shape

All methods below live on the singleton `SoLoud.instance` and throw `SoLoudNotInitializedException` if called before `await SoLoud.instance.init()` completes.

### Starting playback

```dart
SoundHandle play(
  AudioSource sound, {
  int busId = 0,
  double volume = 1,
  double pan = 0,
  bool paused = false,
  bool looping = false,
  Duration loopingStartAt = Duration.zero,
  Duration? loopingEndAt,
  int? loopingStartOffsetAt,
  int? loopingEndOffsetAt,
  double scale = 1,
  bool reverse = false,
  Duration fadeIn = Duration.zero,
  PreservePitchMode? preservePitch,
})
```

- Synchronous and non-blocking — do **not** `await` it (unlike just_audio's `play()`).
- The sound starts at the beginning of the next output buffer (~0–46 ms at the default 2048-frame buffer / 44.1 kHz). The `AudioSource` stays loaded and replayable until `disposeSource()`.
- `scale` is the initial speed multiplier (1.0 = normal); available on all `play*` variants.
- `reverse: true` (all `play*` variants) starts the sound from its end and plays it backwards. A negative `scale` does the same. See "Playing backwards" below.
- `preservePitch` (a `PreservePitchMode`, `null` by default): the sound keeps its pitch from its first sample, and the speed changes only how fast it plays. See "Speed without a change of pitch" below. Also on `playClocked`, `playScheduled`, the 3D plays and the plays of a `Bus`.
- `volume`, `pan` or `scale` that is NaN or infinite throws `ArgumentError`.
- `fadeIn` (since 5.5.3, off by default) fades the sound in from silence over that time. A sound starts at full `volume` from its first sample, which clicks when that sample is not silence: a loop region that starts in the middle (`loopingStartAt`), a sound started `paused`, moved with `seek` and resumed. 10 to 20 ms are enough. It is not a volume fade: `getVolume` gives `volume` all along and `fadeVolume` can run at the same time. It is made once, not at every loop, and a sound started `paused` fades in when it is resumed. Also on `play3d`, `Bus.play` and `Bus.play3d`; a negative value throws `ArgumentError`.
- For the same sound repeated on a cadence (gunfire, footsteps), use `playClocked` / `playScheduled` from **flutter-soloud-scheduling**: they take the same parameters except `paused`, plus `repeatEvery`, which makes one voice repeat the sound at a fixed period until `stopRepeating(handle)` or `stop(handle)`.
- Max concurrent voices defaults to 16 (`setMaxActiveVoiceCount`).

```dart
Future<AudioSource> playSource({
  String? asset, String? file, String? url,  // exactly one
  LoadMode mode = LoadMode.disk,
  int busId = 0, double volume = 1, double pan = 0, bool paused = false,
  bool looping = false,
  Duration loopingStartAt = Duration.zero, Duration? loopingEndAt,
})
```

- Fire-and-forget load+play. Loads with `autoDispose: true`, so the source frees itself when playback ends.
- Returns the **`AudioSource`, not a `SoundHandle`** — you cannot control the voice afterwards. If you need pause/seek/stop, call `loadAsset()` + `play()` yourself.
- There is a load lag between the call and the audible start; don't use it for latency-sensitive one-shots.

### Pause / resume

```dart
SoLoud.instance.pauseSwitch(handle);        // toggle
SoLoud.instance.setPause(handle, true);     // pause
SoLoud.instance.setPause(handle, false);    // resume
final isPaused = SoLoud.instance.getPause(handle);

// No click: fade to silence, then pause; fade back in on resume.
const fade = Duration(milliseconds: 20);
SoLoud.instance.setPause(handle, true, fade: fade);
SoLoud.instance.setPause(handle, false, fade: fade);
SoLoud.instance.pauseSwitch(handle, fade: fade);
```

- Pausing cuts the sound where it is, and resuming starts it there at full level: both are heard as a click when the sound is loud at that point. `fade` (off by default, 10 to 20 ms are enough) fades the sound out before the pause, and in at the resume.
- The calls return at once. `getPause` reports the state that was asked for: `true` as soon as a pause with a fade is requested, while the sound still fades. During that fade the position still moves on and filters still run.
- A sound that is not heard (not started yet, at volume 0, or while the audio device is not running) is paused at once. Resuming during the fade out turns the fade back from where it is, so a quick pause and resume is not a gap.
- A resume without `fade` puts the sound back at full level at once, also during a fade out.
- The fade is not the volume of the handle: `getVolume` and `setVolume` are not affected. It works on a voice group and on the handle of a mixing bus too.

### Stopping

```dart
await SoLoud.instance.stop(handle);   // Future completes when the voice has actually ended
// No click: fade to silence, then stop. Completes after the fade.
await SoLoud.instance.stop(handle, fadeOut: const Duration(milliseconds: 20));
SoLoud.instance.stopAll();            // every voice, synchronous
SoLoud.instance.stopAudioSource(source);  // every voice playing that source
// No click for these too. They return at once; the voices end after the fade.
SoLoud.instance.stopAll(fadeOut: const Duration(milliseconds: 20));
SoLoud.instance.stopAudioSource(source, fadeOut: const Duration(milliseconds: 20));
```

- `stop()` awaits the native voice-ended event (with an internal ~300 ms fallback). Stopping an already-ended handle is a no-op, not an error.
- `stop()` cuts the sound where it is, which is heard as a click when the sound is loud at that moment. `fadeOut` (off by default, 10 to 20 ms are enough) fades it to silence first. A sound that is not heard (paused, not started yet, at volume 0) is stopped at once anyway, and a second `stop` during the fade never makes the sound last longer. It works on a voice group too. For a long, audible fade-out use `fadeVolume(handle, 0, d, thenStop: true)` (**flutter-soloud-volume-pan**).
- `stopAll` and `stopAudioSource` take the same `fadeOut`. They stay synchronous and do not wait for the fade: each voice ends, and emits `handleIsNoMoreValid`, when its fade is over. A sound played during the fade is not stopped.
- None of these dispose the source — it stays loaded and replayable. Use `disposeSource(source)` to free memory; it takes `fadeOut` too (**flutter-soloud-loading**).
- Do not confuse with `stopAudioDevice()`, which suspends the output device but leaves voices untouched.

### Position and seek

```dart
await SoLoud.instance.seek(handle, const Duration(seconds: 30));
// No click: fade to silence, move, fade back in. Completes when moved.
await SoLoud.instance.seek(
  handle,
  const Duration(seconds: 30),
  fade: const Duration(milliseconds: 20),
);
final pos = SoLoud.instance.getPosition(handle);      // play head of this voice
final len = SoLoud.instance.getLength(source);        // total length of the source
final t = SoLoud.instance.getStreamTime(handle);      // how long this voice has been playing
```

- `getLength` takes the **`AudioSource`**, not a handle. `getPosition`/`getStreamTime` take handles.
- `getPosition` returns zero once the handle has ended. To leave a seek bar where the sound ended, take `position` from the `handleIsNoMoreValid` event of `source.soundEvents` (since 5.5.3): the length of the sound if it played to its end, otherwise where it was stopped.
- Negative seek times are clamped to `Duration.zero`.
- `seek` returns a `Future<void>` (it returned nothing before 5.5.3). Without `fade` the sound is moved before the call returns: the `await` is there only for the `unawaited_futures` lint, `unawaited(...)` does as well. A sound that is fading out to a pause (`setPause` with a `fade`) is moved when it has been paused.
- A seek jumps from one point of the sound to another, which is often heard as a click. `fade` (off by default, 10 to 20 ms are enough) fades the sound out, moves it and fades it back in over the same time. The sound is moved after the fade out: until the future completes `getPosition` returns the old position, still moving on.
- Seeking again before the sound has been moved, as a slider does while it is dragged, only replaces the target: the sound is moved once, to the last position, and all the futures complete then. No debounce is needed.
- A sound that is not heard (paused, not started yet, at volume 0, or while the audio device is not running) is moved at once; a paused one fades in when it resumes. A sound that ends or is stopped during the fade out is not moved and the future completes with a `SoLoudInvalidParameterException`, as a seek of a sound that has ended throws one (since 5.6.1; it completed normally before). A future that is not awaited reports no error.
- For `BufferingType.released` streams, `getPosition` is meaningless — use `getStreamTimeConsumed(source)` instead.

### Looping

Loop regions are half-open: `[start, end)`. A `null` end means the source's natural end.

```dart
// At play time (preferred — applies from the first decoded sample):
final h = SoLoud.instance.play(
  source,
  looping: true,
  loopingStartAt: const Duration(seconds: 1),
  loopingEndAt: const Duration(seconds: 5), // exclusive
);
// Or frame offsets (mutually exclusive with the Duration params):
final h2 = SoLoud.instance.play(
  source,
  looping: true,
  loopingStartOffsetAt: 44100,
  loopingEndOffsetAt: 220500,
);

// On a live voice:
SoLoud.instance.setLooping(h, true);
SoLoud.instance.setLoopPoint(h, const Duration(seconds: 1));   // start
SoLoud.instance.setLoopEndPoint(h, const Duration(seconds: 5)); // null = natural end
final looping = SoLoud.instance.getLooping(h);
final start = SoLoud.instance.getLoopPoint(h);
Duration? end = SoLoud.instance.getLoopEndPoint(h);

// A region that the user marks anywhere, such as a passage to practise,
// clicks at the wrap; a few milliseconds of fade avoid it. Keep the default
// zero for sample instruments and music with prepared loop points.
SoLoud.instance.setLoopFadeTime(h, const Duration(milliseconds: 5));
```

Live `setLoopPoint`/`setLoopEndPoint` changes are reflected in the getters immediately but only apply to playback at the next source refill — up to ~512 already-decoded frames plus backend latency still use the old region. Pass the bounds to `play()` when they must hold from sample one.

### Playback speed

```dart
final h = SoLoud.instance.play(source, scale: 1.5); // initial speed
SoLoud.instance.setRelativePlaySpeed(h, 2.0);        // live change
final speed = SoLoud.instance.getRelativePlaySpeed(h);
```

Speed changes the effective sample rate, so the pitch moves with it. Faster = more CPU and memory; slower is cheaper.

#### Playing backwards

The direction is the sign of the speed (since 5.6.2):

```dart
final h = SoLoud.instance.play(cymbal, reverse: true); // from the end; same as scale: -1

// A voice that already plays turns where it is.
SoLoud.instance.setReverse(h, false);          // forwards again, same speed
SoLoud.instance.setRelativePlaySpeed(h, -1.5); // backwards at 1.5x
// Slows down, turns and speeds up again:
SoLoud.instance.fadeRelativePlaySpeed(h, 1, const Duration(milliseconds: 800));

final backwards = SoLoud.instance.getReverse(h); // getRelativePlaySpeed(h) < 0
```

- Only for a sound held decoded in memory: `LoadMode.memory` (the default, on the web too), or a buffer stream with `BufferingType.preserved`. With any other (`LoadMode.disk`, a released, pull or realtime stream, a waveform, a custom source, a `Bus` handle) `reverse`, `setReverse(h, true)` and every negative speed throw `SoLoudNotImplementedException`.
- Not together with `repeatEvery` or `preservePitch`: the same exception, whichever comes second.
- A preserved stream that still receives data can be turned while it plays: it goes back over what it has played. It can *start* backwards only when it has all its data: after `setDataIsEnded`, and once the last of it has been decoded.
- `getPosition` goes down, and the voice ends at 0 with the usual events. `seek` stays absolute.
- With `looping` it plays the region from its end to its start and wraps to the end. A voice turned before it has got to the region plays back to 0 first.
- It costs no memory (no reversed copy) and no extra CPU. The turn is heard at once; with filters on the sound up to 512 of its samples later.
- In a voice group the voices that can turn do, and the exception is thrown for the others.

#### Scratching like a DJ

A finger on the sound, as on a record (since 5.6.2). `scratchBegin` stops it, `scratchTo` moves it both ways at the pitch of the movement, `scratchEnd` lets it go back to its own speed and direction:

```dart
// A 33⅓ rpm record turns once every 1.8 s of the sound.
const turn = Duration(milliseconds: 1800);
const center = Offset(150, 150); // of a 300 x 300 disc
var position = Duration.zero;

final disc = Listener( // not a GestureDetector: it waits for the finger to move
  onPointerDown: (event) {
    position = SoLoud.instance.scratchBegin(handle);
  },
  onPointerMove: (event) {
    final to = event.localPosition - center;
    final from = to - event.localDelta;
    final turns = (to.direction - from.direction) / (2 * pi);
    position += turn * (turns - turns.roundToDouble()); // the short way round
    SoLoud.instance.scratchTo(handle, position, timeStamp: event.timeStamp);
  },
  onPointerUp: (event) => SoLoud.instance.scratchEnd(handle),
  onPointerCancel: (event) => SoLoud.instance.scratchEnd(handle),
  child: const SizedBox.square(dimension: 300, child: FlutterLogo()),
);
```

- Initialize with a small buffer and without the render-ahead ring: `init(bufferSize: 256)` (512 on the web). The sound follows the finger ~30 ms later, plus the device latency; ~65 ms with the default 2048. With `renderAheadFrames` the finger is heard only after the audio already mixed.
- Only the sounds that can play backwards (see above); `scratchBegin` throws `SoLoudNotImplementedException` for the others and for a voice with `repeatEvery` or `preservePitch`.
- The position is absolute: what `scratchBegin` returned plus all the finger has moved. Do not clamp it: below zero and past the end there is silence, and a voice that loops goes round its region both ways.
- Always pass `timeStamp: event.timeStamp`: the events come in bunches, and without it the pitch wavers. Several fingers: follow one `event.pointer`.
- While it is held a voice does not end, and a finger that stays still makes silence. `getPosition` is where the sound is. `setRelativePlaySpeed` and `setReverse` set what it will have once it is left; `seek` moves the sound under the finger. A paused voice moves in silence.
- `scratchEnd(handle, inertia: ...)` is the time to change the speed by 1 on the way back: 150 ms by default, 700 ms for a heavy turntable, `Duration.zero` for at once. Left past its end, a voice ends.
- A voice group handle moves all its voices as far, each from its place.

#### Speed without a change of pitch

To change the speed and keep the pitch, give the play a `preservePitch` mode: the voice keeps its pitch from its first sample. `PreservePitchMode.speech` is for speech (podcasts, audiobooks, voice messages), `PreservePitchMode.music` for music. On a voice that already plays, `setPreservePitch` turns it on with a mode and off with `null`:

```dart
final h = SoLoud.instance.play(
  podcast,
  scale: 1.5, // speed changes only the tempo
  preservePitch: PreservePitchMode.speech,
);
SoLoud.instance.setRelativePlaySpeed(h, 1.25); // still the same pitch
final on = SoLoud.instance.getPreservePitch(h);

// A song: chords, instruments and high notes stay clean.
SoLoud.instance.play(song, scale: 0.8, preservePitch: PreservePitchMode.music);

// A voice that already plays: on with the music mode, then off.
SoLoud.instance.setPreservePitch(handle, PreservePitchMode.music);
SoLoud.instance.setPreservePitch(handle, null);
```

- `preservePitch` is on `play`, `playClocked`, `playScheduled`, `play3d`, `play3dClocked`, `play3dScheduled` and the same plays of a `Bus`. It also holds for a scheduled voice and for one that starts in audio the render-ahead ring has already mixed, where `setPreservePitch` after the play would come too late. Prefer it to `play(paused: true)` + `setPreservePitch` + `setPause(false)`.

- Works with `setRelativePlaySpeed`, `fadeRelativePlaySpeed`, `oscillateRelativePlaySpeed` and `scale`; `getPosition`, loops and scheduled stops stay as without it, except that after a loop restarts, and in a buffer stream that keeps its data or repeats, `getPosition` can be up to ~31 ms of the sound further ahead of what is heard than without it (with the music mode ~160 ms at 1x, ~240 ms at 2x, ~0.4 s at 4x, ~0.75 s at 8x). The 3D Doppler effect still changes the pitch. Speed 1 plays the sound as it is (the music mode within rounding, with a 5 ms fade at its end). Can be switched on and off while playing, and the mode changed (speech to music without a gap, music to speech with a ~10 ms dip).
- No effect (warning in the log, `getPreservePitch` false) on a `Bus` handle, `setRealtimeStream`, `createCustomAudioSource`, and sounds below 8 kHz or above 192 kHz: a play with `preservePitch` of such a sound plays as without it. A `BufferType.auto` stream counts the rate of its data: one with no audio data yet, also after `resetBufferStream` or `resetPullBufferStream`, takes it without a warning, and it has no effect while its data is below 8 kHz or above 192 kHz (`getPreservePitch` false, still no warning). The music mode needs that format when it is turned on: turned on before the stream has decoded its first data, it stretches with the speech mode until turned on again.
- The speech mode (a modified [Sonic](https://github.com/waywardgeek/sonic)) skips short hits in music above ~2x and makes chords less clean: use the music mode for music. Speed limit: the sound's sample rate / 400 (110x at 44.1 kHz, 120x at 48 kHz, 20x at 8 kHz); above it, it plays at the limit while `getPosition` goes on at the speed set.
- The music mode ([Signalsmith Stretch](https://github.com/Signalsmith-Audio/signalsmith-stretch)) costs more CPU, starts each time (start, seek, turned on, a stream that ran out of data) with 60 ms at speed 1, and makes a change of speed heard 60 to 85 ms later (more below 44.1 kHz): `getPosition` follows what is heard. The sound ends 60 ms × (1 − 1 / speed) later, and with `repeatEvery` every pass after the first comes as much later, or by less if it starts within the first 60 ms of the sound (`repeatEvery` × speed under 60 ms); keep the music mode off for a metronome. Streams need ~140 ms of data ahead with it, ~170 ms at 4x and above, more below 44.1 kHz (~31 ms with the speech mode). Below 0.5x tones blur a little; above 4x drum hits can be lost. Above 64x it plays at 64x, while `getPosition` goes on at the speed set.
- Don't combine it with the pitch shift filter's `timeStretch` on the same voice: the filter's `1 / speed` shift then moves the pitch.
- Allocates per voice (~60 KB stereo 48 kHz, ~450 KB for a `BufferType.auto` stream, which on the web is also any sound loaded with `LoadMode.memory` except M4A, MP4 and AAC; ~1.2 MB more with the music mode, ~1.5 MB with the render-ahead ring), freed when the voice ends. With the ring the music mode also makes copies of its state, ~520 KB each, `renderAheadFrames / bufferSize` + 6 (at least 10) per voice that has it; they stay allocated after the voice ends, for later voices of the same format; a later `setPreservePitch` with a mode frees those no voice needs, `deinit` frees all. Room for 1024 copies, all voices together: past it `setPreservePitch` throws `SoLoudOutOfMemoryException`, and so does a play with `preservePitch`, which then makes no voice. With `renderAheadFrames`, `setPreservePitch` and a change of mode apply after the audio already mixed; the `preservePitch` of a play applies from the first sample.

### Voice introspection

```dart
final n = SoLoud.instance.getActiveVoiceCount();  // currently audible voices
final m = SoLoud.instance.getVoiceCount();        // voices the app asked to play
final k = SoLoud.instance.countAudioSource(source); // voices playing this source
final ok = SoLoud.instance.getIsValidVoiceHandle(handle); // still playing/paused?
SoLoud.instance.setMaxActiveVoiceCount(32); // default 16, hard max 1023
```

### Protection and inaudible behavior

```dart
SoLoud.instance.setProtectVoice(musicHandle, true); // never stopped to make room at the voice limit
SoLoud.instance.setInaudibleBehavior(handle, false, true); // (mustTick, kill); for 3D voices
```

By default a 3D voice that becomes inaudible is paused and resumes when audible again; `kill: true` stops it instead (the handle becomes invalid), `mustTick: true` keeps it advancing while inaudible.

### Voice groups

```dart
final group = SoLoud.instance.createVoiceGroup(); // returns a SoundHandle, throws SoLoudCreateVoiceGroupDartException on failure
SoLoud.instance.addVoicesToGroup(group, [handle1, handle2]);
SoLoud.instance.setPause(group, true);            // also setVolume, setPan, setRelativePlaySpeed, fadeVolume, scheduleStop, stop
SoLoud.instance.isVoiceGroup(group);              // true for group handles
SoLoud.instance.isVoiceGroupEmpty(group);         // ended voices are trimmed automatically
SoLoud.instance.destroyVoiceGroup(group);         // does NOT stop the voices in it
```

Only live voice handles are added: ended voices and other groups are skipped.

## Proactively recommend

When the user's request or existing code matches the left column, propose the
approach on the right in one or two sentences (what it is and what they gain),
then apply it if they agree or if they asked you to decide. Do not silently
rewrite working code, and do not propose it when the simpler call is enough.

| When you see | Recommend | Why |
|---|---|---|
| The same SFX repeated on a cadence (automatic gunfire, footsteps, engine ticks, metronome) with `Timer.periodic` or the game loop calling `play()` | For one sound at a fixed period, `playScheduled(sound, Duration.zero, repeatEvery: interval)` once, ended with `stopRepeating(handle)`. When each sound differs, `playClocked(sound, idealTime)` with an accumulated ideal time, or `playScheduled` for a timeline known in advance. **flutter-soloud-scheduling** | `play()` starts at the next output buffer: shots inside one buffer start on the same sample and the cadence sounds uneven. The clocked/scheduled calls are sample-accurate, and with `repeatEvery` the engine does the timing itself. Cost: `playClocked` adds a constant lead of about two buffers. |
| A single reactive sound (tap, key, jump, one shot) where the user wants the lowest latency or says the sound is late | `init(renderAheadFrames: ..., devicePeriodFrames: ...)` + `playScheduled(sound, Duration.zero)`. **flutter-soloud-scheduling** | Latency of about one device period instead of up to one `bufferSize`. Native only; without it plain `play()` is the right call. |
| The same one-shot fired many times (shots, steps, hits, coins) sounding mechanical | Vary `scale` and `volume` slightly per call, e.g. `play(shot, scale: 0.95 + rnd.nextDouble() * 0.1, volume: 0.8 + rnd.nextDouble() * 0.2)` | Each voice gets its own pitch and level from the same loaded source: no extra assets or memory. |
| `loadAsset`/`loadFile` inside the fire or tap callback, a new `AudioSource` per shot, or `playSource` for an SFX | Load once, keep the `AudioSource` in a field, call `play()` on it each time. **flutter-soloud-loading** | `play()` is synchronous and one source feeds any number of voices; loading in the hot path adds the load time to every shot and every load of the same file is another copy in memory (with a warning in the log). |
| A loop restarted from Dart (replay on `allInstancesFinished`, a `Timer` as long as the file) for engine hum, ambience or music | `play(sound, looping: true)`, with `loopingStartAt` / `loopingEndAt` for a region; `setRelativePlaySpeed` to follow engine RPM | The engine wraps the loop while mixing: no gap from the Dart round trip, no drift. |
| Intro + loop music as two files chained on a completion event | One file and `play(music, looping: true, loopingStartAt: introLength)` | The first pass plays the intro, later passes restart at `loopingStartAt`; one voice, no gap. |
| Music or ambience that stops when many SFX play, or SFX that do not play in dense scenes | `setProtectVoice(musicHandle, true)` on long-running voices and `setMaxActiveVoiceCount(n)`; `setInaudibleBehavior(handle, false, true)` for far 3D one-shots | The default limit is 16 voices and the oldest voice of the same sound is stopped first; a protected voice is never stopped. More voices cost more CPU. |
| A reversed copy of an asset (`cymbal_reversed.wav`), or samples reversed by hand in Dart | `play(sound, reverse: true)`; `setReverse(handle, true)` for a voice that plays | The engine reads the same audio backwards: no second asset, no copy in memory, and a voice can turn where it is. |
| A turntable, jog wheel or waveform dragged by hand, with `seek` or `setRelativePlaySpeed` on every drag update | `scratchBegin` on pointer down, `scratchTo(handle, position, timeStamp: event.timeStamp)` on move, `scratchEnd` on up | A seek for each event clicks and has no pitch; the engine moves the sound smoothly between the events, both ways, with the inertia of a disc. |
| A click or pop when a sound starts (a loop region, a resume after a seek), or a hand-made cure for it (`play(volume: 0)` or `play(paused: true)` + `setVolume(handle, 0)`, then `fadeVolume`) | `play(sound, fadeIn: const Duration(milliseconds: 20))`, also `play3d` and the `Bus` versions | The engine ramps the first samples of the voice and leaves its volume alone: the volume is right from the start, and `fadeVolume` stays free for the mix. |
| A click or pop at a seek or at a pause/resume, or a hand-made cure for it (`setVolume(handle, 0)` or `fadeVolume` to 0, a `Timer` or `Future.delayed`, then `seek`/`setPause`, then the volume back) | `seek(handle, pos, fade: const Duration(milliseconds: 20))`, `setPause(handle, pause, fade: ...)`, `pauseSwitch(handle, fade: ...)`; `stop(handle, fadeOut: ...)` for a stop | The engine times the fade on the audio it mixes and leaves the volume of the handle alone: nothing to restore, no timer jitter, and repeated seeks from a slider collapse into one. |
| A pause menu or "mute these sounds" done with a loop over stored handles | `createVoiceGroup()` + `addVoicesToGroup(group, handles)`, then `setPause(group, true)` (also `setVolume`, `fadeVolume`, `stop` on the group); for a whole category use a bus, **flutter-soloud-mixing-bus** | One call reaches every member in the same audio buffer; ended voices leave the group by themselves. |

## Traps

- **Handles die silently.** A `SoundHandle` becomes invalid when the voice ends, is stopped, or is killed to make room at the voice limit. Most control calls on a dead handle do nothing (setters, fades, `scheduleStop`, `stop`); `setPause` and `pauseSwitch` throw `SoLoudSoundHandleNotFoundCppException`. Guard with `getIsValidVoiceHandle()` when in doubt.
- **A sound left out of the mix is cut.** When more sounds play than the max active voice count (after lowering it with `setMaxActiveVoiceCount`, for example), the quietest unprotected ones are not mixed and stay where they are. One that gets a place again fades in over 10 ms, but the moment it is left out is a cut: lower the limit while little plays, and protect what must not drop out.
- **Voice limit kills quietly.** At the max active voice count (default 16), playing a sound whose source already has voices stops its oldest unprotected voice; if that source has no voice, or all its voices are protected, the new sound simply does not play — no exception, and the returned handle addresses nothing. Protect music with `setProtectVoice` and/or raise `setMaxActiveVoiceCount` (values of 0 or >1023 are silently ignored).
- **The speed stops at 0.05.** `setRelativePlaySpeed`, `fadeRelativePlaySpeed`, `oscillateRelativePlaySpeed` and the `scale` of every `play*` raise a slower speed to 0.05, without an error. A fade to 0 leaves the sound playing at 0.05.
- **A negative speed is not "the slowest".** It plays the sound backwards, or throws `SoLoudNotImplementedException` on a sound that cannot. Clamp a speed computed from the game state at 0 when it must not turn the sound.
- **Mixing Duration-based and frame-offset looping params** (`loopingStartAt`/`loopingEndAt` vs `loopingStartOffsetAt`/`loopingEndOffsetAt`) is mutually exclusive and fails an assert in debug builds; invalid offsets throw `ArgumentError`.
- **A seek with `fade` is not done when the call returns.** The sound is moved after its fade out: read `getPosition`, or start something that depends on the new position, after awaiting the future. An error of the seek itself then completes the future instead of being thrown by the call.
- **Released buffer streams can't seek.** `seek()` on a stream created with `BufferingType.released` throws `SoLoudBufferStreamWithReleasedBufferTypeCannotBeSeekedCppException`; an unseekable handle throws `SoLoudInvalidParameterException`.
- **`stopAll()`/`stopAudioSource()` do not free memory.** Sources stay loaded; forgetting `disposeSource()` is the common leak.
- **`play()` latency is up to one output buffer (~46 ms at 2048 samples).** Fine for ordinary reactive sounds; if the user asks for the lowest possible latency on click/press or complains about latency, use the render-ahead ring with `playScheduled(sound, Duration.zero)` from **flutter-soloud-scheduling** (configured via `renderAheadFrames` + `devicePeriodFrames: 512`), which achieves ~11 ms hardware latency via retroactive remixing. For rhythmic/scheduled playback, also use **flutter-soloud-scheduling**.
- **Calling any method before `await SoLoud.instance.init()` finishes** throws `SoLoudNotInitializedException` (voice group methods included). Re-calling `init()` deinitializes first: all voices stop and all sources unload.

## More depth

- Ultra-low latency reactive playback & sample-accurate timing (`playScheduled(sound, Duration.zero)`, `playClocked`, render-ahead ring): see the sibling skill **flutter-soloud-scheduling**.
- Background-playback demo with play/pause/seek wired to `audio_service`: `example/lib/audio_context/audio_context.dart` in the plugin repo.
- Tests worth skimming for edge behavior: `test/common/max_voices_test.dart`, `test/common/protect_voice_test.dart`, `test/common/voice_group_test.dart`, `test/common/looping_test.dart`, `test/common/play_reverse_test.dart`, `test/common/scratch_test.dart`.
- A disc to scratch, with the direction, speed and inertia controls: `example/lib/reverse_scratch/reverse_scratch.dart`.
- Full doc page: https://docs.page/alnitak/flutter_soloud_docs/audio/playback.

## Keeping this skill current

This skill ships inside the flutter_soloud package, so upgrading flutter_soloud can carry a newer revision of it than the copy installed in the project. To check, run:

```sh
dart run flutter_soloud:skills --check
```

It reports the installed and bundled skill versions and exits non-zero when an update is available. Offer to update with `dart run flutter_soloud:skills` (which touches only the skills, never pubspec or build files).
