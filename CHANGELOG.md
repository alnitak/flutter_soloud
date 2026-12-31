## 5.6.2 (31 Dec 2026)

### Added
- **Reverse playback**: a sound can play backwards. `play(sound, reverse: true)` starts it from its end, and `setReverse(handle, true)` turns it while it plays, from where it is. A negative speed does the same: `setRelativePlaySpeed(handle, -1.5)`, or `fadeRelativePlaySpeed(handle, -1, time)` to slow the sound down, turn it and speed it up again. Every play takes `reverse`, the 3D ones and those of a bus included. It works with the sounds loaded with `LoadMode.memory` and with the buffer streams that keep their data (`BufferingType.preserved`), not together with `repeatEvery` or `preservePitch`.
- **Scratch like a DJ**: `scratchBegin(handle)` puts a finger on a sound, `scratchTo(handle, position, timeStamp: event.timeStamp)` moves it forwards and backwards, at the pitch of the movement, and `scratchEnd(handle)` lets it go back to its own speed, with the `inertia` of a turntable. It works with the sounds that can play backwards. Start the engine with a small `bufferSize`, such as 256, and the sound follows the finger closely. Try it in the new `reverse_scratch` example.

### Behaviour changes
- **Negative speeds play the sound backwards**: before, `setRelativePlaySpeed`, `fadeRelativePlaySpeed`, `oscillateRelativePlaySpeed` and `scale` raised them to 0.05. On a sound that cannot play backwards, such as a `LoadMode.disk` one, they throw a `SoLoudNotImplementedException`.

### Fixes
- **Build**: no more `empty struct has size 0 in C, size 1 in C++` warning when the plugin is compiled with Clang. Thanks to @Aiuspaktyn #667
- **Build**: the first build after installing or updating the plugin no longer prints `File modified during build. Build must be rerun.`, and the next one no longer compiles the plugin again. Thanks to @jtmcdole #670
- fix(filters): clamp automated parameters in Limiter and Compressor. Thanks to @vefose #668
- **Filter fades stay in range**: a filter parameter faded or oscillated past its range now stops at its limit. Before, it could make the sound very loud or distorted (a biquad with its resonance faded to 0), or even crash the app (a pitch shift faded far out of range). The parameters of a custom filter still go to the value you give.
- **Oscillations from a higher to a lower value**: `oscillateVolume`, `oscillatePan`, `oscillateRelativePlaySpeed`, `oscillateGlobalVolume` and `oscillateFilterParameter` now stay between the two values. Before, from 1 to 0 moved between 1 and 2, so a volume became twice as loud.
- **AAC streams on the web** play to the end, both `setBufferStream` and `setPullBufferStream`. Before, the audio that the browser was still decoding when the data ended was lost: the last part of the sound, or all of it when its data came at once.
- **`schedulePause` on a stream**: the sound now stays paused when more data arrives, and the pause also comes when the stream has had to wait for data before it. Before, the next data resumed the sound, and a wait for data cancelled the pause.
- **`setPause` with a `fade`** now cancels a pause set with `schedulePause`, as it does without the `fade`.
- **Buffer streams with `BufferingType.released`** play the end of their data whole. Before, when the buffer was full while the last data was still being decoded, parts of it were skipped.
- **Buffer streams with `BufferType.auto`** no longer risk playing at the wrong speed when all their data comes at once, right before `setDataIsEnded`, and the decoder of the system has not answered yet, as can happen with AAC on Android.
- **`repeatEvery` on a buffer stream**: a sound started right after `setDataIsEnded` now repeats whole. Before, with compressed data, every repetition could be cut short, because the end of the sound was still being decoded.
- **`getPosition` of a looping sound** stays with what is heard when the loop restarts. Before, it could be up to 50 ms behind after the first restart, 100 ms at double speed.
- **`getPosition` with `PreservePitchMode.speech`** no longer drifts from what is heard when the speed changes often, or `setPreservePitch` is turned off and on again. Before, each change could add some milliseconds: up to 80 ms after 20 of them.
- **`playClocked` after a silence** is on time again. Before, when the output device had stopped meanwhile, as it does by itself after half a second without sounds, every following sound came as late as the device had been stopped, up to 2 seconds. The same for `play3dClocked` and `pushClockedFloat32`.
- **`playClocked` stays in time for hours**: the sounds keep their exact spacing however long the sequence is. Before, as the clock of the output device never runs exactly like the system's, a metronome lost it after 15 to 30 minutes, with sounds up to 46 ms off. It also finds it again by itself, within a second or two, after the time you pass has stood still, as in a paused game. The same for `play3dClocked` and `pushClockedFloat32`.
- **`playClocked` while the output device starts**: the sounds after the first one keep their exact spacing also on the devices that take a lot of audio at once to start, such as some Android phones. Before, they could start with the next buffer, some milliseconds off. The first one comes later than before only where the device needs it: by 10 to 20 ms on such a phone, by about 0.1 seconds on Linux with ALSA.
- **`playClocked` with the render-ahead ring** keeps the exact spacing of the sounds also when another call, such as `setVolume`, follows a play. Before, that call moved the next sound to the start of a buffer.
- **Sounds with the render-ahead ring** start at once also right after a change of the global volume (`setGlobalVolume`, `fadeGlobalVolume`, `oscillateGlobalVolume`) or of the voice limit (`setMaxActiveVoiceCount`). Before, they could come late by as much as the engine renders ahead: about 0.2 seconds with `renderAheadFrames: 8192`.
- **Clean starts and changes with the render-ahead ring**: a sound started, stopped, paused or changed in volume just while the output device takes its audio is heard as it should. Before, now and then, the start of a sound could be heard twice or missing, and a change could come with a short gap or a click.
- **`seek` of a paused M4A sound** loaded with `LoadMode.disk`, on Android, iOS and macOS: the sound starts at once when it resumes. Before, when the new position was a little ahead of the old one, it could start some milliseconds late.
- **Web, `stopAudioDevice` right after `init`**: the sounds played later are heard. Before, in Chrome, the output could stay silent for good.
- **Windows on ARM**: the compressor and the parametric EQ have the right gain. Before, the gain of the compressor moved in steps of 6 dB, so a makeup gain of 3 dB did nothing.

## 5.6.1 (19 Dec 2026)

### Added
- **Speed without a change of pitch**: after `setPreservePitch(handle, PreservePitchMode.speech)`, `setRelativePlaySpeed`, `fadeRelativePlaySpeed` and `oscillateRelativePlaySpeed` change how fast a sound plays but not its pitch, like `playbackRate` with `preservesPitch` in a browser. The speech mode is made for podcasts, audiobooks and voice messages: clearer than the pitch shift filter's `timeStretch`, with much less CPU and no delay. For music, `PreservePitchMode.music` keeps chords, instruments and high notes clean, with more CPU and memory. `setPreservePitch(handle, null)` turns it off #649
- **Keep the pitch from the first sample**: `play`, `playClocked`, `playScheduled`, their 3D versions and the plays of a bus take `preservePitch`, as in `play(podcast, scale: 1.5, preservePitch: PreservePitchMode.speech)`. The sound keeps its pitch from its very start, also when it is scheduled or the render-ahead ring is on. Without `preservePitch` nothing changes #649
- **License page**: the licenses of the libraries inside the plugin (SoLoud, miniaudio, dr_libs, Signalsmith, pffft, Ogg, Vorbis, Opus, FLAC, Sonic, and the VST3 SDK when enabled) now appear on your app's license page, next to the plugin's own.

### Behaviour changes
- **`seek`**: when a sound ends or is stopped before a seek that waits for a fade out has moved it, the future completes with a `SoLoudInvalidParameterException`, as a seek of a sound that has ended throws one. Before, it completed as if the sound had been moved. Code that awaits such a seek can catch it; a future that is not awaited reports no error. Thanks to @Colton127 #661

### Fixes
- **Linux and Windows**: no more crash in the audio thread when the output device is stopped or paused (`stopAudioDevice()`, `changeDevice()`, `deinit()`, the idle stop) after it had stopped by itself, for example because it failed or another app took it in exclusive mode #663
- **Linux and Windows**: the output device no longer stays silent when it fails at the very moment it is stopped or paused: it is stopped as it should, and the next start opens it again if needed #663
- **Android, `getHardwareOutputLatency`**: no longer crashes, in rare cases, when the output device changes during the call. Thanks to @Huluk #666
- **Web**: `SoLoudFilterForSingleSoundOnWebDartException` is deprecated and no longer thrown, because filters on a single sound now work on the web. Code that caught it to fall back to a global or bus filter no longer reaches the fallback.
- **Pitch shift filter on a single sound**: changing the speed no longer silences the sound for about 110 ms, and a speed fade or a moving 3D sound (Doppler effect) no longer silences it for as long as the speed changes. Fast speech with `timeStretch` is clearer; chords at 1.5x and above are slightly less clean.
- **Streams with `BufferType.auto`**: a stream that turns out to have more channels than it was set up with (a mono stream that receives stereo data) no longer plays a short burst of another sound in its new channels, when it plays at a speed other than 1 or at a sample rate other than the engine's.
- **`Bus.annexSound`** with the render-ahead ring: a sound moved to another bus no longer goes back to the bus it left when another sound is played or changed right after.
- **A `scale` below 0.05**, 0 and negative values included, now plays at 0.05 with every play, as with `setRelativePlaySpeed`. A `scale` of 0 or below played at normal speed; `playClocked`, `playScheduled`, their 3D versions, and `play` and `play3d` with the render-ahead ring played one between 0 and 0.05 as it was, also on a bus.
- **Speed fades stop at 0.05**: `fadeRelativePlaySpeed` and `oscillateRelativePlaySpeed` raise a speed below 0.05, 0 and negative values included, to 0.05, as `setRelativePlaySpeed` does. A fade to 0 or below used to leave the sound at the last speed it had reached, and a fade or an oscillation could play it slower than 0.05.
- **`seek`** of a sound paused without a `fade` while it was still fading out to a pause: the sound is moved at once, and a `fade` of the seek is heard when the sound resumes. Before, the seek waited for the rest of the fade that the pause had cut, plus 300 ms with the output device stopped. Thanks to @Colton127 #661
- **`seek`** of a sound with a filter in its last 5 ms at most, when it has ended and fades out: it throws a `SoLoudInvalidParameterException`, as for any sound that has ended. Before, the seek was accepted and the sound stopped all the same, after the start of the new position was heard for what was left of the fade. A seek of a voice group still moves its other sounds. Thanks to @Colton127 #661

## 5.6.0 (14 Dec 2026)

### Added
- **Stop without a click**: `stop(handle, fadeOut: ...)` fades the sound to silence before stopping it, so a sound stopped while it plays no longer clicks. 10 to 20 ms are enough. Off by default; the future completes when the fade has ended #643
- **Seek without a click**: `seek(handle, time, fade: ...)` fades the sound to silence, moves it and fades it back in. Seeking again during the fade, as a slider does while it is dragged, moves the sound once, to the last position #643
- **Pause without a click**: `setPause(handle, pause, fade: ...)` and `pauseSwitch(handle, fade: ...)` fade the sound out before pausing it, and fade it in when it resumes #643
- **Stop or dispose many sounds without a click**: `stopAll`, `stopAudioSource`, `disposeSource`, `disposeAllSources` and `Bus.dispose` take the same `fadeOut`: the sounds fade to silence first. The disposes complete when the fade has ended #643
- **Scheduled stops without a click**: `stopScheduled`, `scheduleStop` and the `duration` of `playScheduled` and `play3dScheduled` take a `fadeOut`: the sound fades to silence before the stop, and the fade ends exactly at the stop. A note with a `duration` gets a release with `fadeOut: const Duration(milliseconds: 20)` #643
- **Start without a click**: `play(sound, fadeIn: ...)` and `play3d(..., fadeIn: ...)`, also on a bus, fade the sound in from silence. Useful when a sound does not start from silence: a loop region that starts in the middle, a sound moved with `seek` before it is resumed. The volume of the sound is not touched #643
- **Filters without a click**: `activate(fade: ...)` and `deactivate(fade: ...)` fade a filter in and out instead of switching it at once. `deactivate` removes the filter when the fade has ended, and `activate` during the fade keeps it. Every filter has it, custom ones included, and the `wet` parameter is not touched #643
- **`fadeVolume`**: `fadeVolume(handle, to, time, thenStop: true)` stops the sound when the fade ends, as `fadeScheduled` does: a fade-out no longer needs a separate `scheduleStop`.
- **Sample rate of the output device**: `await getPlaybackDeviceSampleRate()` gives the rate the output device works at, also before `init`. Initialize the engine at that rate, as in `init(sampleRate: rate == 48000 ? 48000 : 44100)`, and its output is not converted. `null` where the system does not tell: Linux with ALSA, Android 10 and older
- **`audioDeviceNotifications`**: a stream of every notification of the output device: started, stopped, rerouted, an interruption's start and end, unlocked, and an automatic start that failed. `getAudioDeviceState` only gives the latest state, and these notifications reached only the log. Not on the web; on Android only started and stopped are reported reliably.
- **Where a sound ended**: the events of `AudioSource.soundEvents` have a `position`. When a sound ends or is stopped it is where that happened, so a seek bar can stay there: `getPosition` returns 0 for a handle that has ended. Thanks to @Zekfad #650

