// How the clock of the output device stands against the time.
//
// The engine's clock counts the samples that the device has taken, and the
// clocked plays have to know how it parts from the time (see
// src/soloud/include/soloud_clocked_anchor.h). It does so in two ways:
//
// - A device that starts asks at once for the audio that fills its own buffers,
//   and only then for one period every period: a Galaxy S22 takes 100 ms of audio
//   in its first 80 ms, on top of the 80 ms that it plays meanwhile. From then on
//   the engine's clock is ahead of the time by as much, or by a little less or
//   more: not every start is the same.
// - A device counts its samples on a clock of its own, which gains or loses some
//   tens of parts per million on the system's. It also takes nothing for a while
//   when the system holds it up.
//
// No backend tells either, so both are measured, on the requests of audio:
//
// - fill() tells how far ahead of the time the device is about to get. It is what
//   it has got to at its starts, mostly the last ones, and counts from when it is
//   asked to start: the time that it needs before it asks for audio (70 ms on a
//   Mac, 2 to 25 ms on that phone) passes for the caller of a clocked play too.
//   Of a device that has never started it is what the backend expects, if that
//   can tell.
// - gained() tells what it has gained on the time once started. A request comes
//   up to a period early or late, so it is the average of some seconds of them
//   against the average of the seconds before.
//
// The requests also tell, with atOnce(), how much the device takes in one go. They
// are as long as the engine wants them, and a device whose own period is longer
// makes several in a row: seven every 19 ms on that phone, if they are of 128
// frames. A re-mix of the render-ahead ring has to know how far the next ones get.
//
// A browser asks for audio on a thread that has no clock but the one of the day,
// which is put right now and then. There the clocked plays look() at the clock of
// the audio context, and only gained() tells anything.
//
// forget(), expect(), start() and stop() are for the operations on the device, one
// at a time; take() is for the data callback; look() for one thread; the others
// for any, and none of them waits.

#pragma once

#include <algorithm>
#include <atomic>
#include <climits>
#include <cmath>
#include <cstdint>

namespace soloud_device_clock
{
    class DeviceClock
    {
    public:
        /// The device is another one: nothing is known of its starts.
        void forget()
        {
            mPhase.store(stopped, std::memory_order_release);
            mFill.store(kUnknown, std::memory_order_relaxed);
            mAhead.store(kUnknown, std::memory_order_relaxed);
            mAtOnce.store(0, std::memory_order_relaxed);
        }

        /// The device, that works at [rate], should get [frames] ahead of the time
        /// when it starts. Counts only as long as nothing else is known of it.
        void expect(unsigned int frames, unsigned int rate)
        {
            if (frames == 0 || mFill.load(std::memory_order_relaxed) != kUnknown)
                return;
            const int limited = (int)std::min(frames, rate);
            mFill.store(limited, std::memory_order_relaxed);
            mAhead.store(limited, std::memory_order_relaxed);
        }

        /// The device, that works at [rate], is about to start.
        void start(int64_t nowNs, unsigned int rate)
        {
            learn(false);
            mRate.store(rate, std::memory_order_relaxed);
            mTaken.store(0, std::memory_order_relaxed);
            mMostFill.store(kUnknown, std::memory_order_relaxed);
            mMostAhead.store(kUnknown, std::memory_order_relaxed);
            mStartNs.store(nowNs, std::memory_order_relaxed);
            mPhase.store(starting, std::memory_order_release);
        }

        /// The device stops, or has stopped.
        void stop()
        {
            learn(false);
            mPhase.store(stopped, std::memory_order_release);
        }

        /// The engine mixes [frames] for the device, that asks for them now.
        void take(unsigned int frames, int64_t nowNs)
        {
            int phase = mPhase.load(std::memory_order_acquire);
            if (phase == starting)
            {
                mFirstNs.store(nowNs, std::memory_order_relaxed);
                if (mPhase.compare_exchange_strong(phase, filling, std::memory_order_acq_rel))
                    phase = filling;
            }
            if (phase != filling && phase != steady)
                return;

            countAtOnce(frames, nowNs);
            const int64_t taken = mTaken.load(std::memory_order_relaxed) + frames;
            mTaken.store(taken, std::memory_order_relaxed);
            const int64_t firstNs = mFirstNs.load(std::memory_order_relaxed);
            if (phase == steady)
            {
                average((double)taken - framesIn(nowNs - firstNs), nowNs);
                return;
            }

            raise(mMostFill, (double)taken - framesIn(nowNs - firstNs));
            raise(mMostAhead,
                  (double)taken - framesIn(nowNs - mStartNs.load(std::memory_order_relaxed)));
            if (nowNs - firstNs <= kFillNs)
                return;
            learn(true);
            mAveraged.store(false, std::memory_order_relaxed);
            startAverage(nowNs);
            mPhase.compare_exchange_strong(phase, steady, std::memory_order_acq_rel);
        }

