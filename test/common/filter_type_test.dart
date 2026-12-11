import 'dart:io';

import 'package:flutter_soloud/src/bindings/flutter_soloud_ffigen.dart'
    as native;
import 'package:flutter_soloud/src/filters/amplitude_modulator_filter.dart';
import 'package:flutter_soloud/src/filters/biquad_resonant_filter.dart';
import 'package:flutter_soloud/src/filters/custom_filter.dart';
import 'package:flutter_soloud/src/filters/filters.dart';
import 'package:flutter_soloud/src/sound_hash.dart';
import 'package:test/test.dart';

/// Parses the `FilterType` enumerators of `src/enums.h` in declaration order.
/// They have no explicit values, so each value is its position.
List<String> _nativeFilterTypes() {
  final source = File('src/enums.h').readAsStringSync();
  final body = RegExp(
    // The C++ declaration fixes the underlying type between the name and
    // the brace.
    r'typedef enum FilterType[^{]*\{(.*?)\} FilterType_t;',
    dotAll: true,
  ).firstMatch(source);
  expect(
    body,
    isNotNull,
    reason: 'Could not find the FilterType enum in src/enums.h',
  );
  return RegExp(
    r'^\s*(\w+)\s*,?\s*$',
    multiLine: true,
  ).allMatches(body!.group(1)!).map((m) => m.group(1)!).toList();
}