### Behaviour changes
- **`StreamSoundEvent`** has a new `position` field. Code that only reads the events needs no change; code that creates one, or takes it apart with a pattern such as `(:event, :sound, :handle)`, must add `position`. #650
- **`seek`** now returns a `Future<void>` instead of nothing. Without `fade` nothing else changes: the sound is moved before `seek` returns and the future needs no `await`. Projects that enable the `unawaited_futures` or `discarded_futures` lint get a warning on their `seek` calls: add `await`, or wrap the call in `unawaited(...)`.
- **`Bus.dispose`** now returns a `Future<void>` instead of nothing, with the same lint warning. Without `fadeOut` nothing else changes: the bus is destroyed before `dispose` returns and the future needs no `await`.
- **`deactivate`** of a filter now returns a `Future<void>` instead of nothing, with the same lint warning. Without `fade` nothing else changes: the filter is removed before `deactivate` returns and the future needs no `await`.
- **Pull streams**: `addPullBufferDataStream` drops a chunk whose `offset` is not the one the stream is waiting for, such as a chunk requested before a seek that arrives after it. Before, it played at the new position, so quick seeks could jumble the audio. #650
- **Pull streams**: the `offset` of `addPullBufferDataStream` is now nullable, and 0 is an offset like any other: the stream asks for it at the start, after a seek to the start and when a looping sound starts again. Leave `offset` out to append a chunk, as `offset: 0` did before. Code that passes back the offset from `onMoreDataIsNeeded` needs no change. A negative `offset` throws an `ArgumentError`. #650
- **`disposeAllSources`** no longer stops the output device at once: the device stops after the idle timeout (`setAudioDeviceIdleTimeout`, 500 ms by default), as it does when the last sound stops. With a `null` timeout the device keeps running, where before it was stopped and started again.
- **Web**: a stream's callbacks (`onBuffering`, `onMoreDataIsNeeded`, `onAudioDuration`, `onMetadata` and the visualization data) run right after the call that raised them instead of inside it, as on the other platforms, and in the order they were raised. `addPullBufferDataStream` called from `onMoreDataIsNeeded` adds its data at once and throws on an error, as elsewhere; before, it was added after the callback returned and an error was only logged. A callback queued for an engine that has been deinitialized since, or for a sound disposed since, is dropped. Thanks to @Colton127 #653

### Fixes
- **Pull streams**: when the data does not arrive in time, the sound now pauses and `onBuffering` reports it, also for short gaps, then the sound resumes once enough data has arrived. Before, the position kept running through the silence, even past the end of the sound, and `onBuffering` was often not called. Thanks to @Zekfad #650
- **Pull streams**: a seek out of the buffered audio right after a seek to the start now plays from the right position. Before, the stream asked for the wrong data and could stay silent or play noise. #650
- **Pull streams**: seeks one right after the other in a WAV file, as a slider makes them, no longer play loud noise instead of the audio.
- **Pull streams**: a seek out of the buffered audio of an Ogg Opus file plays at full level at once. Before, the first 100 ms faded in from silence.
- **Pull streams**: a seek out of the buffered audio of an ADPCM WAV file now plays from the right position instead of from the start of the file.
- **Buffer and pull streams**: a stereo IMA ADPCM WAV file no longer plays distorted.
- **Pull streams**: a seek right after `play`, or before the stream knows its duration, no longer plays the start of the sound first. The sound waits at the new position, which `getPosition` returns at once, until its data arrives. Thanks to @Zekfad #650
- **Pull streams**: a stream that has ended or was stopped can be played again: it starts over, and asks for its data from the start. Before, a second `play` ended at once after the end, and after a `stop` it went on from where the sound was stopped, with a wrong position. Thanks to @Zekfad #650
- **Pull streams**: a looping sound no longer goes back to its start when its data is late, or when it is moved with `seek` to a part that is not buffered yet.
- **Pull streams**: `onAudioDuration` is now called also for an MP3 file without a Xing or Info header fed in chunks larger than about 100 KB. Seeks past the buffered audio did not work in such a file.
- **Buffer and pull streams**: in debug mode, the first stream set up with `onMetadata` after a start or a hot restart no longer blocks the app for a few seconds. Thanks to @Zekfad #650
- **iOS**: the app no longer freezes, sometimes for more than 2 seconds, when the audio route changes (headphones or a Bluetooth device connected or disconnected). Thanks to @AndrzejKaczynski #645
- **Pull and buffer streams**: no more click, sometimes loud, in the right channel when a stream starts playing, or when its data turns out to have more channels than the stream was set up with #646. Thanks to @Zekfad #643
- **Pull streams**: `setRelativePlaySpeed` now holds; before, the speed went back to normal after a few milliseconds #647. Thanks to @Zekfad #644
- **Pull streams**: a stream no longer stops before its end when its last data arrives after playback has run out of buffered audio.
- **Buffer and pull streams**: no more click when a stream runs out of data or pauses to buffer, nor when it goes on: the sound fades out and back in over a few milliseconds. With a filter on the sound, what the filter still holds (120 ms with the pitch shift) is heard before the pause, not after it. A pull stream moved with `seek` to a part that is not buffered yet fades in when its data arrives #643
- **Pause**: a resumed sound goes on from the exact point where it was paused. Before, up to 12 ms of it could be replaced by silence, with a click #643
- **`seek`**: the new position is heard at once. Before, up to 12 ms of the old position could still play after the call #643
- **`seek`** of a sound with a filter: no more piece of the old position after the seek. Before, up to 0.2 s of it was heard with the pitch shift, the parametric EQ, the limiter, the flanger or the bass boost on the sound. The tail of an echo or a reverb still goes on. Thanks to @Zekfad #650
- **Sounds with a filter**: a sound is now heard to its end. Before, what the filter still held was lost, with a click: the last 120 ms with the pitch shift, up to 200 ms with the limiter. The sound ends that much later. The tail of an echo or a reverb is still not played after the sound, but it fades out instead of being cut.
- **Active voice limit**: a sound that was left out of the mix, with more sounds playing than the limit (16 by default), fades in when it gets a place again instead of starting with a click.
- **Scheduled stops**: `scheduleStop`, `stopScheduled`, `fadeScheduled(..., thenStop: true)` and the `duration` of `playScheduled` now end the sound on time also when more sounds play than the active voice limit (16 by default). Before, a sound left out of the mix was not stopped and its handle stayed valid. A sound fading out before its stop was the first to be left out.
- **`fadeScheduled`** with the render-ahead ring: a fade shorter than 8 ms with `thenStop: true` no longer cuts the sound at once, without fading it, while a pull stream or a waveform is playing.
- **`stop`**: its future no longer takes 300 ms, with a "stop() takes too much time" error in the log, for a voice group, for the handle of a mixing bus, or when called twice for the same handle.
- **Sample-rate conversion**: when the output device runs at another rate than the engine (a Mac's built-in output at 44.1 kHz, an iPhone's Bluetooth or AirPlay route), the sound is converted with a windowed sinc instead of linear interpolation. Before, every tone left an image folded back into the audible band, 24 dB under a 10 kHz tone and 11 dB under a 20 kHz one, and the highs were dulled by up to 5 dB. A device at the engine's rate is unchanged.
- **Getters no longer wait for the mix**: `getVolume`, `getPan`, `getPause`, `getPosition`, `getIsValidVoiceHandle`, `isVoiceGroup` and `getEngineTime` return at once. Before, they waited for the mixer to finish its block, which runs every sound's decoding and, for sounds streamed from disk, its file reads: up to 240 ms when a read was slow. They return the state from before the block being mixed. Not on the web, where they work as before.
- **Sounds streamed from disk** (`LoadMode.disk`): each playing sound reads its file ahead on a thread of its own, so a slow read, as from a phone's storage while the app is in the background, no longer makes every sound crackle. The start of the file is kept in memory, so a loop or a seek back to it reads nothing. Each playing sound holds about 8 s of its file (256 KB to 1 MB), and each source about 2 s of its start (64 to 512 KB). Sounds loaded in memory are unchanged.
- **MP3 and FLAC streamed from disk**: a sound no longer reads what follows its audio, such as padding or a tag with a large picture, when it reaches its end. Before, it could read megabytes in one go while mixing, and every sound waited for it.
- **`disposeSource`** and **`disposeAllSources`** no longer wait, sometimes for seconds, while the output device starts, stops or changes. They are called on the UI thread, so on Android this could end in an ANR.
- **Crashes**: no more crash (use after free) when a sound is disposed while another thread plays it or calls one of its filters, nor when `deinit` runs while another thread calls into the engine. A play that loses the race to a dispose now finds no sound.
- **Device idle stop and interruptions**: the mixer no longer stops mixing while an interruption is handled or the device starts or stops, and the end of an interruption no longer waits for the mixer before the device starts again.
- **`biquadResonantFilter`**: the cutoff (`frequency`) now reaches 20000 Hz, as the native filter allows, instead of stopping at 8000 Hz. A low-pass can glide open until nothing is cut, instead of switching off its `wet` to let the highs back in.
- **Filters**: a stereo `echoFilter` whose delay is shortened no longer leaks the right channel into the left. `flangerFilter` no longer drops a sample at the peak of its sweep. `freeverbFilter` uses its parameters from the first block, instead of its own wet level until a parameter was set. `lofiFilter` set to a rate above the sound's and then lowered applies the new rate at once. `robotizeFilter` no longer goes wrong after about 12 hours of playing. A sound played while one of its filters fades in or out (`activate(fade:)`, `deactivate(fade:)`) follows the fade; it could stay dry or wet for good. Thanks to @Colton127 #653
- **FLAC streamed from disk**: a file whose header does not give its length (some encoders write it as 0 while streaming) now plays to its end. Before, nothing played. Thanks to @Colton127 #653
- **MP3**: a file with zero padding after its audio, whose Xing or Info tag gives its size, plays its last frame, and a sound streamed from disk no longer reads through the padding looking for more frames. Thanks to @Colton127 #653
- **Buffer streams**: a compressed stream (MP3 and the others) plays to its end after `setDataIsEnded`; it could end while its last data was still being decoded. A delivery that fills the buffer no longer leaves a sound waiting to buffer paused for good.
- **Pausing streams**: a pause of a buffer or pull stream, or of a voice group holding one, no longer gets undone by the next delivery of data, also when the two happen at the same time. Thanks to @Colton127 #653
- **Playing right after a stop**: a released buffer stream can be played again right after its voice stops, and at an active voice limit of one a new sound is no longer refused while the stopped one's end is still being reported. Thanks to @Colton127 #653
- **Active voice limit**: changing it with `setMaxActiveVoiceCount` while sounds play no longer skips a few milliseconds of them, and must-tick voices filling the limit no longer silence the mix. Thanks to @Colton127 #653
- **Render-ahead ring**: a sound played while another is paused, under a paused bus or beyond the active voice limit, now starts at its time instead of early or late, and keeps its position. Thanks to @Colton127 #653
- **Out of memory**: a failed allocation while changing the voice limit, adding a filter or creating a voice group returns an error instead of crashing or leaving the engine locked. Thanks to @Colton127 #653
- **Web**: `disposeAllSources` during a `changeDevice` disposes the sounds before its future completes, and no longer disposes sounds loaded during the change. A `deinit()` from inside a stream's callback no longer hangs or crashes the page. Thanks to @Colton127 #653
- **Crashes**: no more crash when a voice group is destroyed while another thread adds a voice to it or checks whether it is empty. Thanks to @Colton127 #653
- **Windows**: `deinit()` and `changeDevice()` no longer uninitialize COM on the thread that calls them. Before, after `init()` and `deinit()` that thread was left without COM, and `changeDevice()` could leave a thread with no COM in the multithreaded apartment. Other code that uses COM on that thread could then fail: when Dart runs on Flutter's platform thread, drag and drop, the clipboard and file dialogs.
- **Windows and Linux**: after the output device stopped by itself (another app took it in exclusive mode, or it failed), `stopAudioDevice()`, `changeDevice()`, `deinit()` and the idle stop return once the device has really stopped, and `startAudioDevice()` waits for it instead of leaving it stopped. Before, they could return while the device was still stopping, and a native build with assertions enabled aborted in `deinit()`.

