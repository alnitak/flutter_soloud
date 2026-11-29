// The types of the filters and of their parameters are part of the public
// library: code that only imports `package:flutter_soloud/flutter_soloud.dart`
// can name what the `filters` getters return, to keep a filter in a field,
// pass it to a function or write a helper over its parameters.
//
// This file imports nothing from `src/`, so it stops compiling if one of
// those types is no longer exported.

import 'package:flutter_soloud/flutter_soloud.dart';
import 'package:flutter_test/flutter_test.dart';

/// A helper an app could not write without the exported types: the range of
/// a parameter, whatever its filter.
String describe(FilterParam parameter) => '${parameter.min}..${parameter.max}';

/// Another one: whether any of [filters] is active.
bool anyActive(List<FilterBase> filters) =>
    filters.any((filter) => filter.isActive);

/// Names the type of every filter of a `FiltersGlobal`.
List<FilterBase> allGlobal(
  BiquadResonantGlobal biquadResonantFilter,
  EchoGlobal echoFilter,
  LofiGlobal lofiFilter,
  FlangerGlobal flangerFilter,
  BassBoostGlobal bassBoostFilter,
  WaveShaperGlobal waveShaperFilter,
  RobotizeGlobal robotizeFilter,
  FreeverbGlobal freeverbFilter,
  PitchShiftGlobal pitchShiftFilter,
  LimiterGlobal limiterFilter,
  CompressorGlobal compressorFilter,
  ParametricEqGlobal parametricEqFilter,
  AmplitudeModulatorGlobal amplitudeModulatorFilter,
  CustomFilterGlobal custom,
) => [
  biquadResonantFilter,
  echoFilter,
  lofiFilter,
  flangerFilter,
  bassBoostFilter,
  waveShaperFilter,
  robotizeFilter,
  freeverbFilter,
  pitchShiftFilter,
  limiterFilter,
  compressorFilter,
  parametricEqFilter,
  amplitudeModulatorFilter,
  custom,
];

/// Names the type of every filter of a `FiltersSingle`.
List<FilterBase> allSingle(
  BiquadResonantSingle biquadResonantFilter,
  EchoSingle echoFilter,
  LofiSingle lofiFilter,
  FlangerSingle flangerFilter,
  BassBoostSingle bassBoostFilter,
  WaveShaperSingle waveShaperFilter,
  RobotizeSingle robotizeFilter,
  FreeverbSingle freeverbFilter,
  PitchShiftSingle pitchShiftFilter,
  LimiterSingle limiterFilter,
  CompressorSingle compressorFilter,
  ParametricEqSingle parametricEqFilter,
  AmplitudeModulatorSingle amplitudeModulatorFilter,
  CustomFilterSingle custom,
) => [
  biquadResonantFilter,
  echoFilter,
  lofiFilter,
  flangerFilter,
  bassBoostFilter,
  waveShaperFilter,
  robotizeFilter,
  freeverbFilter,
  pitchShiftFilter,
  limiterFilter,
  compressorFilter,
  parametricEqFilter,
  amplitudeModulatorFilter,
  custom,
];

void main() {
  test('the filter collections and every filter of them can be named', () {
    // Never run: the engine is not initialized. It only has to compile.
    List<FilterBase> global(FiltersGlobal filters) => allGlobal(
      filters.biquadResonantFilter,
      filters.echoFilter,
      filters.lofiFilter,
      filters.flangerFilter,
      filters.bassBoostFilter,
      filters.waveShaperFilter,
      filters.robotizeFilter,
      filters.freeverbFilter,
      filters.pitchShiftFilter,
      filters.limiterFilter,
      filters.compressorFilter,
      filters.parametricEqFilter,
      filters.amplitudeModulatorFilter,
      filters.customFilter(0),
    );
    List<FilterBase> single(FiltersSingle filters) => allSingle(
      filters.biquadResonantFilter,
      filters.echoFilter,
      filters.lofiFilter,
      filters.flangerFilter,
      filters.bassBoostFilter,
      filters.waveShaperFilter,
      filters.robotizeFilter,
      filters.freeverbFilter,
      filters.pitchShiftFilter,
      filters.limiterFilter,
      filters.compressorFilter,
      filters.parametricEqFilter,
      filters.amplitudeModulatorFilter,
      filters.customFilter(0),
    );
    expect(global, isNotNull);
    expect(single, isNotNull);
    expect(describe, isNotNull);
    expect(anyActive, isNotNull);
  });

  test('the parameter descriptions can be named, with their ranges', () {
    // What the `query...` getters of a filter return.
    const delay = EchoEnum.delay;
    expect(delay.min, lessThan(delay.max));
    expect(delay.def, inInclusiveRange(delay.min, delay.max));

    final described = <String, Object>{
      'biquad': BiquadResonantEnum.frequency,
      'lofi': LofiEnum.bitdepth,
      'flanger': FlangerEnum.freq,
      'bassBoost': BassBoostEnum.boost,
      'waveShaper': WaveShaperEnum.amount,
      'robotize': RobotizeEnum.frequency,
      'freeverb': FreeverbEnum.roomSize,
      'pitchShift': PitchShiftEnum.semitones,
      'limiter': LimiterEnum.threshold,
      'compressor': CompressorEnum.ratio,
      'amplitudeModulator': AmplitudeModulatorEnum.frequency,
      'eqWet': ParametricEqParam.wet,
    };
    expect(described, hasLength(12));
    expect(FilterType.values, isNotEmpty);
  });
}
