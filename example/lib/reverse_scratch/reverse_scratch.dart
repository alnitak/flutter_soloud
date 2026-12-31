import 'dart:async';
import 'dart:developer' as dev;
import 'dart:math' as math;

import 'package:flutter/foundation.dart';
import 'package:flutter/scheduler.dart';
import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:logging/logging.dart';
import 'package:material_ui/material_ui.dart';

/// Reverse playback and scratch example.
///
/// The song plays forwards and backwards, and a finger (or the mouse) moves
/// it with the disc, as a DJ does with a record:
// ```
// /// The finger touches the disc: the sound stops there.
// position = SoLoud.instance.scratchBegin(handle);
// /// The finger moves: the sound goes to [position], in both directions.
// SoLoud.instance.scratchTo(handle, position, timeStamp: event.timeStamp);
// /// The finger leaves the disc: the sound goes back to its own speed.
// SoLoud.instance.scratchEnd(handle);
// ```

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

  /// Initialize the player. With a small buffer the sound follows the finger
  /// more closely.
  await SoLoud.instance.init(bufferSize: kIsWeb ? 512 : 256);

  runApp(
    const MaterialApp(
      home: ReverseScratch(),
    ),
  );
}

class ReverseScratch extends StatefulWidget {
  const ReverseScratch({super.key});

  @override
  State<ReverseScratch> createState() => _ReverseScratchState();
}