## 5.5.2 (7 Dec 2026)

### Added
- **Looping regions**: `setLoopFadeTime` adds a short fade around the wrap of a loop region, so a region cut at any point no longer clicks. Off by default; `getLoopFadeTime` reads it. Thanks to @Fmarschall #638
- **Mixing bus visualization**: `Bus.setFftSmoothing(smooth, attack: ...)` gives a bus FFT smoothing of its own, in place of the shared one of `SoLoud.setFftSmoothing`. `Bus.resetFftSmoothing()` goes back to the shared one.
- **FFT smoothing**: `SoLoud.fftSmoothing` and `fftAttack` read the current factors, and `Bus.fftSmoothing` and `fftAttack` those of a bus (null while it uses the shared ones).

### Fixes
- **Windows**: the plugin works again on the N editions of Windows 10 and 11 without the Media Feature Pack. Since 5.2.0 it did not load there and nothing played. Now only M4A/MP4, AAC, AC-3 and E-AC-3 fail on those systems, with `SoLoudAudioFormatNotSupportedCppException`. Thanks to @Vahlin #639 #641
- **Web**: `deinit()` right after `init()` no longer logs `Uncaught (in promise) InvalidStateError: AudioContext is closed.` in the browser console. The error was harmless.
- **Web**: the engine takes less memory before any sound is loaded. Its memory starts at 16 MB instead of 64 MB and grows as sounds are loaded, and a cross-origin isolated page no longer starts 8 workers that were never used. Thanks to @18thletter #642

## 5.5.1 (5 Dec 2026)

### Added
- **FFT smoothing**: `setFftSmoothing(smooth, attack: ...)` smooths rising bins with a factor of their own. `smooth` now applies to falling bins, so a visualization can follow a beat at once and sink back slowly.

### Behaviour changes
- **FFT smoothing**: rising bins are no longer smoothed by default, as `attack` is `0` when left out. Pass `attack` equal to `smooth` for the previous behaviour.
- **Web**: `LoadMode.disk` is no longer ignored: the sound is decoded while it plays, as on the other platforms. It takes far less memory (about 1 MB instead of 30 MB for a 90 s stereo Ogg) and more CPU, and it cannot repeat with `repeatEvery`. `playSource` uses `disk` by default. M4A/MP4 and AAC are still decoded when loaded. Thanks to @18thletter #633

### Fixes
- **`LoadMode.disk`**: seeking backwards in a long MP3 no longer stutters or makes every voice drop out until the seek ends. Thanks to @Fmarschall #634

## 5.5.0 (3 Dec 2026)

### Added
- **Filters**: `activate(index: ...)` puts a filter at a position in the stack of a sound, a bus or the global chain (`0` is first), and `moveTo(index)` moves an active one. Filters process the audio in that order, so for example a limiter can stay last. A moved filter keeps its parameters and its running fades and oscillations.
- A clearer error message when the native library fails to load #631

### Changed
- **Mixing bus visualization**: the data of `Bus.setVisualizationEnabled` is now what leaves the bus, after its filters and volume (fades included), before its pan. It used to be what entered the bus.
- **Mixing bus visualization**: with the render-ahead ring (`init(renderAheadFrames:)`) the bus data is in time with what is heard. It used to run ahead by up to the ring size, and came in bursts with a large ring.

## 5.4.3 (30 Nov 2026)

### Fixes
- **Render-ahead ring**: a sound started right after another voice ended or was stopped starts at the playhead. It used to wait for the next mix buffer, like any stop or change made then, so short sounds played in a row fell on the buffer grid. For voices of sounds loaded in memory.
- **Render-ahead ring**: `setProtectVoice` and `setInaudibleBehavior` called right after a `play` no longer send the next sound to the end of the ring. With a 2048 or 4096-frame buffer, every other shot of a burst started 50 to 170 ms late.

## 5.4.2 (29 Nov 2026)

### Added
- The types of the filters and of their parameters are exported: `FilterBase`, `FilterParam`, `FiltersGlobal`, `FiltersSingle`, every filter class (`EchoGlobal`, `EchoSingle`, ...) and the enums that describe their parameters (`EchoEnum`, ...). Code can now name what the `filters` getters return, to keep a filter in a field or pass it to a function #627

### Fixes
- **Mixing bus**: the position of a voice (`getPosition`) no longer advances while its bus, or a bus above it, is paused. The audio was held, but the position kept going, so after the pause it was ahead of what was heard #626
- **Output device**: `stopAudioDevice()`, `startAudioDevice()` and `changeDevice()` now run in the order they are called. Each ran on its own worker isolate, which could start out of order, so a stop followed at once by a start (an app sent to the background and brought straight back) now and then left the device stopped #628

## 5.4.1 (29 Nov 2026)

### Added
- `repeatEvery` on `playClocked`, `playScheduled`, `play3dClocked`, `play3dScheduled` and the same methods of `Bus`: one voice that repeats the sound at a fixed period, each pass on its exact sample, until it is stopped (gunfire, metronome, footsteps). For sounds loaded in memory and preserved buffer streams, on every platform.
- `stopRepeating`: a repeating voice starts no further pass and lets the ones that sound finish.

### Fixes
- **Filters**: reading, fading or oscillating a bus's filter parameter with a `soundHandle` now acts on the bus, as setting it already did. Thanks to @Kunstderfug #623
- **Render-ahead ring**: `play()`, `play3d()` and `play3dScheduled()` now start at the playhead, as `playScheduled()` did, instead of at the next mix buffer.
- **Render-ahead ring**: a sound could lose its beginning, or be lost if very short, when the device read the ring while it was being placed.
- **Render-ahead ring**: a sound started at the playhead no longer has its attack faded by the ring's 32-frame crossfade.

## 5.4.0 (26 Nov 2026)
A bug-fix release: a new, much larger test suite found many bugs, now fixed.

### Added
- `set3dAutoUpdate`, `get3dAutoUpdate` and `update3dAudio`: with the automatic update disabled the 3D setters only store their values, and one `update3dAudio()` per frame applies them to all the 3D voices. By default every setter still recomputes all the 3D voices, which is one full pass per call with many moving sources.
- `set3dDefaultAttenuation`, `set3dDefaultMinMaxDistance` and `set3dDefaultDopplerFactor`: 3D settings of a sound that every voice started later from it begins with, from its first sample. The `set3dSource*` setters act on one voice after it has been created, so they had to be repeated after every `play3d`.

### Behaviour changes
- `Bus` equality is now identity (`==`/`hashCode` removed), and every bus becomes invalid after `deinit()`.
- Setters (volume, pan, speed, fades, oscillations, 3D, `play*()` arguments, filter parameter fades, ...) throw `ArgumentError` for NaN or infinite values.
- Voice groups, `createMixingBus`, the 3D methods and `setBufferIcyMetaInt` throw `SoLoudNotInitializedException` before `init()`, like the rest of the API.
- Filters:
  - Using a parameter of a filter that is not active throws `SoLoudFilterNotFoundException`; an invalid parameter index throws `SoLoudInvalidParameterException`.
  - A sound's filter parameter used without `soundHandle` throws `ArgumentError` (it used to change the global filter).
  - Parameter ranges now match the native ones (biquad, flanger, limiter, pitch shift, parametric EQ).
  - EQ: transparent with all bands at 1, and the bands cover the whole spectrum, so existing EQ settings sound different.
  - Custom filters expose 15 user parameters (it was 7).
  - `biquadFilter` is deprecated: use `biquadResonantFilter`.
- `Vst3Host.loadEffect` only supports global and bus slots, and throws `ArgumentError` for a single sound's slot.
- Ogg Opus streams with 3 to 8 channels are downmixed to stereo.
- Linux without FFmpeg: loading AAC/M4A/AC-3 throws `SoLoudAudioFormatNotSupportedCppException`.
- Web: custom sources and filters with `webJsFunctionName` work only with the single-threaded WASM build; `loadMem`/`loadUrl` of undecodable data throw `SoLoudFileLoadFailedException`, and `addPullBufferDataStream` throws on errors.

