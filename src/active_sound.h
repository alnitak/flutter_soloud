#ifndef ACTIVE_SOUND_H
#define ACTIVE_SOUND_H

#include "enums.h"
#include "filters/filters_fwd.h"
#include "soloud/include/soloud.h"

#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <vector>

#define MAX_DOUBLE 1.7976931348623157e+308

struct ActiveHandle {
  SoLoud::handle handle;
  // this is managed only in `audiobuffer.cpp` an it is used to
  // know when a handle reaches the end or when there is not enough data
  // in the buffer to resume playing. Used also to send the buffering events.
  SoLoud::time bufferingTime;
  // true while the voice of a stream is paused to wait for data: the only
  // pause that data ends. One of the user (setPause, a play that starts
  // paused, schedulePause) holds until the user resumes the voice.
  bool isBufferingPaused = false;
  // When the pause set with schedulePause() is due, in the voice's own time
  // (Soloud::getStreamTime(), which stands still while the voice is paused),
  // or MAX_DOUBLE without one. The engine forgets it when the voice pauses to
  // wait for data: Player::applyPauseState() sets it again when it resumes.
  SoLoud::time pauseDueAt = MAX_DOUBLE;
};

/// The default number of concurrent voices - maximum number of "streams" - is
/// 16, but this can be adjusted at runtime
struct ActiveSound {
  std::unique_ptr<SoLoud::AudioSource> sound;
  SoundType soundType;
  std::vector<ActiveHandle> handle;
  std::unique_ptr<Filters> filters;
  // unique identifier of this sound based on the file name
  unsigned int soundHash;
  std::string completeFileName;

  /// A call that uses the sound after releasing Player::sounds_mutex pins it
  /// (Player::SoundUse), under that mutex, when it looks it up. A disposal
  /// sets [disposed] and takes the sound out of the Player under that mutex,
  /// then waits without it until no call pins the sound, before it destroys
  /// it (Player::waitForPinnedCalls()).
  void pin() {
    std::lock_guard<std::mutex> lock(pinMutex);
    ++pins;
  }
  void unpin() {
    // Notified under the lock: the waiter destroys the sound as soon as it
    // sees no pin.
    std::lock_guard<std::mutex> lock(pinMutex);
    if (--pins == 0) unpinned.notify_all();
  }
  void waitUntilUnpinned() {
    std::unique_lock<std::mutex> lock(pinMutex);
    unpinned.wait(lock, [this] { return pins == 0; });
  }

  /// Set under Player::sounds_mutex when a disposal takes the sound out. A
  /// pinned play reads it there when it registers its voice, and stops the
  /// voice instead when it is set: the disposal has already stopped the
  /// voices it could see.
  bool disposed = false;

  std::mutex pinMutex;
  std::condition_variable unpinned;
  int pins = 0; // Guarded by pinMutex.
};

#endif // ACTIVE_SOUND_H