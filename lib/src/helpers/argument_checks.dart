/// Throws an [ArgumentError] if [value] is NaN or infinite.
///
/// The audio engine works with finite floats only: a NaN or an infinity
/// passed as a volume, speed, position or parameter ends up as NaN samples
/// in the mix.
void checkFinite(double value, String name) {
  if (!value.isFinite) {
    throw ArgumentError.value(value, name, 'Must be a finite number.');
  }
}

/// Checks the `repeatEvery` argument of the clocked and the scheduled plays.
///
/// Throws an [ArgumentError] if [repeatEvery] is given and is not greater
/// than zero, or is given together with [looping]: a repeating sound plays
/// until it is stopped, so it has no end to loop from.
void checkRepeatEvery(Duration? repeatEvery, {required bool looping}) {
  if (repeatEvery == null) return;
  if (repeatEvery <= Duration.zero) {
    throw ArgumentError.value(
      repeatEvery,
      'repeatEvery',
      'Must be greater than zero.',
    );
  }
  if (looping) {
    throw ArgumentError.value(
      repeatEvery,
      'repeatEvery',
      'Cannot be used together with `looping`.',
    );
  }
}