void main() {
  test('FilterType is in sync with src/enums.h and the ffigen bindings', () {
    final nativeNames = _nativeFilterTypes();
    expect(
      nativeNames.length,
      FilterType.values.length,
      reason:
          'The C++ `FilterType` enum has ${nativeNames.length} values while '
          'the Dart one has ${FilterType.values.length}. Filter types are '
          'passed over the ABI (and to WASM) as `FilterType.index`.',
    );
    expect(
      native.FilterType.values.map((e) => e.name).toList(),
      nativeNames,
      reason:
          'lib/src/bindings/flutter_soloud_ffigen.dart is stale: '
          'run `dart run ffigen --config ffigen.yaml`.',
    );
    for (final e in native.FilterType.values) {
      expect(e.value, nativeNames.indexOf(e.name));
    }
  });

  test('existing filter type values are not renumbered', () {
    const expected = {
      FilterType.biquadResonantFilter: 0,
      FilterType.echoFilter: 1,
      FilterType.lofiFilter: 2,
      FilterType.flangerFilter: 3,
      FilterType.bassboostFilter: 4,
      FilterType.waveShaperFilter: 5,
      FilterType.robotizeFilter: 6,
      FilterType.freeverbFilter: 7,
      FilterType.pitchShiftFilter: 8,
      FilterType.limiterFilter: 9,
      FilterType.compressorFilter: 10,
      FilterType.parametricEq: 11,
      FilterType.amplitudeModulatorFilter: 12,
      FilterType.customFilter: 13,
    };
    for (final MapEntry(key: type, value: index) in expected.entries) {
      expect(type.index, index, reason: '$type moved');
    }
  });

  test('amplitude modulator maps to the native AmplitudeModulatorFilter', () {
    const type = FilterType.amplitudeModulatorFilter;
    expect(
      native.FilterType.fromValue(type.index),
      native.FilterType.AmplitudeModulatorFilter,
    );
    expect(type.numParameters, 3);
    expect(type.toString(), 'Amplitude Modulator');
  });

  test(
    'custom filter maps to the native CustomFilter and supports 8 slots',
    () {
      const type = FilterType.customFilter;
      expect(
        native.FilterType.fromValue(type.index),
        native.FilterType.CustomFilter,
      );
      expect(type.numParameters, 8);
      expect(type.toString(), 'Custom Filter');

      const globalFilters = FiltersGlobal();
      final globalSlots = globalFilters.customFilters;
      expect(globalSlots.length, CustomFilterSlot.maxSlots);
      for (var i = 0; i < CustomFilterSlot.maxSlots; i++) {
        expect(globalSlots[i].slotIndex, i);
        expect(globalFilters.customFilter(i).slotIndex, i);
        expect(globalSlots[i].wet.slotIndex, i);
        expect(globalSlots[i].wet.attributeId, 0);
        expect(globalSlots[i].param(3, min: -12, max: 12).attributeId, 3);
      }

      const singleFilters = FiltersSingle(soundHash: SoundHash(42));
      final singleSlots = singleFilters.customFilters;
      expect(singleSlots.length, CustomFilterSlot.maxSlots);
      expect(singleFilters.customFilter(7).slotIndex, 7);
    },
  );

  test('amplitude modulator parameters', () {
    expect(AmplitudeModulatorEnum.values.length, 3);

    expect(AmplitudeModulatorEnum.wet.index, 0);
    expect(AmplitudeModulatorEnum.wet.toString(), 'Wet');
    expect(AmplitudeModulatorEnum.wet.min, 0);
    expect(AmplitudeModulatorEnum.wet.max, 1);
    expect(AmplitudeModulatorEnum.wet.def, 1);

    expect(AmplitudeModulatorEnum.frequency.index, 1);
    expect(AmplitudeModulatorEnum.frequency.toString(), 'Frequency');
    expect(AmplitudeModulatorEnum.frequency.min, 0.1);
    expect(AmplitudeModulatorEnum.frequency.max, 20000);
    expect(AmplitudeModulatorEnum.frequency.def, 440);

    expect(AmplitudeModulatorEnum.waveform.index, 2);
    expect(AmplitudeModulatorEnum.waveform.toString(), 'Waveform');
    expect(AmplitudeModulatorEnum.waveform.min, 0);
    expect(AmplitudeModulatorEnum.waveform.max, 3);
    expect(AmplitudeModulatorEnum.waveform.def, 0);

    const global = AmplitudeModulatorGlobal();
    expect(global.filterType, FilterType.amplitudeModulatorFilter);
    expect(global.queryWet, AmplitudeModulatorEnum.wet);
    expect(global.queryFrequency, AmplitudeModulatorEnum.frequency);
    expect(global.queryWaveform, AmplitudeModulatorEnum.waveform);
  });

  test('amplitude modulator ranges match the native filter', () {
    final source = File(
      'src/filters/amplitude_modulator_filter.cpp',
    ).readAsStringSync();
    double nativeBound(String fn, String attr) {
      final body = RegExp(
        'float AmplitudeModulator::$fn\\(.*?\\n\\}',
        dotAll: true,
      ).firstMatch(source)!.group(0)!;
      final m = RegExp('case $attr:\\s*return ([0-9.]+)f;').firstMatch(body)!;
      return double.parse(m.group(1)!);
    }

    expect(nativeBound('getParamMin', 'WET'), AmplitudeModulatorEnum.wet.min);
    expect(nativeBound('getParamMax', 'WET'), AmplitudeModulatorEnum.wet.max);
    expect(
      nativeBound('getParamMin', 'FREQUENCY'),
      AmplitudeModulatorEnum.frequency.min,
    );
    expect(
      nativeBound('getParamMax', 'FREQUENCY'),
      AmplitudeModulatorEnum.frequency.max,
    );
    expect(
      nativeBound('getParamMin', 'WAVEFORM'),
      AmplitudeModulatorEnum.waveform.min,
    );
    expect(
      nativeBound('getParamMax', 'WAVEFORM'),
      AmplitudeModulatorEnum.waveform.max,
    );
  });

  test('biquad resonant cutoff reaches the top of the audible band, as the '
      'native filter allows', () {
    // A low-pass glides open past what is heard only if its cutoff can go
    // above it: 20000 Hz. The native filter keeps the cutoff below Nyquist
    // whatever the sample rate.
    expect(BiquadResonantEnum.frequency.max, 20000);

    final source = File(
      'src/soloud/src/filter/soloud_biquadresonantfilter.cpp',
    ).readAsStringSync();
    double nativeBound(String fn, String attr) {
      final body = RegExp(
        'float BiquadResonantFilter::$fn\\(.*?\\n\\t\\}',
        dotAll: true,
      ).firstMatch(source)!.group(0)!;
      final m = RegExp('case $attr:\\s*return ([0-9.]+)f?;').firstMatch(body)!;
      return double.parse(m.group(1)!);
    }

    expect(
      nativeBound('getParamMin', 'FREQUENCY'),
      BiquadResonantEnum.frequency.min,
    );
    expect(
      nativeBound('getParamMax', 'FREQUENCY'),
      BiquadResonantEnum.frequency.max,
    );
    expect(
      nativeBound('getParamMin', 'RESONANCE'),
      BiquadResonantEnum.resonance.min,
    );
    expect(
      nativeBound('getParamMax', 'RESONANCE'),
      BiquadResonantEnum.resonance.max,
    );
  });
}
