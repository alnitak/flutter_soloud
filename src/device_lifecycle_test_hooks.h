#pragma once

// Named barriers for forcing the device-lifecycle interleavings that matter.
//
// The races these cover are between a direct device operation (an explicit
// start/stop, a device change, a teardown) and lifecycle intent posted
// concurrently by ordinary playback. Every one of them turns on a window of a
// few instructions between observing state and acting on it, so a timing-based
// test can only make the collision likely. A barrier makes it certain.
//
// The whole facility compiles to nothing unless SOLOUD_LIFECYCLE_TEST_HOOKS is
// defined, which no shipping build does. `SOLOUD_TEST_BARRIER()` expands to a
// void expression, so the production call sites cost nothing and cannot drift
// out of sync with the tests.

#if defined(SOLOUD_LIFECYCLE_TEST_HOOKS)

namespace soloud_test
{
  /// Exercise the AudioWorklet getter on a native test thread under TSan.
  inline thread_local bool useWebGlobalVolumeGetter = false;

  /// Points a test can park production code at. Each names the instant
  /// *after* a decision has been made but *before* it has been acted on --
  /// that is the window every one of these races lives in.
  enum class DeviceBarrier
  {
    /// Inside the native changeDevice() export, after the global `player` has
    /// been read but before Player::changeDevice() runs. Parks a change worker
    /// against a concurrent teardown.
    changeDeviceEntered = 0,
    /// Inside the native startAudioDevice() and stopAudioDevice() exports,
    /// after the Player has been pinned and before the Player call runs:
    /// parks a device operation where it used to hold init_deinit_mutex.
    startAudioDeviceEntered,
    stopAudioDeviceEntered,
    /// In Player::changeDevice(), after `shouldStartReplacement` has been
    /// decided from the active-voice count and device state.
    changeDeviceStartDecided,
    /// In Player::stopAudioDevice(), after the conditional form has observed
    /// the active-voice count as zero.
    stopAudioDeviceVoiceCountObserved,
    /// In Player::startAudioDevice(), after the stale-interruption latch has
    /// been cleared and superseded work cancelled.
    startAudioDeviceLatchCleared,
    /// In Player::performAudioDeviceStart(), before the backend start runs.
    performAudioDeviceStartEntered,
    /// In MixerOutput::onAudioData(), after the callback has been admitted to
    /// the active capture session but before it touches any capture state.
    mixerCaptureCallbackAdmitted,
    /// In the miniaudio notification callback, after it has been admitted and
    /// has pinned the current engine, but before it dereferences the Soloud or
    /// the interruption callback's Player* context.
    deviceNotificationAdmitted,
    /// At the top of Player::dispose(), before it stops accepting lifecycle
    /// requests. Parking here gives the scheduler an opportunity to act on
    /// anything teardown queued behind it, which is what makes "teardown
    /// performed no device start" a deterministic assertion instead of a race.
    playerDisposeEntered,
    /// In the deferred idle-timeout worker, after it has applied a published
    /// policy but before it decides whether to go idle. This is the window a
    /// naive "clear the queued flag after applying" scheme loses a write in.
    idleTimeoutWorkerApplied,
    /// At the top of Player::decodeFile(). A load parked here is mid-decode,
    /// so anything it still held would block the calls a test makes meanwhile.
    soundDecodeEntered,
    /// After a retirement has retired the Dart callback registration and
    /// released the gate, before it stops the mixer capture and the
    /// visualizations. A newer registration can be claimed in this window.
    retiredCaptureStopEntered,
    /// In PullBufferStream::addAudioData(), after the delivered bytes have
    /// been queued and before the delivering thread decodes them. While a
    /// feeder is parked here the mixer can decode them itself.
    pullDataQueued,
    /// In PullBufferStream::applyPendingSeek(), right after decoded data at
    /// the target has completed a pending seek. The mixer reaches it with the
    /// audio mutex held when it decodes that data itself.
    pullSeekCompleted,
    /// At the top of PullBufferStream::checkBuffering(), which reads and sets
    /// the voice's pause state.
    pullBufferingCheckEntered,
    /// In PullBufferStreamInstance::seek(), for a target outside the buffered
    /// range at a known encoded offset, and in rewind(): right before the
    /// buffered audio and the queued bytes are discarded. SoLoud applies seeks
    /// (and rewinds a looping voice) with its audio mutex held.
    pullSeekDiscarding,
    /// In PullBufferStream::decodePendingDataLocked(), after the queued bytes
    /// have been converted (raw PCM) or decoded (AUTO) and before they are
    /// written to the buffer and dropped from the queue: a delivery, or the
    /// mixer (tryDecodePendingData()), is decoding.
    pullDecoding,
    /// In Player::addPullBufferDataStream(), right after the stream has been
    /// looked up by hash and before data is added to it. A disposal started
    /// while a feeder is parked here must not destroy the stream under it.
    pullDataSoundLookedUp,
    /// In PullBufferStreamInstance::getAudio(), after the mixer has taken
    /// samples from the circular buffer and before it counts them as read. A
    /// reset must not land between the two.
    pullSamplesRead,
    /// In PullBufferStreamInstance::getAudio(), after the mixer has found no
    /// decoded audio and before it pauses the voice to wait for data
    /// (pauseForBuffering()), with the audio mutex held. A delivery's
    /// buffering check made meanwhile must see that pause.
    pullBufferFoundEmpty,
    /// In a BufferStream's background decode thread, after it has added a
    /// decoded chunk to the buffer and before its buffering check, which reads
    /// and updates the sound's handle list.
    bufferStreamBackgroundDecoded,
    /// In BufferStream::checkBufferingHoldingSoundsLock(), for a voice the
    /// check has taken the buffering pause of: right before it reads the
    /// voice's position, and right after. A mix block under way moves the
    /// voice on; the check must read where the block leaves it.
    bufferCheckReadingPosition,
    bufferCheckPositionRead,
    /// In Player::handleAudioInterruption(), right after mInterruptionMutex
    /// has been taken. An OS interruption's notification, or
    /// debugTriggerAudioInterruption(), parked here holds that lock.
    audioInterruptionLocked,
    /// In Player::handleAudioInterruption(), when an interruption has ended
    /// with a finite idle timeout: before the handler counts the active
    /// voices (which waits for the audio mutex), and right after it has
    /// counted some.
    audioInterruptionCounting,
    audioInterruptionCounted,
    /// In bindings.cpp, right after an export has taken an operation pin on
    /// the Player (PlayerPin) and before it uses the Player. A teardown
    /// started while a call is parked here must wait for it.
    playerOperationPinned,
    /// In Player::useSoundByHash() and useSoundByHandle(), right after a
    /// sound has been looked up and pinned and sounds_mutex released: a
    /// play or a filter call parked here goes on to use the sound. A
    /// disposal started meanwhile must wait for it.
    soundUseLookedUp,
    /// At the top of each pass of the render-ahead ring's worker
    /// (renderWorkerLoop() in soloud.cpp), before it tops the ring up. A
    /// worker parked here holds no lock and mixes nothing, so every quantum
    /// mixed meanwhile is the device callback's own.
    renderWorkerPass,
    /// In Soloud::insertVoice_internal(), with the audio mutex held: a play
    /// starting its voice has read one of the sound's filter pointers and
    /// is about to create the voice's instance of that filter. The sound's
    /// filters must not change meanwhile.
    voiceFilterInstancing,
    /// A voice has left the engine but the callback has yet to remove
    /// its handle from the Player.
    voiceEndedBeforeRemoval,
    /// The engine has started the voice but Player has not registered it.
    voiceBeforeRegistration,
    /// A voice group operation has found its group, under the audio mutex,
    /// and is about to use it. A destroy made meanwhile must wait for it.
    voiceGroupFound,
    /// A push stream delivery is about to decode its encoded bytes.
    bufferStreamDecoding,
    /// A BufferStream delivery has checked its voices' buffering with the
    /// data it added and is about to count that data in the stream's
    /// length. A play() made meanwhile must not read the length without it.
    bufferStreamChecked,
    /// In BufferStream::checkBufferingHoldingSoundsLock(), right after it
    /// has read the stream's length: a play() checking its new voice has
    /// read there what the deliveries have counted.
    bufferCheckLengthRead,
    /// In BufferStream::takeBufferingPause(), with the audio mutex still
    /// held: a voice that ends meanwhile has its end dispatched on this
    /// thread as the mutex is released, and that removeHandle() takes the
    /// voice out of the sound's list.
    bufferingPauseTaken,
    /// In Soloud::setVoicePreservePitch_internal(), with the audio mutex
    /// released: the snapshots of MusicStretches the spares lack have been
    /// counted, and made, and the call is about to count them again and give
    /// the voice its MusicStretch. A call for another voice of the format
    /// made meanwhile changes what they lack.
    musicSparesMade,
    /// In Soloud::lockAudioMutexForBirth_internal(), with the audio mutex
    /// released: a play asked for a voice born with its pitch kept, with the
    /// music algorithm, has counted, and made, the snapshots of
    /// MusicStretches the spares lack for its voice, and is about to count
    /// them again and insert the voice. A call for another voice of the
    /// format made meanwhile changes what they lack.
    birthMusicSparesMade,
    barrierCount
  };