### Fixes
- **Engine and 3D**: `speechText()` crash on `play()`; `set3dListenerUp`; distance attenuation applied twice; inverted Doppler shift; 3D settings lost before the first sound is loaded; NaN audio with min/max distance 0; `play()` at the voice limit stopping a protected voice.
- **Filters**: waveshaper output growing without bound, bassboost boosting high frequencies, pitch shift semitones, biquad cutoff above Nyquist.
- **Streams**: lost, duplicated or glitchy audio when data arrives in small chunks (MP3, FLAC, WAV, Vorbis, Opus, AAC, AC-3); more accurate seeking; chained Ogg streams; ICY metadata; `addAudioDataStream` and `setDataIsEnded` work again from worker isolates; a seek on an Ogg pull stream right after it starts no longer hangs, and an Ogg pull stream plays to its end when its duration cannot be read from the end of the file (a truncated file, a slow or missing answer).
- **Decoding**:
  - Apple: HE-AAC plays at full rate, the last AC-3 frame is no longer dropped.
  - Android: AC-3/E-AC-3 in MP4 on devices with Dolby's decoder no longer cuts the start/end or applies the Atmos leveler.
  - Linux: crashes and wrong lengths with FFmpeg 4.4/5.x fixed; decoding from memory honors `TMPDIR`.
  - Windows: M4A files no longer start with the encoder delay or end with padding (gapless trim as on the other platforms); M4A paths longer than `MAX_PATH` (`\\?\` prefix) load.
  - FLAC files without a total length load; M4A bitrate is correct.
- **Recording (mixer output)**: correct channel order for 6/8-channel Vorbis and FLAC; valid WAV files over 4 GB.
- **Linux devices**: a failed backend switch keeps the previous backend; the device recovers when PulseAudio comes back; the VST3 editor's close button works.
- **Robustness**: invalid arguments and out-of-memory no longer crash the app, and several crashes, deadlocks and data races are fixed.
- fix android: getHardwareOutputLatency drifts when the AAudio position rate differs. Thanks to @dotkebi #621

## 5.3.2 (22 Nov 2026)
- fix macOS: an app that quit without ever using SoLoud crashed in `applicationWillTerminate` (EXC_BAD_ACCESS at 0x0). Thanks to @akaita #618
- refactor: drop package:flutter imports from filters and vst3 for a future use in DartNative. Thanks to @hectorAguero #616⁠

## 5.3.1 (18 Nov 2026)
- fix: eliminate playback drift between LoadMode.memory and LoadMode.disk, fix seek/tell callbacks in WavStream, and fix MemoryFile::seek boundary clamping. Thanks to @Solido #580
- fix web: conditionally import dart:isolate in realtime_stream.dart for full Web and WASM compatibility

## 5.3.0 (13 Nov 2026)
This version introduces real-time audio generation and processing capabilities to `flutter_soloud`, unlocking low-latency PCM streaming, custom DSP callbacks, and third-party VST3 audio plugin hosting on desktop platforms.

1. Real-Time PCM Streaming (`setRealtimeStream`) [***docs***](https://docs.page/alnitak/flutter_soloud_docs/advanced/realtime_streaming)
- **Instantaneous audio injection**: Push raw PCM audio (Float32 or Int16) directly into SoLoud's active mixer output window with ultra-low latency.
  - **Clocked & scheduled delivery**: Supports sample-accurate audio scheduling anchored to physics time (`pushRealtimeClocked`) or engine clock time (`pushRealtimeScheduled`).
  - **Flexible producers**: Push audio directly from the Main Isolate, a dedicated worker Isolate via `SoLoudIsolate`, or the Web platform.
  - **Underrun protection**: Uses lock-free SPSC ring buffering with built-in micro-fades to eliminate audio clicks during buffer starvation.
2. Procedural Custom Audio Sources (`createCustomAudioSource`) [***docs***](https://docs.page/alnitak/flutter_soloud_docs/advanced/custom_dsp)
  - **Real-time audio generation**: Synthesize audio dynamically on the audio mixing thread using synchronous native (C/C++/Rust) or Web (JS/Wasm) callbacks.
  - **First-class SoLoud integration**: Custom sources behave like standard audio sources—they can be played, paused, looped, volume/panned, spatialized in 3D (`play3d`), and routed through mixing buses.
3. Custom Multi-Slot DSP Filters (`customFilter`) [***docs***](https://docs.page/alnitak/flutter_soloud_docs/advanced/custom_dsp)
  - **Up to 8 slots per scope**: Attach custom DSP processing blocks to the Global mixer, any `Bus`, or individual `AudioSource`s.
    - **Native & Web callbacks**: Run custom C function pointers or Web JS functions directly in the audio pipeline.
    - **Parameter automation & bypass**: Full support for SoLoud's built-in parameter automation (`fadeFilterParameter`, `oscillateFilterParameter`), wet/dry mixing, and zero-cost hard bypass.
4. Desktop VST3 Plugin Hosting (`Vst3Host`) [***docs***](https://docs.page/alnitak/flutter_soloud_docs/advanced/vst3_hosting)
  - **Host external audio plugins**: Load third-party 64-bit Steinberg VST3 plugins on macOS, Windows, and Linux.
  - **Effects & instruments**:
    - Insert VST3 audio effects directly into any `CustomFilterSlot` on Global or Bus scopes.
    - Play VST3 virtual instruments/synths as `CustomAudioSource`s with real-time MIDI input (Note On/Off, CC, Pitch Bend).
  - **Native GUI editor windows**: Open the plugin's native editor GUI in a standalone floating window (macOS NSView, Windows HWND, Linux X11) with bidirectional parameter synchronization.
  - **State & presets**: Inspect parameters and save/load plugin state chunks and `.vstpreset` files.
  - **Opt-in build configuration**: Enabled via `enable_vst3: true` in Dart Native Assets (`hook/build.dart`) using precompiled hosting libraries, keeping the core plugin lightweight with zero overhead for mobile and web builds.
5. New Example Demonstrations (`example/lib/realtime_audio` [***docs***](https://docs.page/alnitak/flutter_soloud_docs/examples/realtime_audio))
  - **Realtime PCM Synth**: Interactive synthesizer rendering audio chunks in real time.
  - **Isolate Drum Sequencer**: Sample-accurate multi-track drum sequencer running in a background isolate.
  - **Custom DSP Workbench**: Live signal generator and custom filter playground with modulatable parameters.
  - **VST3 Plugin Rack & Piano**: Complete host example featuring an interactive on-screen piano keyboard, effect slots, MIDI routing, and native plugin GUI window management.
6. Other fixes and improvements on v5.3.0
- feat: add **getHardwareOutputLatency** to measure OS/hardware presentation delay
- feat: added waveform support to `AmplitudeModulatorFilter` (`waveform`: Sine, Triangle, Square, Saw)
- fix iOS: resume audio playback after returning from background on iOS 16+ where `wasSuspended` interruption reason is no longer sent #573
- fix: `FreeverbFilter` no longer doubles the dry signal. At `wet` 0 the output now equals the input (it used to be +6 dB), and the dry part of any wet/dry mix is half as loud as in 5.2.x; mixes tuned against the old level will sound quieter
- fix: `FlangerFilter` on a stereo sound sweeps at the rate it is set to, with both channels in step. It used to advance its LFO once per channel per frame, so a 10 Hz setting swept at 20 Hz with the right channel ahead of the left; stereo flanger settings tuned against the old behaviour will sweep half as fast. Thanks to @Colton127 #612
- fix: a fade on a voice group fades each voice from its own volume, pan or speed. It used to start every voice from the first voice's value. Thanks to @Colton127 #612
- fix: with `renderAheadFrames`, a speed change on a playing voice takes effect at the next mix quantum after the playhead (up to one quantum later, about 23 ms at 1024 frames and 44.1 kHz) instead of skipping part of the source. Thanks to @Colton127 #612
- fix: `FilterParam.value` of a global filter that is not active throws `SoLoudFilterNotFoundException`, as it already did for a voice or a bus; it used to return 9999. `bandFrequency()` of an equalizer that is not active returns the band's default frequency. Thanks to @Colton127 #612
- fix: setting or reading a filter parameter of a `MixingBus` before `playOnEngine()` throws `SoLoudSoundHandleNotFoundCppException`; it used to be silently lost. Thanks to @Colton127 #612
- fix: `disposeAllSources()` also deactivates every global filter and forgets the custom filter callbacks. Thanks to @Colton127 #612
- fix: a waveform played at a negative frequency (`setWaveformFreq`) plays backwards. It used to drift out of range or hold at a constant level. Thanks to @Colton127 #612
- fix: a `MixingBus` mixes at the engine's sample rate. It used to mix at 44100 Hz whatever the engine's rate, so on a 48 kHz engine a sound started in a bus with `playScheduled`, `playClocked` or `setDelaySamples` started about 9% late (a start 4 s ahead was heard 0.35 s late), and everything played through a bus was resampled twice. Thanks to @Colton127 #613
- perf: multiplatform SIMD acceleration (ARM64/ARMv7 NEON, x86/x86_64 SSE2/AVX2, and WebAssembly SIMD128) across core mixing, linear/Catmull-Rom voice resampling, panning, clipping, and PCM format conversions
- perf: accelerated DSP filters, FFT, and synthesis
- perf: reduced real-time lock contention and memory traffic with `O(1)` active-sound/handle hash maps, event-driven `MixerOutput` capture wakeups, and chunked planar native decoding on all platforms
- fix: resolved native memory leaks, 64-byte cache-line alignment and false-sharing issues, `PCM_S32LE` full-scale saturation wrap-around, and an FFI buffer overflow in `getFilterParamNames`
- fix: don't drop the end of a voice that doesn't loop. Thanks to @Colton127 #604
- fix: remove double slash in plugin asset path for web initialization #606
- fix windows: prevent process hang at exit when engine is not deinitialized #608
- fix android: detect ADTS before AC-3 syncwords. Thanks to @EmiDS17 #611

### 5.2.3 (5 Nov 2026)
- fix win arm64: include `<malloc.h>` on MSVC for Windows ARM64 compilation #603
- fix: resampler skips up to one source sample per 512-sample block (solve hearing clicks when buffer size is 512). Thanks to @NomiAdam #602

### 5.2.2 (28 Oct 2026)
- perf: block-copy pull buffer stream chunks into native memory. Thanks to @riderous #594
- feat: per-bus audio visualization via `Bus.setVisualizationEnabled`, `Bus.getVisualizationEnabled`, and the `Bus.audioVisualizationEvents` stream (#590). Also fixes `Bus.getChannelVolume` and `SoLoud.getApproximateVolume` to accurately return peak volume levels. Thanks to @Colton127 #592
- perf: native visualization worker backs off to 50 ms polling when audio is idle (reducing idle CPU wakeups), and adds single-in-flight packet backpressure to eliminate event backlogs if Dart falls behind. Thanks to @Colton127 #592
- fix: visualization memory safety and lifecycle hardening: Dart receives dedicated packet copies instead of referencing reused native buffers, and resolves potential deadlocks during hot restart or FlutterEngine detach. Thanks to @Colton127 #592
- fix: bus lifecycle and voice routing fixes: resolved use-after-free on bus filter updates when a bus voice stops, prevented invalid voice annexing/playing into dead or unplayed buses, and added strict channel index validation. Thanks to @Colton127 #592
- fix: loading a long M4A/MP4, AAC, AC-3, E-AC-3 or Ogg Opus/FLAC file blocked `disposeSource`, `disposeAllSources`, `loadMem`, device start/stop and other calls until its decode finished, freezing the UI and causing ANRs on Android. `loadFile`, `loadMem` and `joinTwoSources` now decode outside the engine locks. Thanks to @Colton127 #589.
- feat android: `AndroidAAudioAttributes.voiceCommunication` tags the AAudio stream as `usage = voiceCommunication` / `contentType = speech` (with `lowLatency: false`), so Android's voice processing takes what SoLoud plays as a call's far end: the echo canceller of a voice-communication microphone (e.g. flutter_recorder's `AndroidInputPreset.voiceCommunication`) removes it. For voice chat and voice assistants on a loudspeaker. The native `setAndroidAAudioAttributes` now takes the enum's value (0 unset, 1 media/music, 2 voice communication/speech) instead of a managed flag; 0 and 1 mean what they did. Thanks to @myavuzokumus #586
- feat android: `SoLoud.instance.setAndroidAAudioAttributes(attributes)` changes the attributes while the engine runs, reopening the output device with them as `changeDevice()` does (voices and sounds kept): play as media normally and as a call's far end during voice chat. Thanks to @myavuzokumus #586

### 5.2.1 (13 Oct 2026)
- fix android: harden native AAC/M4A MediaCodec decoding against buffer overruns, descriptor leaks, and stalls, and fail pending loads on deinit. Thanks to @Colton127 #584
- perf & fix: direct file decoding for M4A/MP4 across desktop/mobile platforms, guarantee Android sandbox TMPDIR, and improve Windows/Linux error checks #585
- fix: support parsing multiple consecutive ID3 tags in audio stream decoders
- update dr_libs (dr_wav, dr_flac, dr_mp3)

### 5.2.0 (10 Oct 2026)
- **Extended audio formats**: Added cross-platform support for decoding **M4A**, **MP4 (audio tracks)**, **AAC** (ADTS), **AC-3** (Dolby Digital), and **E-AC-3** (Dolby Digital Plus):
  - **Whole-file & memory loading**: `loadFile`, `loadAsset`, `loadMem`, and `loadUrl` support M4A, MP4, AAC, AC-3, and E-AC-3 via platform-native decoders (AudioToolbox on iOS/macOS, MediaCodec on Android, MediaFoundation on Windows, Web Audio API on Web, and FFmpeg on Linux).
  - **Push & pull buffer streaming**: `setBufferStream` and `setPullBufferStream` support real-time streaming of AAC (ADTS), AC-3, and E-AC-3 elementary streams with automatic format detection (`BufferType.auto`). *(Note: MP4/M4A containers require random access and are not streamable via chunk buffers; AC-3/E-AC-3 streaming is not supported on Web in any browser due to browser engine limitations).*
  - **Audio metadata parsing**: Added metadata extraction (title, artist, album, date, genre, etc.) for M4A, AAC, and AC-3/E-AC-3 streams.
  - **Linux runtime support**: Extended OS formats on Linux dynamically load system FFmpeg shared libraries (`libavcodec` and `libavformat`) at runtime when available. Core formats (MP3, WAV, Ogg Vorbis/Opus, FLAC) continue to work out of the box with bundled decoders.
  - **Android decoding optimizations**: Implemented pipelined MediaCodec buffer bursts and single-pass elementary stream decoding to reduce audio loading latency.
- **Parametric equalizer upgrade**: Converted equalizer filter from triangular response to true Gaussian bell curves on a logarithmic frequency scale with independent per-band center frequency (`bandFreq(i)`) and Q factor (`bandQ(i)`) controls across up to 64 bands, with default distribution from 30 Hz to 12 kHz. Added interactive `EqGraph` visualization widget to the example app #579.
- fix: crash (use-after-free on the audio thread) when disposing a playing `MixingBus` that has filters attached. Thanks to @Colton127 #581
- feat: filtes used on a single audio source now works also on the Web
- feat Apple: add privacy manifest for iOS and macOS #577
- fix: correct Ogg Opus decoder streaming loop for very short sounds #576

### 5.1.5 (30 Sep 2026)
- fix: Android device enumeration crash and AAudio route-change race conditions. Thanks to @Colton127 #572
- fix: prevent `setLinuxAudioBackend()` from running on non Linux platforms. Thanks to @Colton127 #572
- fix iOS: resume playback after returning from background suspension #573

### 5.1.4 (28 Sep 2026)
- fix: Android libflutter_soloud_plugin.so has no GNU build ID since the build-hook migration #570

### 5.1.3 (28 Sep 2026)
- added `AmplitudeModulatorFilter`: a sine ring modulator (bipolar amplitude modulation, `output = input * sin(2π·frequency·t)` at full wet) with `wet` and `frequency` (0.1–20000 Hz) parameters, available globally, per sound and per bus via `filters.amplitudeModulatorFilter`. Thanks to @Colton127 #566
- silence clang warnings on Android. Thanks to @eugrro #561
- fix: advance the mix clock under the audio mutex (playScheduled could start a voice one buffer early). Thanks to @AndrzejKaczynski #562
- fix: prevent unconditional buffer appending for ICY streams in mp3 decoder #564. Thanks to @john-Mcan #563

### 5.1.2 (19 Sep 2026)
- fix: resolve Linux `.so` library bundling using runtime SONAME #560

### 5.1.1 (15 Sep 2026)
- harden asset and URL loader against engine deinit races #558
- trashed old `.xcframework`s from the plugin, which are no longer used since build Hooks was introduced #558

### 5.1.0 (15 Sep 2026)
- implemented the algorithm according to the W3C Web Audio API Specification to compute FFT.
- added `setFftDecibelRange` to set the decibel range for FFT magnitude normalization.
- **Linux audio backend selection**: Added `LinuxAudioBackend` enum and `SoLoud.instance.setLinuxAudioBackend(backend)` to select or dynamically switch audio backends (ALSA, PulseAudio, JACK) at runtime or choose it in the new `init()` parameter #557.
- **Prebuilt Xiph libraries consolidation**: Precompiled Xiph binaries across all platforms are now cleanly organized in `xiph/prebuild/<platform>/`, keeping platform folders clean and ensuring packaged apps (Android AAB/APK, iOS IPA, macOS APP, Windows EXE) bundle all codecs out of the box with zero external build dependencies #556.
- **Platform-specific Xiph hook options**: Added `<platform>_use_system_libs` (to link against system packages on desktop) and `<platform>_force_build_libs` (to compile from source via CMake into `.dart_tool/`) under `hooks.user_defines.flutter_soloud` in `pubspec.yaml`. See [docs](https://docs.page/alnitak/flutter_soloud_docs/get_started/xiph_libs) for more info #556.
- **Runtime error diagnostics**: Added descriptive troubleshooting logs when system libraries fail to load at runtime, with package manager commands for Ubuntu/Debian, Arch, Fedora, macOS Homebrew, and Windows #556.

### 5.0.2 (4 Sep 2026)
- removed ".github" for the possible location to install skills

### 5.0.1 (4 Sep 2026)
- Rename agent skills to hyphenated names for Zed compatibility. Thanks to @Kunstderfug #550

### 5.0.0 (3 Sep 2026)
> - **⚠️ IMPORTANT CHANGES in v5 ⚠️**:
>   - **breaking change: web loader rename**: Renamed `web/init_module.dart`. Update `web/index.html` to:
>     ```html
>     <script src="assets/packages/flutter_soloud/web/init_soloud.js" defer></script>
>     ```
>     This script will automatically load single thread or multi thread WASM module, which uses AudioWorklet, depending on the server configuration. [***See docs***](https://docs.page/alnitak/flutter_soloud_docs/get_started/web_notes).
>   - **breaking change:** `NO_XIPH_LIBS` is now configured via hook user-defines in the *app* pubspec instead of an environment variable:
>     ```yaml
>     hooks:
>       user_defines:
>         flutter_soloud:
>           no_xiph_libs: true
>     ```
>     [***See docs***](https://docs.page/alnitak/flutter_soloud_docs/get_started/no_xiph_libs).
>   - **breaking change: audio visualization overhaul:** Replaced the legacy `AudioData` polling class with a reactive stream: `SoLoud.instance.audioVisualizationEvents` emitting `AudioVisualizationData`. [***See docs***](https://docs.page/alnitak/flutter_soloud_docs/visualization/audio_data).

---

- added **Agent Skills**: Install or update the skills in your project by running:
  ```bash
  dart run flutter_soloud:skills
  # or this to check whether installed skills are up to date
  dart run flutter_soloud:skills --check
  ```
- **AudioSource source tracking**: Added `soundPath` and `tempFilePath` to `AudioSource` to query the source identifier (`path`, asset `key`, or `url`) and any temporary file created on disk on native platforms.

### 5.0.0-pre.3 (30 Aug 2026)
- fix: removed unused `FLAC++` headers from macOS and iOS include directories that caused compile-time errors in Xcode. Fixes #545.

### 5.0.0-pre.2 (30 Aug 2026)
- **breaking change: build system migration to Dart build hooks** (https://dart.dev/tools/hooks):
  - Android, iOS, macOS, Linux and Windows native code is now compiled by `hook/build.dart` (`package:hooks` + `package:native_toolchain_c`) instead of per-platform plumbing (Android CMake, iOS/macOS CocoaPods script phases, SwiftPM unity build). No CMake or podspec script phases are needed anymore.
  - The Xiph libraries (Opus/Ogg/Vorbis/FLAC) are no longer compiled from source during the app build: the prebuilt artifacts shipped in this repo are linked (statically on Apple, bundled as shared libraries on Android/Windows).
  - **breaking change:** `NO_XIPH_LIBS` is now configured via hook user-defines in the *app* pubspec instead of an environment variable:
    ```yaml
    hooks:
      user_defines:
        flutter_soloud:
          no_xiph_libs: true
    ```
  - The FFI surface in `src/bindings.cpp` now has a real header, `src/bindings.h`, which is the single ffigen entry point (the hand-maintained `src/ffi_gen_tmp.h` is gone).
  - Dart bindings now use `@Native` with asset id `package:flutter_soloud/src/bindings.cpp`; the native library is resolved by the VM, so no `DynamicLibrary.open`/force-load/`STRIP_STYLE` workarounds are needed.
  - Web is unchanged: hooks do not cover web, the emscripten build in `web/` is still used.

### 5.0.0-pre.1 (26 Aug 2026)
- **breaking change: audio visualization overhaul**:
  - Replaced the legacy `AudioData` polling class with a reactive stream: `SoLoud.instance.audioVisualizationEvents` emitting `AudioVisualizationData`.
  - FFT data is now computed using SIMD-accelerated `pffft` with Blackman windowing and temporal smoothing.
  - `setVisualizationEnabled()` now accepts `windowSize` (powers of two from 128 to 8192, default 256), `kind` (`wave`, `fft`, `waveAndFft`), and `channel` (`VisualizationChannel.merged`, `VisualizationChannel.all`, or a specific channel index).

### 5.0.0-pre.0 (25 Aug 2026)
> **TL;DR**:
> - **Render-ahead ring (native)**: Ultra-low keypress-to-sound latency via retroactive mixing into a lookahead ring buffer (mostly real-time audio for `playScheduled` and `playClocked` calls which play in the current audio frame, e.g. 10 ms latency).
> - **Device management & async control**: Non-blocking device start/stop, async `changeDevice()`, and configurable idle timeouts to save power/wakelocks.
> - **breaking change**: `changeDevice()` now returns `Future<void>` instead of `void`.
> - **breaking change: Web AudioWorklet**: Dedicated audio thread rendering on Web (immune to UI/GC jank) when cross-origin isolated. Use `<script src="assets/packages/flutter_soloud/web/init_soloud.js" defer></script>` in `index.html` to automatically detect which module can be used on the web server.
> - **Lifecycle fixes**: Native engine lifecycle is now tied to `FlutterEngine` to fix hot-restart leaks.
> - **Extended playback controls**: Added `scale`, `looping`, `loopinStart`, and `loopingEnd` to all `play*` methods.
---
- added experimental render-ahead ring (native only): `SoLoud.init()` accepts `devicePeriodFrames` and `renderAheadFrames`. When enabled, the engine mixes ahead into an internal ring and mixes new `play()` calls retroactively, reducing keypress-to-sound latency down to the device period even with a large `bufferSize`. New getters: `getPlayheadTime()`, `getOutputLatency()`, and `isRenderAheadEnabled`.
- added `play3dScheduled()` and `Bus.play3dScheduled()` to schedule 3D spatial sounds with sample accuracy at an absolute engine time.
- added the `scale`, `looping`, `loopinStart`, and `loopingEnd` parameters to all the `play*` methods
- fix: `changeDevice()` now selects the system default device when called without an argument and reports device-change failures instead of silently succeeding. Thanks to @Colton127 #532
- fix: native engine and callback lifetime now follows the owning FlutterEngine on Android, iOS, and macOS, preventing stale callbacks and orphaned audio resources after hot restart or engine destruction. Fixes #126. Thanks to @Colton127 #355
- added `stopAudioDevice()` / `startAudioDevice()` to control the audio output device without deinitializing the engine. Loaded sounds, active voices and filter state are all preserved, so playback resumes exactly where it left off. Thanks to @Colton127 #508
- added `getAudioDeviceState()`, returning the actual current device state as an `AudioDeviceState` enum (`uninitialized`, `stopped`, `started`, `starting`, `stopping`). It is a cheap synchronous read and is safe to call before `init()`. Thanks to @Colton127 #508
- added `setAudioDeviceIdleTimeout()` to configure how long the output device keeps running while the engine is idle before it is stopped: `null` keeps it running indefinitely, `Duration.zero` stops it as soon as possible, a positive duration sets the grace period (default 500 ms). Thanks to @Colton127 #508
- added `SoLoud.audioDeviceStartFailures`, a stream that reports an *automatic* output-device start failing. Voice state is untouched, so the usual recovery is `await startAudioDevice()`. Thanks to @Colton127 #508
- **breaking change**: `changeDevice()` now returns `Future<void>` instead of `void` and runs off the UI thread. Await it to know when the swap finished. Thanks to @Colton127 #508
- **behaviour change**: the automatic device start triggered by `play()`, `play3d()`, `setPause()`, `pauseSwitch()`, `speechText()`, `playClocked()`, `play3dClocked()`, `playScheduled()` and `play3dScheduled()` no longer blocks the UI thread. These methods therefore no longer throw `SoLoudAudioDeviceFailedToStartCppException` — listen to `audioDeviceStartFailures` for those failures. Voice-allocation failures still throw `SoLoudFailedToStartPlaybackCppException`, and `startAudioDevice()` and `changeDevice()` still report device-start failures to their caller. Thanks to @Colton127 #508
- Android now stops the audio device when idle (no active voices) like every other platform, releasing the audioserver `AudioMix` partial wakelock #250. Use `setAudioDeviceIdleTimeout(null)` to keep it running.
- fix: a voice created with `paused: true` is no longer silently unpaused by the buffer-stream buffering logic.
- many internal fixes: device operations are serialized and race-free, OS interruptions can no longer race device operations, a failed device start rebuilds and retries once, and engine teardown no longer crashes, hangs, or spuriously restarts the device while notifications are in flight. Thanks to @Colton127 #508
- web: **AudioWorklet rendering**. A second, multi-threaded WASM build flavor (`libflutter_soloud_plugin_mt.js/.wasm`, compiled with `-pthread`/`SharedArrayBuffer` + `MA_ENABLE_AUDIO_WORKLETS` + `-sAUDIO_WORKLET=1 -sWASM_WORKERS=1 -sASYNCIFY=1`) renders audio on a real-time AudioWorklet thread instead of the deprecated main-thread `ScriptProcessorNode`, making mixing immune to Flutter UI/GC jank. `init_soloud.js` picks it automatically only when the page is cross-origin isolated (COOP/COEP headers); everywhere else the single-threaded `ScriptProcessorNode` flavor is used, so hosts that cannot send those headers (e.g. game portals) keep working unchanged #523
- **breaking change: web NOTE**: due to the latter, in the `index.html` only the row below should be left: `<script src="assets/packages/flutter_soloud/web/init_soloud.js" defer></script>`

### 4.1.7 (8 Aug 2026)
- fix: a device change that still fails now reports `SoLoudAudioDeviceFailedToStartCppException` instead of hanging. Thanks to @Colton127 #533
- fix: `changeDevice()` now selects the system default device when called without an argument and reports device-change failures instead of silently succeeding. Thanks to @Colton127 #533
- fix: `init()` no longer blocks the UI thread while the audio device starts. On Android a slow or busy audio HAL could stall the platform thread long enough for the app to be reported as not responding; engine startup and teardown now run on a short-lived worker isolate. Thanks to @Colton127 #533
- added `deinitAsync()`, a non-blocking counterpart to `deinit()`. `deinit()` is unchanged and still supported, but it can stall the UI thread when it lands while `init()` is still starting the device — prefer `deinitAsync()` in new code. Thanks to @Colton127 #533

### 4.1.6 (3 Aug 2026)
- fix: iOS/macOS SPM build fails with error: unknown argument: '-Wl,-undefined,dynamic_lookup' #530
- web: dropped `-pthread`/`SharedArrayBuffer` from the WASM build. The requirement for COOP/COEP headers (cross-origin isolation) is gone and the plugin now works on hosts that cannot set them (e.g. game portals like CrazyGames/Poki). Moving the use of threads for a future release #523

### 4.1.5 (3 Aug 2026)
- fix web: crash with `--optimization-level=0` due to HEAPU8.buffer declared as JSArrayBuffer #526
- fix: missing guard for NO_XIPH_LIBS that prevents building when using it #528
- fix: playback errors are no longer silently ignored. `play` (and its variants), `pauseSwitch`, `setPause` and `stop` now report failures instead of returning success with an unusable handle. Note: these methods can now throw where they previously failed silently. Thanks to @Colton127 #527
  - added `PlayerErrors.audioDeviceFailedToStart` and `PlayerErrors.failedToStartPlayback` (with matching exceptions), so you can catch device/playback startup failures specifically.
- fix: wrong exceptions for `loadFile`/`loadMem`/`seek`. Out-of-memory and not-implemented errors were mapped to unrelated exceptions (e.g. "DLL not found" for low memory); they now throw the correct ones. Thanks to @Colton127 #527
- fix: a failed load no longer also raises an uncatchable async error — the future you `await` is the only error channel now. Thanks to @Colton127 #527

### 4.1.4 (31 Jul 2026)
- fix: the voice-ended callback is no longer invoked while SoLoud's audio mutex is held. The symptom was a wedged engine: handles and sources still looked valid, no audio was produced, and `deinit()` never completed. Ended voices are now queued and dispatched once the mutex is released. Thanks to @Colton127 #518
- fix: on macOS/iOS, the first CocoaPods build after a clean no longer fails with "Build input file cannot be found: libflutter_soloud_plugin.a"
- fix: deactivate a sound filter couldn't be activate again #525

### 4.1.3 (29 Jul 2026)
- another SPM fix: add wav_stream_decoder.cpp to SPM unity build (crash on Apple platforms)

### 4.1.2 (29 Jul 2026)
- now when passing a `time` <= 0 to `fadeFilterParameter` or to `oscillateFilterParameter` the value is set. Before was a no-op #519
- added tests to check set, get, fade parameters for all the filters.

### 4.1.1 (28 Jul 2026)
- ios SPM fix: include mixer_output with relative path #514

### 4.1.0 (28 Jul 2026)
- added **pull-buffer streaming API** (`setPullBufferStream`, `addPullBufferDataStream`, `getPullBufferTimeRange`) with support for MP3, WAV, FLAC, Ogg Opus, Ogg Vorbis, and Ogg FLAC.
- get rid of stb_vorbis c file in favor of the Xiph OGG libraries for Opus, Vorbis, and FLAC.
- buffer stream now supports FLAC and WAV formats besides Ogg with Opus, Vorbis, and FLAC containers.
- reduced initial buffer data from 32 to 4 KB to let the buffer to start playing faster.
- now the auto-pause when the buffer needs more audio works as expected and respect the player pause state (it doesn't automatically unpause when there is enough data in the buffer if the player was paused).
- websocket example: added play/pause and touch to seek to the buffer visual widget.
- added `autoDispose` parameter to `setBufferStream` to automatically dispose the sound when it is finished. This eliminates the need to manually call disposeSource.
- **added mixer output capture**: capture the master mixer output as a `Stream<Uint8List>` in PCM (F32LE, S8, S16LE, S32LE) or compressed formats (Opus, Vorbis, FLAC, WAV). See `SoLoud.startMixerOutputStream` / `stopMixerOutputStream` / `isMixerOutputStreamRunning`.
- added `mixer_capture` example (`example/lib/mixer_capture/mixer_capture.dart`) that shows how to capture the master mix and save it to a file.
- **web note**: the web build requires `--wasm` (or any server that sends `Cross-Origin-Opener-Policy: same-origin` and `Cross-Origin-Embedder-Policy: require-corp` headers) because the WASM module uses `SharedArrayBuffer` for the audio thread. Running with `flutter run -d chrome` without `--wasm` is not supported by the default dev server. Please see the doc [here](https://docs.page/alnitak/flutter_soloud_docs/get_started/web_notes).
- **added `SoLoudIsolate`**, an isolate-safe singleton for running mixer output capture (and other safe operations, for now only `readSamplesFrom*`) from a non-main isolate without touching the main isolate's loader, filters, or event callbacks.
- added `example/lib/mixer_capture/isolate_capture_test.dart` to demostrate mixer output capture from a separate isolate.
- added native loop end points through `loopingEndAt` and the live `getLoopEndPoint` / `setLoopEndPoint` APIs, allowing half-open `[start, end)` loop regions #499. Thanks to @Kunstderfug
- **added `playClocked` and `play3dClocked`** (plus `Bus.playClocked` / `Bus.play3dClocked`) for sample-accurate scheduled playback, along with the related `setDelaySamples`, `getStreamTime` and `resetStreamTime` (re-anchor the clocked-play clock) APIs. The sounds are spaced with sub-millisecond accuracy regardless of the engine buffer size instead of clumping at buffer boundaries.
- added a "use playClocked" checkbox to the **metronome example** to show the difference between `play` and `playClocked`.
- **added `getEngineTime`, `playScheduled`, `stopScheduled` and `fadeScheduled`** (plus `Bus.playScheduled`) for score/manifest-style scheduling pinned to the engine's own clock: read `getEngineTime` once and schedule a batch of sounds at absolute engine times, with sample accuracy and no ~2 s window limit like `playClocked`. `playScheduled` accepts an optional `duration` to stop the sound automatically, and `fadeScheduled` a `thenStop` flag to stop the sound when the fade ends. Scheduled stops are sample-accurate (not quantized to output buffer boundaries like `scheduleStop`).
- fix shutdown crash "Callback invoked after it has been deleted": `deinit()` now stops the engine (joining the audio thread) before closing the Dart `NativeCallable` trampolines, so voices ending from the mixing thread can no longer call into deleted callbacks while tearing down.
- fix: stop() can throw uncaught "Bad state: Future already completed" when the native voiceEnded event races the internal 300 ms timeout #510
- output a warning when NO_OPUS_OGG_LIBS is set #511. Thanks to @filiph

### 4.0.13 (20 Jul 2026)
- fix: Waveform audio sources do not match engine sample rate #501. Thanks to @Colton127

### 4.0.12 (30 Jun 2026)
- add `lowLatency` init option to allow recordable Android output #492. Thanks to @MjnMixael
- added WAV to Buffer streams supported formats. Fixes loading wav files from web #494

### 4.0.11 (22 Jun 2026)
- fix web: don't spawn the deferred-pause std::thread on web (Aborted() in initEngine) #488. Thanks to @felixmin

### 4.0.10 (20 Jun 2026)
- wait some ms to pause device when there are no more sounds playing #486

### 4.0.9 (13 Jun 2026)
- Windows: prevent the compiler from complaining about `min` and `max` macros. Fixes #483

### 4.0.8 (10 Jun 2026)
- fix released buffer stream size reporting #480. Thanks to @Kunstderfug
- load Ogg Opus/flac files through buffer stream fallback #479. Thanks to @Kunstderfug

### 4.0.7 (1 Jun 2026)
- add look-ahead brickwall limiter and fix planar DSP indexing #468. Thanks to @Kunstderfug
- fix iOS CocoaPods wrapper double compile #467. Thanks to @DavidPluxia
- fix Apple: added linker settings to not strip symbols when building the ipa using SPM #472
- Android fix: fix audio crackling using `BufferingType.released` on some Android devices #476
- Android fix: quick play & stop causes glitches and probably UI jank #478
- fix: the `wet` parameter of parametric eq was not evaluated #477

### 4.0.6 (17 May 2026)
- Fix iOS SPM miniaudio duplicate symbols #465. Thanks to @coolswood

### 4.0.5 (13 May 2026)
- fix sample count calculations in BufferStreamInstance and BufferStream #462
- fix Apple: removed hardcoded `-flto` compile arg in Package.swift #463
- prevent header name collision build error when the app uses other native plugins like `flutter_zxing` which uses the common.h source file name too #464

### 4.0.4 (4 May 2026)
- fix Apple: build forcing to add c++ std lib #456
- fix reading Opus with non-standard samplerate #457

### 4.0.3 (24 Apr 2026)
- fix: rebind Dart callbacks after hot restart #444. Thanks to @skylartaylor
- fix: retain BufferStream callbacks until disposal #445. Thanks to @skylartaylor
- fix: removed the asserts in the init method #453
- web fix: small sound bleed after stop and play #446
- web fix: new way to load audio from memory (loadAssets and loadMem) on web to solve UI freeze when loading

### 4.0.2 (10 Apr 2026)
- apple: fix building issue with XCode

### 4.0.1 (9 Apr 2026)
- fixed get eq params other than bands values
- added frequency getter to parametric equalizer (ie: `soloud.filters.parametricEqFilter.bandFrequency(index)`)
- removed some warnings from native build
- warn mac users to install cmake if not already installed

### 4.0.0 (3 Apr 2026)
- fix: some OGG audio files don't trigger `SoundEventType.handleIsNoMoreValid`
- fix: setBufferStream fails to decode small MP3 files under 32 KB #434. Thanks to @chaudharydeepanshu
- fix web: `createVoiceGroup` return was interpreted as a signed int instead of an unsigned because it always has the sign bit flag
- fixed switching output devices on macOS and maybe on other platforms, didn't initialize the new one correctly
- added some more tests
- removed deprecated `equalizerFilter` in favor of `parametricEqFilter`

### 4.0.0-pre.3 (29 Mar 2026)
- fix: FFI symbol stripping causing "symbol not found" errors in iOS/macOS when uploading to App Store #431
- fix decreasing volume when adding a bus to another

### 4.0.0-pre.2 (28 Mar 2026)
- macOS/iOS fix: check for cmake in the path while building
- iOS simulator: fix libs linking

### 4.0.0-pre.1 (26 Mar 2026)
- macOS fix: build error

### 4.0.0-pre.0 (24 Mar 2026)
- added Mixing Bus feature and example https://docs.page/alnitak/flutter_soloud_docs/advanced/mixing_bus
- added `getApproximateVolume` to get the approximate volume of a channel of the player
- added `autoDispose` parameter to `load*` methods to automatically dispose the sound when it is finished. This eliminates the need to manually call disposeSource
- added `playSource` to play a source from assets, URLs, or a file and automatically dispose of its `AudioSource` when it is finished
- added `filters/parametric_eq.dart` example
- added parametric equalizer with 1 to 64 bands and FFT window size from 32 to 4096 for quality and performance
- added Swift Package Manager support
- improved quality and performance of the pitchshift filter #313
- CocoaPods now uses cmake to compile the plugin always in release mode for macOS and iOS
- conditional import of `js` and `wasm` only on web (no more included on other platforms)
- win fix: UTF8 file name conversion was causing crash or file not found #427
- fixed a possible crash during app shutdown
- possible fix for #333 which caused an ANR on Android when stopping/deinit or closing the app
- Linux feat: choose to link ogg, opus, vorbis, and flac libraries from the system with `TRY_SYSTEM_LIBS_FIRST=1` environment variable #421. Useful for Raspberry Pi because the precompiled libs are available only for x86_64.
- Android fix: elevate audio thread priority on Android #396. Thanks to @djkingCanada
- Android: build optimizations
---
***breaking changes***
- bump Flutter version to 3.41.0 and Dart to 3.11.0
- play, play3d, speechText, are now sync
- renamed `NO_OPUS_OGG_LIBS` environment variable to `NO_XIPH_LIBS`
- renamed `SoLoudOpusOggVorbisLibsNotAvailableException` to `SoLoudXiphLibsNotAvailableException`
- renamed `areOpusOggLibsAvailable` to `areXiphLibsAvailable`

### 3.5.4 (22 Mar 2026)
- remove wasm/js assets for non-web builds#425. Thanks to @adil192

### 3.5.3 (21 Mar 2026)
- fix: compilation error on Windows #423

### 3.5.2 (18 Mar 2026)
- fix: wire miniaudio backend pause/resume to stop AudioUnit on iOS #406. Thanks to @sbauly
- updated audio_context example to demostrate how to integrate with `audio_session` and `audio_service`

### 3.5.1 (14 Mar 2026)
- `getStreamTimeConsumed` returns the wrong time for s16le and s8 #419
- win fix: hang on app exit #413
- win fix: prevent Windows message pump from going unresponsive with plugins like `desktop_drop` and maybe others #401
- fix: only unpause when buffer covers playback position #393. Thanks to @nukes
- wasm fix: runtimeType error when voice ended #414

### 3.5.0 (1 Mar 2026)
- Harden loader temp directory logic #404. Thanks to @filiph
- updated audio_context example

### 3.4.10 (2 Feb 2026)
- fix loadMem issue after deinit #399

### 3.4.9 (21 Jan 2026)
- fix crash when seeking with a negative value #386
- Linux fix: don't use -msse on arm64 builds #395. Thanks to @adil192
- Android fix: enable AAudio with runtime API level check for safe fallback #397. Thanks to @djkingCanada

### 3.4.8 (29 Dec 2025)
- fix MP3 stream decoding missing last few seconds of audio #381

### 3.4.7 (18 Dec 2025)
- fix: null check before accessing sound in seek() #384. Thanks to @9AZX

### 3.4.6 (4 Dec 2025)
- win fix: loadMem/loadAsset futures never finish when run in parallel with the same file #376 

### 3.4.5 (22 Nov 2025)
- fixed `Bad state: Future already completed` error during integration tests. Thanks to @Taormina #373
- win: don't copy pdb file when in profile mode avoiding build error. Fixes #372

### 3.4.4 (17 Nov 2025)
- fix: Crash during hot-restart using Dart 3.10 #369

### 3.4.3 (13 Nov 2025)
- fix Android: crashes after opus stream playback #365
- fix: Compressor seems to introduce "choppy" sound #367

### 3.4.2 (8 Nov 2025)
- fix Android: NO_OPUS_OGG_LIBS for Android build used in `gradle.properties` not always worked #358. And Thanks to @mingjunsiek #361 #354
- fix: memory leak in FlutterSoLoudFfi.addAudioDataStream #359. Thanks to @DarthRainbows

### 3.4.1 (30 Oct 2025)
- crash when adding data as PCM data on v3.4.0 #348
- builds failing for macOS with NO_OPUS_OGG_LIBS=1 #350
- using AudioData.getAudioData, when wave data is zero, also the FFT data should be zero #349

### 3.4.0 (28 Oct 2025)
- added support for OGG FLAC and its metadata to BufferStream #294
- fix Opus BufferStream end clicks on short sounds #344. Thanks to @eddyleelin
- fix a crash on old Windows PCs with CPUs that don't support AVX2 extensions (using now SSE2) #340
- fixed `Player::findByHandle` crash in some circumstancies #342

### 3.3.9 (21 Oct 2025)
- iOS: revert the fix for #330
- removed experimental tag for `allInstancesFinished`

### 3.3.8 (13 Oct 2025)
- fix: audio stream with released mode failed to consume BufferStream #335 #318
- iOS fix: maybe fixed no sound probably in older iOS devices without AirPods #330
- fix: incorrect seek position on multi-channel audio streams #328

### 3.3.7 (25 Sep 2025)
- iOS fix: update build_iOS.sh to make fat libraries #315. Thanks to @kumamotone
- fix: stop() takes too much time #312

### 3.3.6 (11 Sep 2025)
- win fix: compilation error #309

### 3.3.5 (11 Sep 2025)
- fix sample rate detection for Opus and Vorbis audio streams

### 3.3.4 (10 Sep 2025)
- use of dr_mp3.h instead of minimp3 for streaming MP3
- fix crash when calling addAudioDataStream before play #306

### 3.3.3 (4 Sep 2025)
- fix seek a buffer stream actually seeks at half the wanted position #296

### 3.3.2 (3 Sep 2025)
- fixed stuttering with MP3 streams #301
- fixed a Web bug when compiling with WASM in release mode.

### 3.3.1 (27 Aug 2025)
- fix win: fix build error #292

### 3.3.0 (25 Aug 2025)
- Added support for mp3 streams
- Added support for Vorbis streams
- Added `web_radio.dart` example to demonstrate how to receive an audio stream (ie, an icecast stream) and then add the audio chunks to BufferStream
- Add `BufferType.auto` to auto detect ogg/opus/vorbis/mp3 streams
- Deprecate `BufferType.opus` in favor of `BufferType.auto`
- Get TAGs info also while streaming and not only by sending chunks of an audio file. For MP3s, the TAGs are obtained from ID3V2 or passing `icy-metaint` (obtained from the header of the online stream) before adding audio chunks to the BufferStream. New metadata is notified by the `onMetadata` callback of `setBufferStream`

### 3.2.7 (18 Aug 2025)
- feat: allow to specify NO_OPUS_OGG_LIBS in Android build config #282. Thanks to @ekuleshov
- fix: 16KB memory page size for Android because of Play Console warning #283
- fix pub points

### 3.2.5 (10 Aug 2025)
- macos fix: `abseil` not found when using this plugin with some other native plugins like firebase #280. Thanks to @jochy.

### 3.2.4 (5 Aug 2025)
- ios fix: `abseil` not found when using this plugin with some other native plugins like firebase #271

### 3.2.3 (3 Aug 2025)
- fix 16 KB native library alignment on Android #248
- fix build issue on iOS and macOS #265 #266
- fix: the `seek` method was causing inconsistent behavior when using `BufferStream` in `BufferingType.released` mode. It is now supported in `BufferingType.preserved` mode.

### 3.2.2 (16 Jul 2025)
- OGG is now also supported using `readSamplesFrom*` methods.
- fix getPosition and buffering for released buffer.

### 3.2.1 (28 Jun 2025)
- fix #104, #245, #249. It is now possible to use a 3rd party plugin like `audio_session` to manage audio context.
- new audio context example in `example/lib/audio_context/audio_context.dart`.
- fix GetPosition returned value for buffer streams.
- fix Web hot reload/restart #258 and #259.

### 3.1.12 (21 Jun 2025)
- added `getStreamTimeConsumed()` to get the time consumed by a buffer stream of kind `BufferingType.released`. Since the position of this kind of stream is always 0, this method is useful to know the time already played.
- fix pause/unpause on audio stream buffering.
- added `buffer_stream/simple_noise_stream.dart` example.

### 3.1.11 (16 Jun 2025)
- fix: Loading the same AudioSource twice (in parallel) crashes #247
- fix win: force cmake to build the plugin in release mode even if building in debug

### 3.1.10 (8 May 2025)
- fix: Setting pan doesn't cancel pan oscillation #239

### 3.1.9 (8 May 2025)
- fix: `disposeSource` crash on Android #240

### 3.1.8 (2 May 2025)
- fix: adding audio data to an unended BufferStream throws error #235

### 3.1.7 (23 Apr 2025)
- docs: clarify docs regarding `semitones` and `shift` parameters of the `pitchShiftFilter` #233 by @bemain
- fix: `readSamplesFrom*()` works again
- more accurate samples average in `readSamplesFrom*`

### 3.1.6 (19 Apr 2025)
- fix: passing a group handle to `seek()` throws error #228
- fix: `listPlaybackDevices` fails to retrieve devices when the device prefix contains Chinese characters #227 by @WHYBBE

### 3.1.5 (17 Apr 2025)
- fix: when the speed is changed, after seeking, the `getPosition()` returns the wrong position #223

### 3.1.4 (6 Apr 2025)
- fix building issue with XCode 16.3 #217

### 3.1.3 (31 Mar 2025)
- fix `listPlaybackDevices` on Web #214
- log `maxActiveVoiceCountReached` exception with Level.INFO #212

### 3.1.2 (27 Mar 2025)
- enhanced documentation clarity and organization by moving it to the dedicated [flutter_soloud_docs](https://github.com/alnitak/flutter_soloud_docs) repo. Powered by [docs.page](https://docs.page/) from Invertase and can be viewed [here](https://docs.page/alnitak/flutter_soloud_docs).
- Web fix: Uncaught (in promise) TypeError #208
- fix: error when loading very short MP3 files #181

### 3.1.1 (21 Mar 2025)
- fix: Sounds seemingly "backed up in a queue" when playing too many at once #204

### 3.1.0 (18 Mar 2025)
- when calling `AudioData.getAudioData` is now possible to check if the audio data is the same as before. Useful to visualize waveforms. This is because `AudioData.getAudioData` returns the current data in the buffer and if it is called before the buffer has been updated, it will return the previous data.
- better FFT data for a better visualization.
- added `resetBufferStream` method to `SoLoud`. It happens that when playing a stream, maybe from the web, it is necessary to change it to another source. The player continues to play the already added audio data to the buffer. This method can be used to reset the buffer and start with the new audio data.

### 3.0.3 (7 Mar 2025)
- it's now possible to choose to not link opus and ogg libraries (see `NO_OPUS_OGG_LIBS.md`). Fix for #191 and #192.

### 3.0.2 (25 Feb 2025)
- fixed crash when trying to play a sound after deactivating its active filter #189

### 3.0.1 (20 Feb 2025)
- fix: error while calling listPlaybackDevices() #186.
- Android example folder recreated.

### 3.0.0 (13 Feb 2025)
- `BufferStream` now supports 2 type of buffering:
  - `BufferingType.preserved` (default): preserve the data already in the buffer while playing.
  - `BufferingType.released`: free the memory of the already played data for longer playback.
- breaking change: splitted [maxBufferSize] to [maxBufferSizeBytes] and [maxBufferSizeDuration] in `SoLoud.setBufferStream`. This gives the user a way to choose the maximum buffer size using bytes or time.
- breaking change: removed `initialized` getter in favor of `isInitialized`
- removed deprecated `timeout` parameter in `SoLoud.init`.
- removed deprecated `filter_params.dart`.
- fixed biquad resonant filter `frequency` default parameter #179
- fix: on some unclear conditions `isInitialized` returns false on MacOS after the engine starts with no error #177
- fix: Call `loadMem` will crash the application #174.

### 3.0.0-pre.0 (2 Feb 2025)
- fix: clicks and pops when changing waveform frequency #156.
- added `Limiter` and `Compressor` filters (see `example/lib/filters/`).
- added BufferStream #148. Now it's possible to add audio data and listen to it. It provides a customizable buffering length which automatically pauses the playing handle if there is not enough data, for example, when receiving audio data from the web. It also provides a callback that allows you to know when the buffering is started and stopped. The audio data can of of the following formats:
  - `s8` signed 8 bit
  - `s16le` signed 16 bit little endian
  - `s32le` signed 32 bit little endian
  - `f32le` float 32 bit little endian
  - `opus` Opus codec compressed audio with Ogg container. Useful for streaming from the Web (ie using OpenAI APIs).
- fixed Web Worker initialization non-fatal error that could occur on Web.
- fixed sound distortion using a single pitchShift filter and changing the relative play speed #154.
- fixed the use of `LoadMode.disk` on the Web platform, which in some cases caused the `allInstancesFinished` event to not be emitted.
- improved performance on Web, MacOS and iOS.
- getting wave and FFT samples is now simpler and faster.
- To avoid future incompatibilities when using other WASM compiled plugins, it is now necessary to add a new script to `index.html`:
  ```
  <script src="assets/packages/flutter_soloud/web/libflutter_soloud_plugin.js" defer></script>
  <script src="assets/packages/flutter_soloud/web/init_module.dart.js" defer></script>
  ```

### 2.1.7 (29 Oct 2024)
- added `listPlaybackDevices` to get all the OS output devices available.
- added `deviceId` parameter to the `init()` method. You can choose which device is delegated to output the audio.
- added `changeDevice` method to change the output playback device on-the-fly.
- fix: now throws when loading a file that might be corrupt #145.

### 2.1.6 (17 Oct 2024)
- fixed a bug that caused an error when loading a sound more than twice.

### 2.1.5 (11 Oct 2024)
- added `readSamplesFrom*()` methods to read N audio data within a time range from a file or memory #75. Example in `example/lib/wave_data/wave_data.dart`.

### 2.1.4 (18 Sep 2024)
- fixed waveform generation, which somehow oscillates frequencies after some time #129.
- fixed iOS compilation by rising minimum iOS version to 13 #128.
- fixed iOS compilation on the new MacOS 15 with XCode 16 #130.

### 2.1.3 (7 Sep 2024)
- added audio_data example.
- added compatibility for Web platform in the pubspec.
- bug fix when loading multiple audio files asynchronously.
- better error message when something goes wrong loading a file.

### 2.1.2 (29 Aug 2024)
- bug fix when loading multiple audio files asynchronously.

### 2.1.1 (28 Aug 2024)
- added `bool isActive` and `int index` getters to filters.
- added a `timeStretch()` method to the single pitchshift filter.
- fixed building error on Windows.
- updated examples.

### 2.1.0 (23 Aug 2024)
- added support for the Web platform.
- added `getPan()`, `setPan()` and `setPanAbsolute()`.
- added `loadMem()` to read the given audio file bytes buffer (not RAW data). Useful for the Web platform.
- fixed `getFilterParamNames()`.
- added `AudioData` class to manage audio samples.
- added player initialization parameters: sample rate, buffer size, number of channels (mono, stereo, quad, 5.1, 7.1).
- added voice groups.
- it's now possible to set filters not only globally, but also to single audio sources (not on the web platform).
- fade and oscillate filter parameters.
- experimental capture feature removed.
- now accessing the filter has been simplified with the use of `SoLoud.filters` and `AudioSource.filters` to use global and single sound filters.

### 2.0.2 (23 May 2024)
- Fixed wrong exception raised by `setVolume()` when a handle is no more valid.

### 2.0.1 (6 May 2024)
- Fix init error on hot restart.

### 2.0.0 (5 Apr 2024)
- A giant leap forward from the previous version (many thanks to Filip Hráček).
- Major changes to API. There are quick fixes (`dart fix`) to automatically rename many changed APIs.
- `SoLoud` methods now throw instead of returning a PlayerErrors object.
- added `getActiveVoiceCount()` to get concurrent sounds that are playing at the moment.
- added `countAudioSource()` to get concurrent sounds that are playing a specific audio source.
- added `getVoiceCount()` to get the number of voices the application has told SoLoud to play.
- added `getMaxActiveVoiceCount()` to get the current maximum active voice count.
- added `setMaxActiveVoiceCount()` to set the current maximum active voice count.
- added `setProtectVoice()` and `getProtectVoice()` to get/set the protect voice flag.
- `SoLoud.activeSounds` is now an `Iterable` instead of a `List`.
- All time-related parameters and return values are now `Duration` type.
  Before, they were `double`.
- Added new (experimental) `AudioSource.allInstancesFinished` stream. 
  This can be used to more easily await times when it's safe to dispose 
  the sound. For example:

  ```dart
  final source = soloud.loadAsset('...');
  // Wait for the first time all the instances of the sound are finished
  // (finished playing or were stopped with soloud.stop()).
  source.allInstancesFinished.first.then(
    // Dispose of the sound.
    (_) => soloud.disposeSound(source)
  );
  soloud.play(source);
  ```
- added `looping` and `loopingStartAt` properties to `SoLoud.play()` and `SoLoud.play3d()`.
- added `SoLoud.getLooping()` to retrieve the looping state of a sound.
- added `SoLoud.getLoopPoint()` and `SoLoud.setLoopPoint()` to get and set the looping start position of a sound.
- New methods `SoLoud.loadAsset()` and `SoLoud.loadUrl()` to load audio from assets and URLs, respectively.
- added `mode` property to `SoLoud.loadFile()` and `SoloudTools.loadFrom*` to prevent to load the whole audio data into memory:
    - *LoadMode.memory* by default. Means less CPU, more memory allocated.
    - *LoadMode.disk* means more CPU, less memory allocated. Lags can occur while seeking MP3s, especially when using a slider.
- Switched from `print()` logging to using the standard `package:logging`.
  See `README.md` to learn how to capture log messages and how to filter them.
- The capture feature is on experimental stage to be fine-tuned in the near future. All methods related to audio capture have been extracted to a separate class. 
  So now, there are two classes:
    - `SoLoud` for _playing_ audio
    - `SoLoudCapture` for _capturing_ audio
- The Web platform is a work in progress, stay tuned!
- Switched LICENSE from Apache-2.0 to MIT.

### 2.0.0-pre.5 (4 Apr 2024)
- getLoopPoint now returns Duration.
- Major changes to API docs and README.
- Renamed `SoLoud.disposeSound` to `SoLoud.disposeSource`.
  Quick fix available.
- Renamed `SoLoud.disposeAllSound` to `SoLoud.disposeAllSources`.
  Quick fix available.
- Removed unused `AudioSource.keys` property.
- Switched LICENSE from Apache-2.0 to MIT.

### 2.0.0-pre.4 (21 Mar 2024)
- some little fixes.

### 2.0.0-pre.3 (20 Mar 2024)
- added `getActiveVoiceCount()` to get concurrent sounds that are playing at the moment.
- added `countAudioSource()` to get concurrent sounds that are playing a specific audio source.
- added `getVoiceCount()` to get the number of voices the application has told SoLoud to play.
- added `getMaxActiveVoiceCount()` to get the current maximum active voice count.
- added `setMaxActiveVoiceCount()` to set the current maximum active voice count.
- added `setProtectVoice()` and `getProtectVoice()` to get/set the protect voice flag.
- All time-related parameters and return values are now `Duration` type.
  Before, they were `double`.
- Fixed velocity computation bug in `example/`.
- Renamed `SoundEvent` to `SoundEventType`. Quick fix available.
- `SoundProps.soundEvents` is now a `Stream`, not a `StreamController`
- `SoundProps.soundEvents` stream is now closed automatically when
  `SoLoud.disposeSound()` is called.
- `SoLoud.activeSounds` is now an `Iterable` instead of a `List`
  (therefore, it cannot be modified from outside the package).
- Renamed `SoLoud.getFxParams` to `SoLoud.getFilterParameter`.
  This mimics the C++ API name.
  Quick fix available.
- Renamed `SoLoud.setFxParams` to `SoLoud.setFilterParameter`. 
  This mimics the C++ API name.
  Quick fix available.
- Renamed `SoundProps` to `AudioSource`. Quick fix available.
- Added new (experimental) `AudioSource.allInstancesFinished` stream. 
  This can be used to more easily await times when it's safe to dispose 
  the sound. For example:

  ```dart
  final source = soloud.loadAsset('...');
  // Wait for the first time all the instances of the sound are finished
  // (finished playing or were stopped with soloud.stop()).
  source.allInstancesFinished.first.then(
    // Dispose of the sound.
    (_) => soloud.disposeSound(source)
  );
  soloud.play(source);
  ```
- Deprecated `shutdown()`. Replaced with the synchronous `deinit()`.
  Quick fix available.
- Renamed `initialize()` to `init()`, in order to come closer to the original
  C++ API, and also to have a symmetry (`init`/`deinit`).
  Quick fix available.

### 2.0.0-pre.2 (14 Mar 2024)

NOTE: This version is much more breaking than the ones before it.
It might be worth it to first upgrade your code to `2.0.0-pre.1`,
use the quick fixes to rename the methods, and only then upgrade 
to `2.0.0-pre.2` and beyond.

- `SoLoud` methods now throw instead of returning a `PlayerErrors` object.
  This is a massive breaking change, but it makes the package API
  more idiomatic and easier to use.
  
  Before:

  ```dart
  final ret = await SoLoud.play(sound);
  if (ret.error != PlayerErrors.noError) {
    print('Oh no! ${ret.error}');
  } else {
    print('Playing sound with new handle: ${ret.newHandle}');
  }
  ```

  After:

  ```dart
  try {
    final handle = await SoLoud.play(sound);
    print('Playing sound with new handle: $handle');
  } on SoLoudException catch (e) {
    print('Oh no! $e');
  }
  ```

### 2.0.0-pre.1 (12 Mar 2024)
- added `looping` and `loopingStartAt` properties to `SoLoud.play()` and `SoLoud.play3d()`.
- added `SoLoud.getLooping()` to retrieve the looping state of a sound.
- added `SoLoud.getLoopPoint()` and `SoLoud.setLoopPoint()` to get and set the looping start position of a sound.
- New methods `SoLoud.loadAsset()` and `SoLoud.loadUrl()` to load audio
  from assets and URLs, respectively. These replace the old
  `SoloudTools.loadFrom*` methods (which are now deprecated).
  - The new methods also correctly invalidate the temporary files
    (for example, when an asset changes between versions of the app,
    we don't want to play the old file).
- Rename `SoloudTools` to `SoLoudTools` for consistency. (Quick fix available.)
- Rename `SoLoudTools.initSounds` to `SoLoudTools.createNotes` for clarity.
  (Quick fix available.)

### 2.0.0-pre.0 (11 Mar 2024)
- added `bool SoLoud.getVisualizationEnabled()` to get the current state of the visualization.
- added `mode` property to `SoLoud.loadFile()` and `SoloudTools.loadFrom*` to prevent loading the whole audio data into memory:
    - *LoadMode.memory* by default. Means less CPU, more memory allocated.
    - *LoadMode.disk* means more CPU, less memory allocated. Lags can occur while seeking MP3s, especially when using a slider.
- Switched from `print()` logging to using the standard `package:logging`.
  See `README.md` to learn how to capture log messages and how to filter
  them.
- Renamed `SoLoud.startIsolate()` to `SoLoud.initialize()`
- Renamed `SoLoud.stopIsolate()` to `SoLoud.shutdown()`
- Removed `SoLoud.initEngine()` (it shouldn't be called manually)
- None of the renaming changes are strictly breaking (yet). 
  The old method names still exist as aliases to the new names, and are
  merely marked `@deprecated`. There is a quick fix (`dart fix`) 
  to automatically rename them.
- The singleton SoLoud instance is now accessible through `SoLoud.instance`.
  Accessing it through `SoLoud()` is now deprecated.
    - This change cannot be automated through a Quick Fix. 
      You will need to manually replace `SoLoud()` with `SoLoud.instance`
      in your code.
- All methods related to audio capture have been extracted to a separate class. 
  So now, there are two classes:
    - `SoLoud` for _playing_ audio
    - `SoLoudCapture` for _capturing_ audio
- The `SoLoud` class is now an `interface` class.
  This means you can _implement_ it (e.g. for mocking in tests) but you can't
  _extend_ it. This reduces the
  [fragile base class problem](https://en.wikipedia.org/wiki/Fragile_base_class)
  and makes the API easier to evolve.
- Added a new, more usable way of finding out whether the audio engine
  is initialized and ready to use:
    - `SoLoud.initialized` (returns a future, safe to check during initialization)
      - This is a much easier way to check engine readiness than
        subscribing to `SoLoud.audioEvents` and waiting for 
        the `isolateStarted` event.
    - `SoLoud.isInitialized` (returns synchronously)
    - previous methods to check readiness (`isPlayerInited` and `isIsolateRunning()`)
      are now deprecated
- `SoLoud.initialize()` can now be safely called during engine
  shutdown. It will wait for the engine to shut down before
  re-initializing it. Same for `SoLoud.shutdown()`, which will 
  wait for the engine to initialize before shutting it down,
  to avoid various race conditions.
- Sound handles and sound hashes are now typed: `SoundHandle` and `SoundHash`
  instead of raw integers.
  This prevents erroneously passing a sound handle as a sound hash,
  for example. This is a breaking API change, but, in practice, shouldn't
  be much of a problem, since these objects were always meant as
  identifiers (to be taken from some API calls and put into others).
- `SoundProps.handle` renamed to `SoundProps.handles` (because it's a Set)
  and also disallowed modifying it from outside the package.
- All fields of `SoundProps` marked `final`. This is a breaking change
  but unlikely to have an effect (as most users hopefully don't assign
  to these fields).

### 1.2.5 (2 Mar 2024)
- updated mp3, flac and wav decoders
- updated miniaudio to 0.11.21
- fixed the doppler effect in 3D audio example

### 1.2.4
fixed compilation on Windows

### 1.2.3
- fixed compilation on iOS and macOS

### 1.2.2
- waveform example page updated with sound FXs
- added sound FXs
    - biquadResonantFilter
    - eqFilter
    - echoFilter
    - lofiFilter
    - flangerFilter
    - bassboostFilter
    - waveShaperFilter
    - robotizeFilter
    - freeverbFilter

### 1.2.1
- bound some more SoLoud functionalities:
    - fadeGlobalVolume
    - fadeVolume
    - fadePan
    - fadeRelativePlaySpeed
    - schedulePause
    - scheduleStop
    - oscillateVolume
    - oscillatePan
    - oscillateRelativePlaySpeed
    - oscillateGlobalVolume
- waveform example page updated

### 1.2.0
- added waveform generator
- added a test page for waveform
- added some tests in `tests` dir
- miniaudio updated to v0.11.18

### 1.1.1
- *SoLoud().loadFile* now can return *PlayerErrors.fileAlreadyLoaded* when a sound has already been loaded previously. It still returns the SoundProps sound. It's not a breaking error.
- added *Soloud().disposeAllSound* to stop and dispose all active sounds

**breaking change**: *Soloud().stopSound* has been renamed to *Soloud().disposeSound*

### 1.1.0
added load sound tools:
- SoloudLoadingTool.loadFromAssets()
- SoloudLoadingTool.loadFromFile()
- SoloudLoadingTool.loadFromUrl()

added also a spin around example

### 1.0.0
- added 3D audio with example

### 0.9.0
- added capture from the microphone with an example

### 0.1.0

Initial release:
* Supported on Linux, Windows, Mac, Android, and iOS
* Multiple voices, capable of playing different sounds simultaneously or even repeating the same sound multiple times on top of each other
* Includes a speech synthesizer
* Supports various common formats such as 8, 16, and 32-bit WAVs, floating point WAVs, OGG, MP3, and FLAC
* Enables real-time retrieval of audio FFT and wave data
