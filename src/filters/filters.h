#ifndef FILTERS_H
#define FILTERS_H

#include "../active_sound_fwd.h"
#include "../analyzer.h"
#include "../enums.h"
#include "filters_fwd.h"

#include "../soloud/include/soloud.h"
#include "../soloud/include/soloud_filter.h"
#include "custom_filter.h"

#include <array>
#include <memory>
#include <string>
#include <vector>

struct FilterObject {
  FilterType type;
  std::unique_ptr<SoLoud::Filter> filter;
  int customFilterId;
  /// The filter is fading out to be removed (Filters::fadeOutFilter).
  bool fadingOut = false;
  /// How long its last fade out or back in took, in seconds: the fade of a
  /// voice that registers after it (Filters::fadeNewVoice).
  double fadeTime = 0;

  FilterObject(FilterType t, SoLoud::Filter *f, int cid = -1)
      : type(t), filter(f), customFilterId(cid) {}

  bool operator==(FilterType const &i) { return (i == type); }
};

/// Class to manage filters.
class Filters {
  /// Setting the filter to NULL will clear the filter.
  /// The default maximum number of global filters active is 4, but this
  /// can be changed in a global constant in soloud.h (and rebuilding SoLoud).
public:
  Filters(SoLoud::Soloud *soloud, ActiveSound *sound, BusData *busData);
  ~Filters() {}

  int isFilterActive(FilterType filter, int customFilterId = 0);

  /// Adds [filterType] at [position] in the stack, `0` first: the filters
  /// from there move up by one. `-1` adds it last. A position past the
  /// number of active filters is invalidParameter.
  ///
  /// With [fadeTime] greater than 0 the filter fades in over that many
  /// seconds on what is playing: the unfiltered sound crossfades with the
  /// filtered one sample by sample (SoLoud::Soloud::fadeFilter), without
  /// touching the filter's parameters. A voice that starts later has the
  /// filter from its first sample.
  ///
  /// A filter that is fading out (fadeOutFilter) is not added again: it
  /// stays where it is in the stack and fades back in from where its fade
  /// is, at the pace of [fadeTime] for a whole fade, or at once with 0.
  PlayerErrors addFilter(FilterType filterType, int customFilterId = -1,
                         int position = -1, double fadeTime = 0);

  /// What getFilterFadeOutState() returns.
  enum FadeOutState {
    /// The filter is not active, or it is and is not fading out.
    notFadingOut = 0,
    /// The fade started by fadeOutFilter() is still being mixed.
    fadingOut = 1,
    /// The fade is over: removing the filter now changes nothing in what is
    /// heard.
    fadedOut = 2,
  };

  /// Starts the fade out of the active [filterType] over [fadeTime]
  /// seconds: what is playing crossfades to the unfiltered sound, and the
  /// voices that start meanwhile do not have the filter. The filter stays
  /// active, where it is in the stack: the caller removes it with
  /// removeFilter() when getFilterFadeOutState() is no longer fadingOut.
  /// With 0 the filter is silenced at once. Returns filterNotFound when the
  /// filter is not active.
  PlayerErrors fadeOutFilter(FilterType filterType, int customFilterId,
                             double fadeTime);

  /// Where the fade out of [filterType] is, see FadeOutState. The fade of a
  /// voice that is not being mixed (paused, inaudible, not started yet) does
  /// not advance and is not waited for.
  FadeOutState getFilterFadeOutState(FilterType filterType,
                                     int customFilterId = 0);

  /// Moves the active [filterType] to [position] in the stack, and the
  /// filters between by one. The live instances move as they are, so the
  /// parameter values, fades and oscillations are kept. Returns
  /// filterNotFound when it is not active and invalidParameter when
  /// [position] is not the index of an active filter.
  PlayerErrors moveFilter(FilterType filterType, int customFilterId,
                          int position);

  bool removeFilter(FilterType filterType, int customFilterId = 0);

  /// Remove every filter, as removeFilter() does for one.
  void removeAllFilters();

  SoLoud::CustomFilter *getCustomFilter(int customFilterId);

  SoLoud::CustomFilter *getOrCreateCustomFilter(int customFilterId);

  std::vector<std::string> getFilterParamNames(FilterType filterType);

  /// If [handle]==0 the operation is done to global filters.
  ///
  /// The parameter operations below return filterNotFound if the filter is
  /// not active, invalidParameter if [attributeId] is not one of its
  /// parameters, and soundHandleNotFound for a bus that has no voice. On a
  /// bus they act on the bus's voice, whatever [handle] is.
  PlayerErrors setFilterParams(SoLoud::handle handle, FilterType filterType,
                               int attributeId, float value,
                               int customFilterId = 0);

