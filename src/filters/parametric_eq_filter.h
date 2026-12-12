#ifndef PARAMETRIC_EQ_FILTER_H
#define PARAMETRIC_EQ_FILTER_H

#include "../pffft/pffft.h"
#include "../soloud/include/soloud.h"
#include <string>
#include <vector>

class ParametricEq;

class ParametricEqInstance : public SoLoud::FilterInstance {
  ParametricEq *mParent;
  float *mInputBuffer[MAX_CHANNELS];
  float *mMixBuffer[MAX_CHANNELS];
  float *mTemp;
  float *mFFTBuffer; // Aligned buffer for PFFFT
  float *mFFTWork;   // Work buffer for PFFFT
  PFFFT_Setup *mFFTSetup;
  unsigned int mInputOffset[MAX_CHANNELS];
  unsigned int mMixOffset[MAX_CHANNELS];
  unsigned int mReadOffset[MAX_CHANNELS];

  int mBands;
  // This instance's STFT window. Not read from the shared parent: changing
  // the window size rebuilds only this instance's buffers.
  int mWinSize = 0;
  int mWinHalf = 0;
  int mWinTwice = 0;
  float mFFTScale = 0.0f;
  bool mUseRealFFT = true;
  std::vector<float> mHannWindow;
  std::vector<float> mLogBinIndex;
  std::vector<float> mBinGainTable;
  float mCachedSampleRate = 0.0f;
  bool mGainTableDirty = true;
  bool mHasActiveBands = false;

  // Helper functions for FFT processing
  void comp2MagPhase(float *aFFTBuffer, unsigned int aSamples);
  void magPhase2Comp(float *aFFTBuffer, unsigned int aSamples);

  // Initialize band parameters (gains, frequencies, Q factors)
  void initBandParameters();

  // Set this instance's window size and the values derived from it.
  void setWindowSize(int aWindowSize);

  // Initialize FFT setup and allocate buffers
  void initFFTBuffers();

  // Recompute cached per-bin gain table when parameters or sample rate change
  void updateBinGainTable(unsigned int aSamples, float aSamplerate);

public:
  ParametricEqInstance(ParametricEq *aParent);
  virtual ~ParametricEqInstance();
  virtual void filterChannel(float *aBuffer, unsigned int aSamples,
                             float aSamplerate, SoLoud::time aTime,
                             unsigned int aChannel, unsigned int aChannels);
  virtual void fftFilterChannel(float *aFFTBuffer, unsigned int aSamples,
                                float aSamplerate, SoLoud::time aTime,
                                unsigned int aChannel, unsigned int aChannels);
  virtual void setFilterParameter(unsigned int aAttributeId, float aValue);
  /// The audio leaves the filter up to a window (stftWindowSize) late.
  virtual void dropDelayedAudio();
  virtual unsigned int heldFrames() const;
};

class ParametricEq : public SoLoud::Filter {
public:
  static constexpr unsigned int MAX_BANDS = 64;
  static constexpr unsigned int BAND_GAIN_OFFSET = 3;
  static constexpr unsigned int BAND_FREQ_OFFSET = 3 + MAX_BANDS;   // 67
  static constexpr unsigned int BAND_Q_OFFSET = 3 + MAX_BANDS * 2;  // 131
  static constexpr unsigned int NUM_PARAMS = 3 + MAX_BANDS * 3;     // 195

  unsigned int mBands;      // number of active EQ bands (user configurable)
  float mWet;
  std::vector<float> mGain; // per-band gain (size MAX_BANDS)
  std::vector<float> mFreq; // per-band center frequency (size MAX_BANDS)
  std::vector<float> mQ;    // per-band Q factor (size MAX_BANDS)
  int mSTFT_WINDOW_SIZE;    // FFT window size (power of 2, 32-4096)
  int mSTFT_WINDOW_HALF;
  int mSTFT_WINDOW_TWICE;
  float mFFT_SCALE;

  ParametricEq(SoLoud::Soloud *aSoloud, int bands = 3);
  virtual int getParamCount();
  virtual const char *getParamName(unsigned int aParamIndex);
  virtual unsigned int getParamType(unsigned int aParamIndex);
  virtual float getParamMax(unsigned int aParamIndex);
  virtual float getParamMin(unsigned int aParamIndex);
  SoLoud::result setParam(unsigned int aParamIndex, float aValue);
  void setFreqs(unsigned int nBands);
  virtual SoLoud::FilterInstance *createInstance();

  /// main SoLoud engine, the one used by player.cpp
  SoLoud::Soloud *mSoloud;

  int mChannels;
};

#endif