class _ReverseScratchState extends State<ReverseScratch>
    with SingleTickerProviderStateMixin {
  /// How much of the sound a turn of the disc is: a record turns 33⅓ times a
  /// minute.
  static const turn = Duration(milliseconds: 1800);

  /// The size of the disc, before it is scaled to the space on the screen.
  static const discSize = 300.0;

  AudioSource? sound;
  SoundHandle? handle;

  /// Reads the values below from the player, at every frame.
  late final Ticker ticker;
  Duration position = Duration.zero;
  Duration length = Duration.zero;
  double speed = 1;
  bool paused = false;

  /// The time the disc takes to change its speed by 1 once it is let go.
  Duration inertia = const Duration(milliseconds: 150);

  /// The finger on the disc, and where in the sound it is.
  int? finger;
  Duration fingerPosition = Duration.zero;

  @override
  void initState() {
    super.initState();
    ticker = createTicker((_) => readPlayer());
    unawaited(loadSound());
  }

  @override
  void dispose() {
    ticker.dispose();
    SoLoud.instance.deinit();
    super.dispose();
  }

  Future<void> loadSound() async {
    /// To play backwards a sound must be in memory: this is the default
    /// [LoadMode].
    final loaded = await SoLoud.instance.loadAsset(
      'assets/audio/8_bit_mentality.mp3',
    );
    if (!mounted) return;
    sound = loaded;
    handle = SoLoud.instance.play(loaded, looping: true);
    unawaited(ticker.start());
  }

  void readPlayer() {
    setState(() {
      position = SoLoud.instance.getPosition(handle!);
      length = SoLoud.instance.getLength(sound!);
      speed = SoLoud.instance.getRelativePlaySpeed(handle!);
      paused = SoLoud.instance.getPause(handle!);
    });
  }

  void onPointerDown(PointerDownEvent event) {
    /// One finger at a time.
    if (finger != null) return;
    finger = event.pointer;
    fingerPosition = SoLoud.instance.scratchBegin(handle!);
  }

  void onPointerMove(PointerMoveEvent event) {
    if (event.pointer != finger) return;

    /// How far the finger has gone around the center of the disc.
    const center = Offset(discSize / 2, discSize / 2);
    final to = event.localPosition - center;
    final from = to - event.localDelta;
    var turns = (to.direction - from.direction) / (2 * math.pi);

    /// Always the short way round.
    turns -= turns.roundToDouble();

    fingerPosition += turn * turns;
    SoLoud.instance.scratchTo(
      handle!,
      fingerPosition,
      timeStamp: event.timeStamp,
    );
  }

  void onPointerUp(PointerEvent event) {
    if (event.pointer != finger) return;
    finger = null;
    SoLoud.instance.scratchEnd(handle!, inertia: inertia);
  }

  @override
  Widget build(BuildContext context) {
    return Scaffold(
      appBar: AppBar(title: const Text('Reverse and scratch')),
      body: handle == null
          ? const Center(child: CircularProgressIndicator())
          : SafeArea(
              minimum: const EdgeInsets.all(16),
              child: OrientationBuilder(
                builder: (context, orientation) {
                  return Flex(
                    direction: orientation == Orientation.portrait
                        ? Axis.vertical
                        : Axis.horizontal,
                    children: [
                      Expanded(child: SizedBox.expand(child: disc())),
                      Expanded(child: Center(child: controls())),
                    ],
                  );
                },
              ),
            ),
    );
  }

  /// The disc turns with the sound. While it is held it stays under the finger,
  /// that the sound follows a moment later.
  Widget disc() {
    final shown = finger == null ? position : fingerPosition;
    return FittedBox(
      /// Not a [GestureDetector], that waits for the finger to move a little.
      child: Listener(
        onPointerDown: onPointerDown,
        onPointerMove: onPointerMove,
        onPointerUp: onPointerUp,
        onPointerCancel: onPointerUp,
        child: Transform.rotate(
          angle: 2 * math.pi * (shown.inMicroseconds / turn.inMicroseconds),
          child: Container(
            width: discSize,
            height: discSize,
            decoration: const BoxDecoration(
              shape: BoxShape.circle,
              gradient: SweepGradient(
                colors: [
                  Colors.black,
                  Colors.black54,
                  Colors.black,
                  Colors.black54,
                  Colors.black,
                ],
              ),
            ),
            child: const Stack(
              children: [
                Center(
                  child: CircleAvatar(
                    radius: 50,
                    child: Icon(Icons.music_note, size: 50),
                  ),
                ),
                Align(
                  alignment: Alignment(0, -0.9),
                  child: Icon(Icons.circle, color: Colors.white),
                ),
              ],
            ),
          ),
        ),
      ),
    );
  }

  Widget controls() {
    return ListView(
      shrinkWrap: true,
      padding: const EdgeInsets.all(16),
      children: [
        const Text(
          'Put a finger on the disc and move it.',
          textAlign: TextAlign.center,
        ),
        Row(
          children: [
            IconButton.filled(
              onPressed: () => SoLoud.instance.pauseSwitch(handle!),
              icon: Icon(paused ? Icons.play_arrow : Icons.pause),
            ),
            Expanded(
              /// As the sound loops, its position can be a little past the end.
              child: Slider(
                max: length.inMilliseconds.toDouble(),
                value: math
                    .min(position.inMilliseconds, length.inMilliseconds)
                    .toDouble(),
                onChanged: (value) => unawaited(
                  SoLoud.instance.seek(
                    handle!,
                    Duration(milliseconds: value.toInt()),
                    fade: const Duration(milliseconds: 20),
                  ),
                ),
              ),
            ),
            Text('${time(position)} / ${time(length)}'),
          ],
        ),

        /// The direction. The speed is negative while the sound plays
        /// backwards.
        SwitchListTile(
          contentPadding: EdgeInsets.zero,
          title: const Text('Reverse'),
          value: speed < 0,
          onChanged: (reverse) {
            SoLoud.instance.setReverse(handle!, reverse);
          },
        ),
        slider(
          label: 'Speed: ${speed.toStringAsFixed(2)}',
          min: -2,
          max: 2,
          value: speed,
          onChanged: (value) {
            SoLoud.instance.setRelativePlaySpeed(handle!, value);
          },
        ),

        /// How the disc goes back to its own speed when the finger leaves it.
        slider(
          label: 'Inertia: ${inertia.inMilliseconds} ms',
          min: 0,
          max: 1000,
          value: inertia.inMilliseconds.toDouble(),
          onChanged: (value) {
            inertia = Duration(milliseconds: value.toInt());
          },
        ),

        /// The sound slows down, turns and speeds up again.
        OutlinedButton(
          onPressed: () => SoLoud.instance.fadeRelativePlaySpeed(
            handle!,
            -speed,
            const Duration(seconds: 1),
          ),
          child: const Text('Fade to the other direction'),
        ),
      ],
    );
  }

  Widget slider({
    required String label,
    required double min,
    required double max,
    required double value,
    required ValueChanged<double> onChanged,
  }) {
    return Row(
      children: [
        SizedBox(width: 110, child: Text(label)),
        Expanded(
          child: Slider(min: min, max: max, value: value, onChanged: onChanged),
        ),
      ],
    );
  }

  String time(Duration time) =>
      '${time.inMinutes}:${'${time.inSeconds % 60}'.padLeft(2, '0')}';
}