  /// If [handle]==0 the operation is done to global filters.
  /// Stores the parameter in [value] and returns noError, or returns an error
  /// and leaves [value] alone. Every float is a possible parameter value, so
  /// none can stand for a missing filter.
  PlayerErrors getFilterParams(SoLoud::handle handle, FilterType filterType,
                               int attributeId, float *value,
                               int customFilterId = 0);

  /// If [handle]==0 the operation is done to global filters.
  ///
  /// A [to] outside the range of the parameter is brought to its nearest
  /// limit, except for a custom filter.
  PlayerErrors fadeFilterParameter(SoLoud::handle handle,
                                   FilterType filterType, int attributeId,
                                   float to, float time,
                                   int customFilterId = 0);

  /// If [handle]==0 the operation is done to global filters.
  ///
  /// [from] and [to] are brought within the range of the parameter as in
  /// fadeFilterParameter().
  PlayerErrors oscillateFilterParameter(SoLoud::handle handle,
                                        FilterType filterType,
                                        int attributeId, float from, float to,
                                        float time, int customFilterId = 0);

  /// A sound's filters fade out and back in on the voices in its handle
  /// list. A voice created before such a fade and registered after it, not
  /// in the list then, is faded here as the others were, as it registers:
  /// a filter added back while it registered would leave it dry. Called with
  /// sounds_mutex held, as those fades are.
  void fadeNewVoice(SoLoud::handle handle);

private:
  /// The index of the active filter [filterType] whose parameter
  /// [attributeId] an operation addresses, or an error (see setFilterParams).
  /// On a bus, [handle] becomes the bus's voice.
  PlayerErrors findParam(SoLoud::handle &handle, FilterType filterType,
                         int attributeId, int customFilterId, int &index);

  /// [value] brought within the range of the parameter [attributeId] of the
  /// filter at [index]. As it is for a custom filter.
  float inParamRange(int index, int attributeId, float value) const;

  /// Fades the live instances of the filter at [index] in ([on]) or out.
  void fadeInstances(int index, bool on, double fadeTime);

  /// Whether no live instance of the filter at [index] is still fading.
  bool fadeDone(int index);

  /// Marks the filter at [index] as fading out, or no longer.
  void setFadingOut(int index, bool value);

  /// main SoLoud engine, the one used by player.cpp
  SoLoud::Soloud *mSoloud;

  /// The sound to manage filters for. If this and mBus are null the filters
  /// are managed globally.
  const ActiveSound *mSound;

  /// The bus to manage filters for. If this and mSound are null the filters
  /// are managed globally.
  BusData *mBusData;

  std::vector<std::unique_ptr<FilterObject>> filters;

  /// Pre-configured CustomFilter instances indexed by slot (`0..7`) so
  /// parameter definitions and callbacks can be configured before `activate()`
  /// and preserved across `deactivate()` / `activate()` cycles.
  std::array<std::unique_ptr<SoLoud::CustomFilter>, FILTERS_PER_STREAM>
      mPendingCustomFilters;
};

/// Storage for mixing bus instances, keyed by auto-incrementing ID.
struct BusData {
  unsigned int id;
  SoLoud::Bus bus;
  // From SoLoud docs:
  // "Only one instance of a mixing bus can play at the same time,
  // however; trying to play the same bus several times stops the earlier
  // instance."
  // This implies that only one handle is needed for each bus and it is stored
  // here.
  // Set when bus is played on engine, 0 until then. The bus's live filters
  // belong to that voice, and handle 0 would address the global filters
  // instead, so they cannot be reached while it is 0.
  SoLoud::handle handle = 0;
  Filters filters;
  // The bus's visualization, or null while it is disabled. Owned here rather
  // than by the BusInstance, which the engine deletes whenever it stops the
  // bus voice, and attached to [bus] as its audio tap.
  std::unique_ptr<Analyzer> analyzer;
  // The bus's own FFT smoothing, kept here so it outlives [analyzer], which
  // only exists while the visualization is enabled. Without one the bus
  // follows the smoothing every visualization shares.
  bool hasFftSmoothing = false;
  float fftDecay = 0.0f;
  float fftAttack = 0.0f;

  explicit BusData(unsigned int busId, SoLoud::Soloud *soloud)
      : id(busId), filters(soloud, nullptr, this) {}

  // Detach and destroy [analyzer]. Once the tap is detached the audio thread
  // no longer calls it.
  void releaseAnalyzer() {
    bus.setAudioTap(nullptr);
    analyzer.reset();
  }

  // Members are destroyed in reverse declaration order, so [filters] (which
  // owns the Filter objects) would be freed before ~Bus stops the bus voice.
  // Meanwhile the audio thread keeps running the bus voice's filter
  // instances, which dereference their freed parent filter (mParent).
  // Stop the bus first so its voice and filter instances are gone before
  // the filters are deleted. Likewise detach the analyzer before it is
  // destroyed, so the audio thread never calls it once it is gone.
  ~BusData() {
    releaseAnalyzer();
    bus.stop();
  }
};

#endif // PLAYER_H
