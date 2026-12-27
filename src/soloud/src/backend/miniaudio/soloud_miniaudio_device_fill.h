// How far the output device gets ahead of the time when it starts.
//
// A device that starts asks at once for the audio that fills its own buffers,
// and only then for one period every period: a Galaxy S22 takes 100 ms of audio
// in its first 80 ms, on top of the 80 ms that it plays meanwhile. The engine's
// clock counts what the device has taken, so it gets ahead of the time by as
// much.
//
// That matters to the clocked plays, which are placed on the engine's clock from
// the first of them (Soloud::getClockedDelaySamplesLocked_internal()). When the
// first one starts the device, the others are made once the clock has got ahead:
// if the first did not leave room for it, they find their time past, and start
// with the next buffer instead of on their own sample.
//
// No backend tells how much it is, so it is measured at every start, and the
// most that the device has taken holds for the next ones. It is counted from
// when the device is asked to start: the time it needs before it asks for audio
// (70 ms on a Mac, 10 to 25 ms on that phone) passes for the caller's clock too.
//
// start(), stop() and forget() are for the operations on the device, one at a
// time; take() is for the data callback; left() for any thread, and none of
// them waits.

#pragma once

#include <algorithm>
#include <atomic>
#include <climits>
#include <cstdint>

namespace soloud_device_fill
{
    class DeviceFill
    {
    public:
        /// The device is another one: nothing is known of it.
        void forget()
        {
            mFill.store(0, std::memory_order_relaxed);
            mAhead.store(kUnknown, std::memory_order_relaxed);
        }

        /// The device, that works at [rate], is about to start. [bufferFrames]
        /// is the engine's buffer.
        void start(int64_t nowNs, unsigned int rate, unsigned int bufferFrames)
        {
            mRate.store(rate, std::memory_order_relaxed);
            mCounted.store(std::max<int>(mAhead.load(std::memory_order_relaxed), (int)bufferFrames),
                           std::memory_order_relaxed);
            mTaken.store(0, std::memory_order_relaxed);
            mStartNs.store(nowNs, std::memory_order_relaxed);
            mPhase.store(starting, std::memory_order_release);
        }

        /// The device stops, or has stopped.
        void stop() { mPhase.store(stopped, std::memory_order_release); }

        /// The device takes [frames]. Returns how many frames further ahead of
        /// the time it has got than the clocked plays have left room for, since
        /// the last call that told so: 0, unless it takes more than it ever did.
        int take(unsigned int frames, int64_t nowNs)
        {
            int phase = mPhase.load(std::memory_order_acquire);
            if (phase == starting)
            {
                mFirstNs.store(nowNs, std::memory_order_relaxed);
                if (mPhase.compare_exchange_strong(phase, filling, std::memory_order_acq_rel))
                    phase = filling;
            }
            if (phase != filling)
                return 0;

            const int taken = mTaken.load(std::memory_order_relaxed) + (int)frames;
            mTaken.store(taken, std::memory_order_relaxed);
            const int64_t firstNs = mFirstNs.load(std::memory_order_relaxed);
            const int longest = (int)mRate.load(std::memory_order_relaxed); // 1 s
            const int fill = std::min<int>(taken - framesIn(nowNs - firstNs), longest);
            if (fill > mFill.load(std::memory_order_relaxed))
                mFill.store(fill, std::memory_order_relaxed);
            const int ahead = std::min<int>(
                taken - framesIn(nowNs - mStartNs.load(std::memory_order_relaxed)), longest);
            if (ahead > mAhead.load(std::memory_order_relaxed))
                mAhead.store(ahead, std::memory_order_relaxed);

            if (nowNs - firstNs > kFillNs)
                mPhase.compare_exchange_strong(phase, steady, std::memory_order_acq_rel);

            const int further = ahead - mCounted.load(std::memory_order_relaxed);
            if (further <= 0)
                return 0;
            mCounted.store(ahead, std::memory_order_relaxed);
            return further;
        }

        /// How many frames further ahead of the time the device is about to
        /// get: when it starts, if it is stopped, or in the rest of its start.
        unsigned int left(int64_t nowNs) const
        {
            const int fill = mFill.load(std::memory_order_relaxed);
            const int ahead = mAhead.load(std::memory_order_relaxed);
            int frames = 0;
            switch (mPhase.load(std::memory_order_acquire))
            {
                case stopped:
                    frames = ahead;
                    break;
                case starting:
                    // The later it is, the nearer is the first request.
                    if (ahead != kUnknown)
                        frames = std::min<int>(
                            ahead + framesIn(nowNs - mStartNs.load(std::memory_order_relaxed)), fill);
                    break;
                case filling:
                    frames = fill - (mTaken.load(std::memory_order_relaxed) -
                                     framesIn(nowNs - mFirstNs.load(std::memory_order_relaxed)));
                    break;
                default:
                    break;
            }
            return (unsigned int)std::max<int>(frames, 0);
        }

    private:
        enum Phase
        {
            stopped,
            starting, // it has not asked for audio yet
            filling,
            steady
        };

        // What a device takes ahead of the time it has taken in this time from
        // its first request: in 80 to 200 ms the phone above.
        static constexpr int64_t kFillNs = 250000000;
        static constexpr int kUnknown = INT_MIN;

        int framesIn(int64_t ns) const
        {
            // Of a time without end, as of a device that never asks for audio,
            // 10 s are enough.
            const int64_t limited = std::min<int64_t>(std::max<int64_t>(ns, 0), 10000000000);
            return (int)((double)limited * 1e-9 * mRate.load(std::memory_order_relaxed));
        }

        std::atomic<int> mPhase{stopped};
        std::atomic<unsigned int> mRate{0};
        // The most the device has got ahead of the time, in frames: counted from
        // its first request, and from when it was asked to start.
        std::atomic<int> mFill{0};
        std::atomic<int> mAhead{kUnknown};
        // How far ahead the clocked plays have left room for, as mAhead.
        std::atomic<int> mCounted{0};
        // Of the current start: when it was asked for, when the device first
        // asked for audio, and what it has taken since, in frames.
        std::atomic<int64_t> mStartNs{0};
        std::atomic<int64_t> mFirstNs{0};
        std::atomic<int> mTaken{0};
    };
} // namespace soloud_device_fill
