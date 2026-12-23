#include "filters.h"
#include "../soloud_common.h"
#include "../active_sound.h" // Add this include for complete type definition

#include <algorithm>
#include <cstddef>
#include <stdarg.h>

#include "../soloud/include/soloud_biquadresonantfilter.h"
// #include "soloud_duckfilter.h"
#include "../soloud/include/soloud_echofilter.h"
#include "../soloud/include/soloud_eqfilter.h"
#include "../soloud/include/soloud_flangerfilter.h"
#include "../soloud/include/soloud_lofifilter.h"
// #include "soloud_dcremovalfilter.h"
#include "../soloud/include/soloud_bassboostfilter.h"
#include "../soloud/include/soloud_freeverbfilter.h"
#include "../soloud/include/soloud_robotizefilter.h"
#include "../soloud/include/soloud_waveshaperfilter.h"
#include "pitch_shift_filter.h"
#include "compressor.h"
#include "limiter.h"
#include "parametric_eq_filter.h"
#include "amplitude_modulator_filter.h"
#include "custom_filter.h"

Filters::Filters(SoLoud::Soloud *soloud, ActiveSound *sound, BusData *busData)
    : mSoloud(soloud), mSound(sound), mBusData(busData) {}

int Filters::isFilterActive(FilterType filter, int customFilterId) {
  for (int i = 0; i < (int)filters.size(); i++) {
    if (filters[i]->type == filter) {
      if (filter != CustomFilter ||
          filters[i]->customFilterId == customFilterId) {
        return i;
      }
    }
  }
  return -1;
}

SoLoud::CustomFilter *Filters::getCustomFilter(int customFilterId) {
  int idx = isFilterActive(CustomFilter, customFilterId);
  if (idx < 0) {
    if (customFilterId >= 0 && customFilterId < FILTERS_PER_STREAM) {
      return mPendingCustomFilters[customFilterId].get();
    }
    return nullptr;
  }
  return static_cast<SoLoud::CustomFilter *>(filters[idx]->filter.get());
}

SoLoud::CustomFilter *Filters::getOrCreateCustomFilter(int customFilterId) {
  if (customFilterId < 0 || customFilterId >= FILTERS_PER_STREAM) {
    return nullptr;
  }
  int idx = isFilterActive(CustomFilter, customFilterId);
  if (idx >= 0) {
    return static_cast<SoLoud::CustomFilter *>(filters[idx]->filter.get());
  }
  if (!mPendingCustomFilters[customFilterId]) {
    mPendingCustomFilters[customFilterId] =
        std::make_unique<SoLoud::CustomFilter>();
  }
  return mPendingCustomFilters[customFilterId].get();
}

