// ignore_for_file: public_member_api_docs

import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/sound_handle.dart';
import 'package:flutter_soloud/src/sound_hash.dart';

enum CompressorEnum {
  wet,
  threshold,
  makeupGain,
  kneeWidth,
  ratio,
  attackTime,
  releaseTime;

  final List<double> _mins = const [0, -80, -40, 0, 1, 0, 0];
  final List<double> _maxs = const [1, 0, 40, 40, 10, 100, 1000];
  final List<double> _defs = const [1, -6, 0, 2, 3, 10, 100];

  double get min => _mins[index];
  double get max => _maxs[index];
  double get def => _defs[index];

  @override
  String toString() => switch (this) {
    CompressorEnum.wet => 'Wet',
    CompressorEnum.threshold => 'Threshold',
    CompressorEnum.makeupGain => 'Makeup Gain',
    CompressorEnum.kneeWidth => 'Knee Width',
    CompressorEnum.ratio => 'Ratio',
    CompressorEnum.attackTime => 'Attack Time',
    CompressorEnum.releaseTime => 'Release Time',
  };
}

abstract class _CompressorInternal extends FilterBase {
  const _CompressorInternal(SoundHash? soundHash, int? busId)
    : super(FilterType.compressorFilter, soundHash, busId);

  CompressorEnum get queryWet => CompressorEnum.wet;
  CompressorEnum get queryThreshold => CompressorEnum.threshold;
  CompressorEnum get queryMakeupGain => CompressorEnum.makeupGain;
  CompressorEnum get queryKneeWidth => CompressorEnum.kneeWidth;
  CompressorEnum get queryRatio => CompressorEnum.ratio;
  CompressorEnum get queryAttackTime => CompressorEnum.attackTime;
  CompressorEnum get queryReleaseTime => CompressorEnum.releaseTime;
}

class CompressorSingle extends _CompressorInternal {
  CompressorSingle(super.soundHash, super.busId);

  FilterParam wet({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.wet.index,
    CompressorEnum.wet.min,
    CompressorEnum.wet.max,
  );

  FilterParam threshold({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.threshold.index,
    CompressorEnum.threshold.min,
    CompressorEnum.threshold.max,
  );

  FilterParam makeupGain({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.makeupGain.index,
    CompressorEnum.makeupGain.min,
    CompressorEnum.makeupGain.max,
  );

  FilterParam kneeWidth({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.kneeWidth.index,
    CompressorEnum.kneeWidth.min,
    CompressorEnum.kneeWidth.max,
  );

  FilterParam ratio({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.ratio.index,
    CompressorEnum.ratio.min,
    CompressorEnum.ratio.max,
  );

  FilterParam attackTime({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.attackTime.index,
    CompressorEnum.attackTime.min,
    CompressorEnum.attackTime.max,
  );

  FilterParam releaseTime({SoundHandle? soundHandle}) => FilterParam.ofSource(
    soundHandle,
    super.busId,
    filterType,
    CompressorEnum.releaseTime.index,
    CompressorEnum.releaseTime.min,
    CompressorEnum.releaseTime.max,
  );
}

class CompressorGlobal extends _CompressorInternal {
  const CompressorGlobal() : super(null, null);

  FilterParam get wet => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.wet.index,
    CompressorEnum.wet.min,
    CompressorEnum.wet.max,
  );

  FilterParam get threshold => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.threshold.index,
    CompressorEnum.threshold.min,
    CompressorEnum.threshold.max,
  );

  FilterParam get makeupGain => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.makeupGain.index,
    CompressorEnum.makeupGain.min,
    CompressorEnum.makeupGain.max,
  );

  FilterParam get kneeWidth => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.kneeWidth.index,
    CompressorEnum.kneeWidth.min,
    CompressorEnum.kneeWidth.max,
  );

  FilterParam get ratio => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.ratio.index,
    CompressorEnum.ratio.min,
    CompressorEnum.ratio.max,
  );

  FilterParam get attackTime => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.attackTime.index,
    CompressorEnum.attackTime.min,
    CompressorEnum.attackTime.max,
  );

  FilterParam get releaseTime => FilterParam(
    null,
    null,
    filterType,
    CompressorEnum.releaseTime.index,
    CompressorEnum.releaseTime.min,
    CompressorEnum.releaseTime.max,
  );
}