        /// The device's own clock tells [seconds] now, and the engine has mixed
        /// [mixed] frames for it, in buffers of [buffer]. For a device whose
        /// requests are not timed with take().
        void look(double seconds, int64_t mixed, unsigned int buffer, int64_t nowNs)
        {
            const double taken = seconds * mRate.load(std::memory_order_relaxed);
            switch (mPhase.load(std::memory_order_acquire))
            {
                case starting:
                    mFirstNs.store(nowNs, std::memory_order_relaxed);
                    mTaken.store((int64_t)taken, std::memory_order_relaxed);
                    mPhase.store(filling, std::memory_order_release);
                    break;
                case filling:
                    // It has not started yet.
                    if ((int64_t)taken == mTaken.load(std::memory_order_relaxed))
                        mFirstNs.store(nowNs, std::memory_order_relaxed);
                    if (nowNs - mFirstNs.load(std::memory_order_relaxed) <= kFillNs)
                        return;
                    mAveraged.store(false, std::memory_order_relaxed);
                    startAverage(nowNs);
                    mPhase.store(steady, std::memory_order_release);
                    break;
                case steady:
                    average(taken - framesIn(nowNs), nowNs, (double)mixed - taken, buffer);
                    break;
                default:
                    break;
            }
        }

        /// How many frames further ahead of the time the device is about to
        /// get: when it starts, if it is stopped, or in the rest of its start.
        /// 0 if nothing is known of its starts.
        unsigned int fill(int64_t nowNs) const
        {
            const int fill = mFill.load(std::memory_order_relaxed);
            const int ahead = mAhead.load(std::memory_order_relaxed);
            if (fill == kUnknown || ahead == kUnknown)
                return 0;
            double frames = 0;
            switch (mPhase.load(std::memory_order_acquire))
            {
                case stopped:
                    frames = ahead;
                    break;
                case starting:
                    // The later it is, the nearer is the first request.
                    frames = std::min<double>(
                        ahead + framesIn(nowNs - mStartNs.load(std::memory_order_relaxed)), fill);
                    break;
                case filling:
                    // This start can go further than the ones before.
                    frames = std::max(fill, mMostFill.load(std::memory_order_relaxed)) -
                             ((double)mTaken.load(std::memory_order_relaxed) -
                              framesIn(nowNs - mFirstNs.load(std::memory_order_relaxed)));
                    break;
                default:
                    break;
            }
            return (unsigned int)std::max(frames, 0.0);
        }

        /// How many frames the device has gained on the time so far: less than
        /// before if it has lost some.
        int64_t gained() const { return mGained.load(std::memory_order_relaxed); }

        /// How many frames the device takes in one go. 0 if it is not known.
        unsigned int atOnce() const { return mAtOnce.load(std::memory_order_relaxed); }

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
        // How long the requests are averaged for. In 4 s the averages of that
        // phone, whose requests come up to 12 ms early or late, are within
        // 0.3 ms from one another.
        static constexpr int64_t kWindowNs = 4000000000;
        // And how many of them: with look() there are as many as clocked plays,
        // each off by up to the 10 ms or so that a browser mixes at once.
        static constexpr int kWindowCount = 16;
        static constexpr int kUnknown = INT_MIN;

        double framesIn(int64_t ns) const
        {
            return (double)ns * 1e-9 * mRate.load(std::memory_order_relaxed);
        }

        // One second is enough: a device that asks for audio without end gets no
        // further ahead than that.
        void raise(std::atomic<int> &most, double frames) const
        {
            const double second = mRate.load(std::memory_order_relaxed);
            const int limited = (int)std::min(std::max(frames, -second), second);
            if (limited > most.load(std::memory_order_relaxed))
                most.store(limited, std::memory_order_relaxed);
        }

        // Takes note of how far ahead the device has got in this start. One that
        // is not [whole], as the device stops in it, may have been about to go
        // further: it counts only if it went further than the others.
        void learn(bool whole)
        {
            if (!whole && mPhase.load(std::memory_order_acquire) != filling)
                return;
            learn(mFill, mMostFill.load(std::memory_order_relaxed), whole);
            learn(mAhead, mMostAhead.load(std::memory_order_relaxed), whole);
        }

        // The starts differ, by up to 40 ms on that phone, so what is known is
        // between their average and the most of them. The most alone would keep
        // every first sound waiting for the worst start there has been.
        static void learn(std::atomic<int> &known, int seen, bool whole)
        {
            const int before = known.load(std::memory_order_relaxed);
            if (seen == kUnknown)
                return;
            if (before == kUnknown)
                known.store(seen, std::memory_order_relaxed);
            else if (seen > before)
                known.store(seen - (seen - before) / 2, std::memory_order_relaxed);
            else if (whole)
                known.store(before - (before - seen) / 8, std::memory_order_relaxed);
        }