  /// Arm [barrier]. The *next* thread reaching it parks until released; any
  /// thread arriving after that passes straight through, so a barrier cannot
  /// accidentally catch work the test itself triggered.
  void armBarrier(DeviceBarrier barrier);

  /// Block until a thread has parked on [barrier].
  void waitBarrierReached(DeviceBarrier barrier);

  /// Release [barrier] and disarm it.
  void releaseBarrier(DeviceBarrier barrier);

  /// Called from production code. A no-op unless [barrier] is armed.
  void hitBarrier(DeviceBarrier barrier);

  /// Force the next [count] backend device starts to fail, so a test can drive
  /// the rebuild/retry path and the failure reporting behind it.
  void failNextDeviceStarts(int count);

  /// How many forced failures are still pending.
  int pendingForcedDeviceStartFailures();

  /// Counts real backend device starts -- the points where ma_device_start()
  /// actually runs, not merely where the engine considered starting. A start
  /// request that finds the device already running costs nothing and is
  /// deliberately not counted, which is what lets a test assert "teardown
  /// performed no device start" without tripping over a start that was already
  /// queued and harmlessly no-ops.
  void recordBackendDeviceStart();
  int backendDeviceStartCount();
  void resetBackendDeviceStartCount();

  /// Consume one forced failure. Called by the backend start path so a test
  /// can drive rebuild/retry deterministically rather than by unplugging
  /// hardware. Returns true when this start must be failed.
  bool consumeForcedDeviceStartFailure();
} // namespace soloud_test

#define SOLOUD_TEST_BARRIER(name)                                              \
  ::soloud_test::hitBarrier(::soloud_test::DeviceBarrier::name)

#else

#define SOLOUD_TEST_BARRIER(name) ((void)0)

#endif // SOLOUD_LIFECYCLE_TEST_HOOKS
