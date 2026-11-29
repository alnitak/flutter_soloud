// ignore_for_file: public_member_api_docs

import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';

enum LimiterEnum {
  wet,
  threshold,
  outputCeiling,
  kneeWidth,
  releaseTime,
  attackTime;

  final List<double> _mins = const [0, -60, -60, 0, 1, 0.1];
  final List<double> _maxs = const [1, 0, 0, 30, 1000, 200];
  final List<double> _defs = const [1, -3, -1, 6, 50, 1];

  double get min => _mins[index];
  double get max => _maxs[index];
  double get def => _defs[index];

  @override
  String toString() => switch (this) {
    LimiterEnum.wet => 'Wet',
    LimiterEnum.threshold => 'Threshold / Drive',
    LimiterEnum.outputCeiling => 'Output Ceiling',
    LimiterEnum.kneeWidth => 'Knee Width',
    LimiterEnum.releaseTime => 'Release Time',
    LimiterEnum.attackTime => 'Attack Time',
  };
}

abstract class _LimiterInternal extends FilterBase {
  const _LimiterInternal(SoundHash? soundHash, int? busId)
    : super(FilterType.limiterFilter, soundHash, busId);

  LimiterEnum get queryWet => LimiterEnum.wet;
  LimiterEnum get queryThreshold => LimiterEnum.threshold;
  LimiterEnum get queryOutputCeiling => LimiterEnum.outputCeiling;
  LimiterEnum get queryKneeWidth => LimiterEnum.kneeWidth;
  LimiterEnum get queryReleaseTime => LimiterEnum.releaseTime;
  LimiterEnum get queryAttackTime => LimiterEnum.attackTime;
}

class LimiterSingle extends _LimiterInternal {
  LimiterSingle(super.soundHash, super.busId);

  FilterParam wet({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    LimiterEnum.wet.index,
    LimiterEnum.wet.min,
    LimiterEnum.wet.max,
  );

  FilterParam threshold({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    LimiterEnum.threshold.index,
    LimiterEnum.threshold.min,
    LimiterEnum.threshold.max,
  );

  FilterParam outputCeiling({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    LimiterEnum.outputCeiling.index,
    LimiterEnum.outputCeiling.min,
    LimiterEnum.outputCeiling.max,
  );

  FilterParam kneeWidth({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    LimiterEnum.kneeWidth.index,
    LimiterEnum.kneeWidth.min,
    LimiterEnum.kneeWidth.max,
  );

  FilterParam releaseTime({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    LimiterEnum.releaseTime.index,
    LimiterEnum.releaseTime.min,
    LimiterEnum.releaseTime.max,
  );

  FilterParam attackTime({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    LimiterEnum.attackTime.index,
    LimiterEnum.attackTime.min,
    LimiterEnum.attackTime.max,
  );
}

class LimiterGlobal extends _LimiterInternal {
  const LimiterGlobal() : super(null, null);

  FilterParam get wet => FilterParam(
    null,
    null,
    filterType,
    LimiterEnum.wet.index,
    LimiterEnum.wet.min,
    LimiterEnum.wet.max,
  );

  FilterParam get threshold => FilterParam(
    null,
    null,
    filterType,
    LimiterEnum.threshold.index,
    LimiterEnum.threshold.min,
    LimiterEnum.threshold.max,
  );

  FilterParam get outputCeiling => FilterParam(
    null,
    null,
    filterType,
    LimiterEnum.outputCeiling.index,
    LimiterEnum.outputCeiling.min,
    LimiterEnum.outputCeiling.max,
  );

  FilterParam get kneeWidth => FilterParam(
    null,
    null,
    filterType,
    LimiterEnum.kneeWidth.index,
    LimiterEnum.kneeWidth.min,
    LimiterEnum.kneeWidth.max,
  );

  FilterParam get releaseTime => FilterParam(
    null,
    null,
    filterType,
    LimiterEnum.releaseTime.index,
    LimiterEnum.releaseTime.min,
    LimiterEnum.releaseTime.max,
  );

  FilterParam get attackTime => FilterParam(
    null,
    null,
    filterType,
    LimiterEnum.attackTime.index,
    LimiterEnum.attackTime.min,
    LimiterEnum.attackTime.max,
  );
}