        // A request made before half of its frames have been played belongs to
        // the ones before it. The most of them counts at once, and goes slowly
        // when they get fewer: a device takes more only when it starts, or now
        // and then a request less.
        void countAtOnce(unsigned int frames, int64_t nowNs)
        {
            const unsigned int known = mAtOnce.load(std::memory_order_relaxed);
            unsigned int run = mRun.load(std::memory_order_relaxed);
            if (framesIn(nowNs - mLastNs.load(std::memory_order_relaxed)) < frames * 0.5)
            {
                run += frames;
            }
            else
            {
                if (run < known)
                    mAtOnce.store(known - (known - run + 7) / 8, std::memory_order_relaxed);
                run = frames;
            }
            mLastNs.store(nowNs, std::memory_order_relaxed);
            mRun.store(run, std::memory_order_relaxed);
            if (run > mAtOnce.load(std::memory_order_relaxed))
                mAtOnce.store(run, std::memory_order_relaxed);
        }

        void startAverage(int64_t nowNs)
        {
            mWindowNs.store(nowNs, std::memory_order_relaxed);
            mSum.store(0, std::memory_order_relaxed);
            mMixedSum.store(0, std::memory_order_relaxed);
            mCount.store(0, std::memory_order_relaxed);
        }

        // Adds a moment in which the device is [ahead] of the time. If the
        // engine can have mixed nothing for a [buffer] that the device has
        // taken, [mixed] is how far ahead of the device it is.
        void average(double ahead, int64_t nowNs, double mixed = 0, unsigned int buffer = 0)
        {
            const double sum = mSum.load(std::memory_order_relaxed) + ahead;
            const double mixedSum = mMixedSum.load(std::memory_order_relaxed) + mixed;
            const int count = mCount.load(std::memory_order_relaxed) + 1;
            if (count < kWindowCount ||
                nowNs - mWindowNs.load(std::memory_order_relaxed) < kWindowNs)
            {
                mSum.store(sum, std::memory_order_relaxed);
                mMixedSum.store(mixedSum, std::memory_order_relaxed);
                mCount.store(count, std::memory_order_relaxed);
                return;
            }
            const double mean = sum / count;
            const double mixedMean = mixedSum / count;
            if (mAveraged.load(std::memory_order_relaxed))
            {
                double gain = mean - mMean.load(std::memory_order_relaxed);
                // The engine is up to a buffer ahead of the device, and half a
                // buffer on average: only whole ones can be missing.
                if (buffer > 0)
                    gain += buffer *
                            std::round((mixedMean - mMixedMean.load(std::memory_order_relaxed)) /
                                       buffer);
                // More than a second is the system that has slept.
                if (std::fabs(gain) < mRate.load(std::memory_order_relaxed))
                {
                    // To the frame, without losing the rest.
                    const double exact = mGainedExact.load(std::memory_order_relaxed) + gain;
                    mGainedExact.store(exact, std::memory_order_relaxed);
                    mGained.store((int64_t)std::llround(exact), std::memory_order_relaxed);
                }
            }
            mMean.store(mean, std::memory_order_relaxed);
            mMixedMean.store(mixedMean, std::memory_order_relaxed);
            mAveraged.store(true, std::memory_order_relaxed);
            startAverage(nowNs);
        }

        std::atomic<int> mPhase{stopped};
        std::atomic<unsigned int> mRate{0};
        // How far the device gets ahead of the time when it starts, in frames:
        // counted from its first request, and from when it was asked to start.
        std::atomic<int> mFill{kUnknown};
        std::atomic<int> mAhead{kUnknown};
        // Of the current start: when it was asked for, when the device first
        // asked for audio, what it has taken since, and the most that it has got
        // ahead, as above.
        std::atomic<int64_t> mStartNs{0};
        std::atomic<int64_t> mFirstNs{0};
        std::atomic<int64_t> mTaken{0};
        std::atomic<int> mMostFill{kUnknown};
        std::atomic<int> mMostAhead{kUnknown};
        // The most frames that it takes in one go, those of the last requests
        // that came together, and when the last of them came.
        std::atomic<unsigned int> mAtOnce{0};
        std::atomic<unsigned int> mRun{0};
        std::atomic<int64_t> mLastNs{0};
        // The requests that are being averaged, from when, and the averages of
        // the ones before them. Only the data callback uses these, but another
        // thread calls it after each start.
        std::atomic<int64_t> mWindowNs{0};
        std::atomic<double> mSum{0};
        std::atomic<double> mMixedSum{0};
        std::atomic<int> mCount{0};
        std::atomic<bool> mAveraged{false};
        std::atomic<double> mMean{0};
        std::atomic<double> mMixedMean{0};
        std::atomic<double> mGainedExact{0};
        std::atomic<int64_t> mGained{0};
    };
} // namespace soloud_device_clock