std::vector<std::string> Filters::getFilterParamNames(FilterType filterType) {
  std::vector<std::string> ret;
  switch (filterType) {
  case BiquadResonantFilter: {
    SoLoud::BiquadResonantFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case EchoFilter: {
    SoLoud::EchoFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case LofiFilter: {
    SoLoud::LofiFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case FlangerFilter: {
    SoLoud::FlangerFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case BassboostFilter: {
    SoLoud::BassboostFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case WaveShaperFilter: {
    SoLoud::WaveShaperFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case RobotizeFilter: {
    SoLoud::RobotizeFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case FreeverbFilter: {
    SoLoud::FreeverbFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case PitchShiftFilter: {
    PitchShift f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case LimiterFilter: {
    Limiter f(mSoloud->mSamplerate);
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case CompressorFilter: {
    Compressor f(mSoloud->mSamplerate);
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case ParametricEQFilter: {
    ParametricEq f(mSoloud);
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case AmplitudeModulatorFilter: {
    AmplitudeModulator f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  case CustomFilter: {
    SoLoud::CustomFilter f;
    int nParams = f.getParamCount();
    for (int i = 0; i < nParams; i++) {
      ret.push_back(f.getParamName(i));
    }
  } break;
  }

  return ret;
}

void Filters::fadeInstances(int index, bool on, double fadeTime) {
  if (mSound == nullptr && mBusData == nullptr) {
    mSoloud->fadeFilter(0, index, on, fadeTime);
  } else if (mSound != nullptr) {
    // By handle: a fade takes the audio mutex, and releasing it can dispatch
    // a voice's end on this thread, whose removeHandle() erases from the
    // list (the caller holds sounds_mutex, which is recursive).
    std::vector<SoLoud::handle> handles;
    handles.reserve(mSound->handle.size());
    for (const auto &h : mSound->handle)
      handles.push_back(h.handle);
    for (const SoLoud::handle handle : handles) {
      // Handle 0 addresses the global filters.
      if (handle != 0)
        mSoloud->fadeFilter(handle, index, on, fadeTime);
    }
  } else if (mBusData->handle != 0) {
    mSoloud->fadeFilter(mBusData->handle, index, on, fadeTime);
  }
}

bool Filters::fadeDone(int index) {
  if (mSound == nullptr && mBusData == nullptr)
    return mSoloud->isFilterFadeDone(0, index);
  if (mSound != nullptr) {
    // By handle, as in fadeInstances().
    std::vector<SoLoud::handle> handles;
    handles.reserve(mSound->handle.size());
    for (const auto &h : mSound->handle)
      handles.push_back(h.handle);
    for (const SoLoud::handle handle : handles) {
      if (handle != 0 && !mSoloud->isFilterFadeDone(handle, index))
        return false;
    }
    return true;
  }
  return mBusData->handle == 0 ||
         mSoloud->isFilterFadeDone(mBusData->handle, index);
}

void Filters::setFadingOut(int index, bool value) {
  FilterObject &object = *filters[index];
  // A voice that starts reads the flag under the audio mutex.
  mSoloud->lockAudioMutex_internal();
  object.filter->mFadedOut = value;
  mSoloud->unlockAudioMutex_internal();
  object.fadingOut = value;
}

PlayerErrors Filters::fadeOutFilter(FilterType filterType, int customFilterId,
                                    double fadeTime) {
  const int index = isFilterActive(filterType, customFilterId);
  if (index < 0)
    return filterNotFound;
  // First the flag, so a voice that starts from here on does not have the
  // filter, then the voices that play.
  filters[index]->fadeTime = fadeTime;
  setFadingOut(index, true);
  fadeInstances(index, false, fadeTime);
  return noError;
}

void Filters::fadeNewVoice(SoLoud::handle handle) {
  if (mSound == nullptr || handle == 0)
    return;
  mSoloud->lockAudioMutex_internal();
  const int voice = mSoloud->getVoiceFromHandle_internal(handle);
  if (voice >= 0 && mSoloud->mVoice[voice] != nullptr) {
    for (size_t i = 0; i < filters.size() && i < FILTERS_PER_STREAM; ++i) {
      SoLoud::FilterInstance *instance = mSoloud->mVoice[voice]->mFilter[i];
      const bool on = !filters[i]->fadingOut;
      if (instance != nullptr && (instance->mFadeTarget > 0) != on) {
        instance->fade(on, filters[i]->fadeTime);
        mSoloud->voiceStateChanged_internal(voice);
      }
    }
  }
  mSoloud->unlockAudioMutex_internal();
}

Filters::FadeOutState Filters::getFilterFadeOutState(FilterType filterType,
                                                     int customFilterId) {
  const int index = isFilterActive(filterType, customFilterId);
  if (index < 0 || !filters[index]->fadingOut)
    return notFadingOut;
  return fadeDone(index) ? fadedOut : fadingOut;
}

PlayerErrors Filters::addFilter(FilterType filterType, int customFilterId,
                                int position, double fadeTime) {
  // A filter that is fading out to be removed stays, and fades back in.
  if (filterType != CustomFilter || customFilterId >= 0) {
    const int active = isFilterActive(filterType, customFilterId);
    if (active >= 0 && filters[active]->fadingOut) {
      filters[active]->fadeTime = fadeTime;
      setFadingOut(active, false);
      fadeInstances(active, true, fadeTime);
      return noError;
    }
  }

  int filtersSize = (int)(filters.size());

  if (filtersSize >= FILTERS_PER_STREAM)
    return maxNumberOfFiltersReached;
  if (position < -1 || position > filtersSize)
    return invalidParameter;
  if (position == -1)
    position = filtersSize;

  int assignedCustomId = -1;
  if (filterType == CustomFilter) {
    if (customFilterId >= 0) {
      if (customFilterId >= FILTERS_PER_STREAM)
        return invalidParameter;
      if (isFilterActive(CustomFilter, customFilterId) >= 0)
        return filterAlreadyAdded;
      assignedCustomId = customFilterId;
    } else {
      for (int id = 0; id < FILTERS_PER_STREAM; ++id) {
        if (isFilterActive(CustomFilter, id) < 0) {
          assignedCustomId = id;
          break;
        }
      }
      if (assignedCustomId < 0)
        return maxNumberOfFiltersReached;
    }
  } else {
    // Check if the new filter is already here.
    // Only one kind of built-in filter allowed.
    if (isFilterActive(filterType) >= 0)
      return filterAlreadyAdded;
  }

  // Allocate the owner and its slot before the engine can see the filter.
  // A failed allocation after attachment would leave a leaked or freed
  // filter in the source, bus or global chain.
  filters.reserve(filtersSize + 1);
  auto nfo = std::make_unique<FilterObject>(filterType, nullptr, assignedCustomId);
  SoLoud::Filter *newFilter = nullptr;
  bool pending = false;
  switch (filterType) {
  case BiquadResonantFilter:
    newFilter = new SoLoud::BiquadResonantFilter();
    break;
  case EchoFilter:
    newFilter = new SoLoud::EchoFilter();
    break;
  case LofiFilter:
    newFilter = new SoLoud::LofiFilter();
    break;
  case FlangerFilter:
    newFilter = new SoLoud::FlangerFilter();
    break;
  case BassboostFilter:
    newFilter = new SoLoud::BassboostFilter();
    break;
  case WaveShaperFilter:
    newFilter = new SoLoud::WaveShaperFilter();
    break;
  case RobotizeFilter:
    newFilter = new SoLoud::RobotizeFilter();
    break;
  case FreeverbFilter:
    newFilter = new SoLoud::FreeverbFilter();
    break;
  case PitchShiftFilter:
    newFilter = new PitchShift();
    break;
  case LimiterFilter:
    newFilter = new Limiter(mSoloud->mSamplerate);
    break;
  case CompressorFilter:
    newFilter = new Compressor(mSoloud->mSamplerate);
    break;
  case ParametricEQFilter:
    newFilter = new ParametricEq(mSoloud);
    break;
  case AmplitudeModulatorFilter:
    newFilter = new AmplitudeModulator();
    break;
  case CustomFilter:
    if (assignedCustomId >= 0 && assignedCustomId < FILTERS_PER_STREAM &&
        mPendingCustomFilters[assignedCustomId]) {
      pending = true;
      newFilter = mPendingCustomFilters[assignedCustomId].get();
    } else {
      newFilter = new SoLoud::CustomFilter();
    }
    break;
  default:
    return filterNotFound;
  }

  // If instancing fails, destroy the new filter or leave an already
  // configured custom filter in its pending slot for a retry.
  if (!pending) nfo->filter.reset(newFilter);
  if (position == filtersSize) {
    if (mSound == nullptr && mBusData == nullptr) {
      mSoloud->setGlobalFilter(filtersSize, newFilter, fadeTime);
    } else if (mSound != nullptr) {
      // Voices snapshot the source filters only when they start playing.
      // Attach a live instance of the new filter to the voices already
      // playing this sound so the filter takes effect immediately (e.g.
      // when re-adding a filter that was just removed). In the same hold of
      // the audio mutex as the source's pointer: a play reads the pointers
      // under it when its voice starts, before the voice is in the sound's
      // handle list.
      mSoloud->addSourceFilter(*mSound->sound, filtersSize, newFilter,
                               fadeTime);
    } else {
      mBusData->bus.setFilter(filtersSize, newFilter, fadeTime);
    }
  } else {
    // In front of other filters: the whole shift is done under one hold of
    // the audio mutex, so no mix runs a chain with a filter missing.
    if (mSound == nullptr && mBusData == nullptr) {
      mSoloud->insertGlobalFilter(position, newFilter, fadeTime);
    } else if (mSound != nullptr) {
      // The source's pointers and its voices' instances, as above.
      mSoloud->insertSourceFilter(*mSound->sound, position, newFilter,
                                  fadeTime);
    } else {
      mBusData->bus.insertFilter(position, newFilter, fadeTime);
    }
  }

  if (pending) nfo->filter = std::move(mPendingCustomFilters[assignedCustomId]);
  filters.insert(filters.begin() + position, std::move(nfo));

  return noError;
}

PlayerErrors Filters::moveFilter(FilterType filterType, int customFilterId,
                                 int position) {
  const int from = isFilterActive(filterType, customFilterId);
  if (from < 0)
    return filterNotFound;
  const int filtersSize = (int)(filters.size());
  if (position < 0 || position >= filtersSize)
    return invalidParameter;
  if (position == from)
    return noError;

  if (mSound == nullptr && mBusData == nullptr) {
    mSoloud->reorderGlobalFilter(from, position);
  } else if (mSound != nullptr) {
    // The source's pointers and its voices' instances, in one hold of the
    // audio mutex (see addFilter()).
    mSoloud->reorderSourceFilter(*mSound->sound, from, position);
  } else {
    mBusData->bus.reorderFilter(from, position);
  }

  // The list in the new order.
  if (from < position) {
    std::rotate(filters.begin() + from, filters.begin() + from + 1,
                filters.begin() + position + 1);
  } else {
    std::rotate(filters.begin() + position, filters.begin() + from,
                filters.begin() + from + 1);
  }

  return noError;
}

/// TODO remove all filters FilterType.none
bool Filters::removeFilter(FilterType filterType, int customFilterId) {
  int index = isFilterActive(filterType, customFilterId);
  if (index < 0)
    return false;

  if (mSound == nullptr && mBusData == nullptr) {
    mSoloud->setGlobalFilter(index, 0);
  } else if (mSound != nullptr) {
    // Voices playing this sound created their own live instances of this
    // filter, and those instances keep a reference to the filter object
    // itself (mParent). Deleting the filter while a voice still holds its
    // instance is a use-after-free: the audio thread keeps dereferencing
    // the freed filter (e.g. ParametricEqInstance reads the FFT window
    // sizes from it and can end up writing out of bounds, corrupting the
    // heap). Detach (delete + shift down) the live instances from every
    // voice of this sound first, and shift the source's pointers with
    // them, in one hold of the audio mutex: a play reads the pointers
    // under it when its voice starts, before the voice is in the sound's
    // handle list (see addFilter()).
    mSoloud->removeSourceFilter(*mSound->sound, index);
  } else {
    mBusData->bus.setFilter(index, 0);
  }

  if (filterType == CustomFilter && customFilterId >= 0 &&
      customFilterId < FILTERS_PER_STREAM) {
    // Keep the slot's parameter definitions for a later re-activation, but
    // not its callback: the app may free the callback's userData once the
    // slot is deactivated, and re-activating would otherwise run the old
    // callback on that freed pointer until setNativeCallback() is called
    // again. No live instance refers to the filter any more (they were
    // detached above), so it can be changed without the audio mutex.
    auto *parked = static_cast<SoLoud::CustomFilter *>(
        filters[index].get()->filter.release());
    parked->setCallback(nullptr, nullptr,
                        static_cast<unsigned int>(parked->getParamCount()));
    parked->setWebJsCallbackName(nullptr);
    // Nor the mark of a fade out that this removal ends.
    parked->mFadedOut = false;
    mPendingCustomFilters[customFilterId].reset(parked);
  } else {
    filters[index].get()->filter.reset();
  }

  /// shift filters down by 1 from [index]
  for (int i = index; i < (int)filters.size() - 1; i++) {
    if (mSound == nullptr && mBusData == nullptr) {
      // Move the live instance along with the filter instead of clearing
      // and recreating it, so its current parameter values are preserved.
      mSoloud->moveGlobalFilter(i + 1, i);
    } else if (mSound != nullptr) {
      // Shifted, with the live instances of its voices, by
      // removeSourceFilter() above.
    } else {
      // Move the live instance along with the filter (see above).
      mBusData->bus.moveFilter(i + 1, i);
    }
  }
  /// remove the filter from the list
  filters.erase(filters.begin() + index);

  return true;
}

void Filters::removeAllFilters() {
  // From the last one, so no filter has to be shifted down.
  while (!filters.empty()) {
    const FilterObject &last = *filters.back();
    if (!removeFilter(last.type, last.customFilterId))
      break;
  }
}

PlayerErrors Filters::findParam(SoLoud::handle &handle, FilterType filterType,
                               int attributeId, int customFilterId,
                               int &index) {
  index = isFilterActive(filterType, customFilterId);
  if (index < 0)
    return filterNotFound;
  // A bus's filters live on the bus's voice, whatever handle comes with the
  // bus.
  if (mBusData != nullptr)
    handle = mBusData->handle;
  // For a bus, handle 0 would address the global filters instead: a bus that
  // has not been played has no voice to reach.
  if (mBusData != nullptr && handle == 0)
    return soundHandleNotFound;
  // SoLoud ignores an out-of-range attribute silently (and reads 0 for it).
  if (attributeId < 0 || attributeId >= filters[index]->filter->getParamCount())
    return invalidParameter;
  return noError;
}

PlayerErrors Filters::setFilterParams(SoLoud::handle handle,
                                      FilterType filterType, int attributeId,
                                      float value, int customFilterId) {
  int index = -1;
  const PlayerErrors e =
      findParam(handle, filterType, attributeId, customFilterId, index);
  if (e != noError)
    return e;
  mSoloud->setFilterParameter(handle, index, attributeId, value);
  return noError;
}

PlayerErrors Filters::getFilterParams(SoLoud::handle handle,
                                      FilterType filterType, int attributeId,
                                      float *value, int customFilterId) {
  if (value == nullptr)
    return nullPointer;
  int index = -1;
  const PlayerErrors e =
      findParam(handle, filterType, attributeId, customFilterId, index);
  if (e != noError)
    return e;
  *value = mSoloud->getFilterParameter(handle, index, attributeId);
  return noError;
}

// A fade or an oscillation writes the parameter while the filter runs, where
// nothing checks it, and past the range some filters blow up (a biquad with a
// resonance of 0) or read out of bounds (a pitch shift far below it). Both move
// between their ends, so ends within the range keep the parameter in it. What
// the parameters of a custom filter mean is up to its callback: they go as
// they are.
float Filters::inParamRange(int index, int attributeId, float value) const {
  if (filters[index]->type == CustomFilter)
    return value;
  SoLoud::Filter &filter = *filters[index]->filter;
  return std::clamp(value, filter.getParamMin(attributeId),
                    filter.getParamMax(attributeId));
}

PlayerErrors Filters::fadeFilterParameter(SoLoud::handle handle,
                                          FilterType filterType,
                                          int attributeId, float to,
                                          float time, int customFilterId) {
  int index = -1;
  const PlayerErrors e =
      findParam(handle, filterType, attributeId, customFilterId, index);
  if (e != noError)
    return e;
  mSoloud->fadeFilterParameter(handle, index, attributeId,
                               inParamRange(index, attributeId, to), time);
  return noError;
}

PlayerErrors Filters::oscillateFilterParameter(SoLoud::handle handle,
                                               FilterType filterType,
                                               int attributeId, float from,
                                               float to, float time,
                                               int customFilterId) {
  int index = -1;
  const PlayerErrors e =
      findParam(handle, filterType, attributeId, customFilterId, index);
  if (e != noError)
    return e;
  mSoloud->oscillateFilterParameter(
      handle, index, attributeId, inParamRange(index, attributeId, from),
      inParamRange(index, attributeId, to), time);
  return noError;
}
