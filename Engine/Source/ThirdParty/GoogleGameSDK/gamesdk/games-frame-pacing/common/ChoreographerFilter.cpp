/*
 * Copyright 2018 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "ChoreographerFilter.h"

#define LOG_TAG "ChoreographerFilter"

#include <android/log.h>  // EPIC CHANGE
#include <sched.h>
#include <unistd.h>

#include <algorithm>  // EPIC CHANGE
#include <array>      // EPIC CHANGE
#include <deque>
#include <string>
#include <thread>

#include "Settings.h"
#include "SwappyLog.h"
#include "Thread.h"
#include "Trace.h"

using namespace std::chrono_literals;
using time_point = std::chrono::steady_clock::time_point;

// EPIC CHANGE BEGIN: filter switches and diagnostics.
// SWAPPY_LOG* compile out unless ENABLE_SWAPPY_LOGGING is set, so these log
// directly. One-time lines are always on; the per-second summary needs
// Swappy_setFilterLogging.
#define FILTER_LOGI(...) \
    __android_log_print(ANDROID_LOG_INFO, "SwappyFilter", __VA_ARGS__)
#define FILTER_LOGW(...) \
    __android_log_print(ANDROID_LOG_WARN, "SwappyFilter", __VA_ARGS__)

namespace {

std::atomic<bool> gUseVsyncTime{true};
std::atomic<bool> gPeriodClamp{true};
std::atomic<bool> gLogging{false};

struct FilterOptions {
    bool useVsyncTime;
    bool periodClamp;
    bool logging;

    static FilterOptions current() {
        return {gUseVsyncTime.load(std::memory_order_relaxed),
                gPeriodClamp.load(std::memory_order_relaxed),
                gLogging.load(std::memory_order_relaxed)};
    }
    bool operator!=(const FilterOptions& other) const {
        return useVsyncTime != other.useVsyncTime ||
               periodClamp != other.periodClamp || logging != other.logging;
    }
};

double toMs(std::chrono::nanoseconds ns) { return ns.count() / 1e6; }

const char* onOff(bool value) { return value ? "on" : "off"; }

}  // anonymous namespace
// EPIC CHANGE END

namespace {

class Timer {
   public:
    // EPIC CHANGE BEGIN: period clamp and diagnostics
    struct Stats {
        int64_t lateSteps = 0;   // more than 1.5 periods late: base stepped
        int64_t ignored = 0;     // more than half a period early: dropped
        int64_t clampHits = 0;   // accepted updates the clamp limited
        std::chrono::nanoseconds maxAbsError{0};  // largest accepted error
    };
    static constexpr size_t kRecentErrors = 8;

    Timer(std::chrono::nanoseconds refreshPeriod,
          std::chrono::nanoseconds appToSfDelay, int32_t thread)
        : mRefreshPeriod(refreshPeriod),
          mConfiguredPeriod(refreshPeriod),
          mAppToSfDelay(appToSfDelay),
          mThread(thread) {}

    void setPeriodClamp(bool enabled) { mPeriodClamp = enabled; }

    // Back to the state of a new Timer, as at a filter start: the period
    // returns to the reported refresh period and the base to now. Used when a
    // filter switch changes, since a timer that already drifted would not
    // recover on its own (exact vsync timestamps hold a whole multiple of the
    // period steady, and the clamp only acts on accepted updates).
    void restart() {
        const auto now = std::chrono::steady_clock::now();
        mRefreshPeriod = mConfiguredPeriod;
        mBaseTime = now;
        mLastTimestamp = now;
        mRepeatCount = 0;
        mErrorCount = 0;
        mStats = Stats{};
        mLoggedClamp = false;
    }

    std::chrono::nanoseconds period() const { return mRefreshPeriod; }
    std::chrono::nanoseconds configuredPeriod() const {
        return mConfiguredPeriod;
    }

    // Returns the stats since the last call and starts a new window.
    Stats takeStats() {
        Stats stats = mStats;
        mStats = Stats{};
        return stats;
    }

    // The last accepted timestamp errors, oldest first, in microseconds.
    std::string recentErrors() const {
        std::string out;
        const size_t count = std::min(mErrorCount, kRecentErrors);
        for (size_t i = 0; i < count; ++i) {
            const size_t index = (mErrorCount - count + i) % kRecentErrors;
            if (!out.empty()) out += " ";
            out += std::to_string(mRecentErrors[index].count() / 1000);
        }
        return out.empty() ? "none" : out;
    }
    // EPIC CHANGE END

    // Returns false if we have detected that we have received the same
    // timestamp multiple times so that the caller can wait for fresh timestamps
    bool addTimestamp(time_point point) {
        // Keep track of the previous timestamp and how many times we've seen it
        // to determine if we've stopped receiving Choreographer callbacks,
        // which would indicate that we should probably stop until we see them
        // again (e.g., if the app has been moved to the background)
        if (point == mLastTimestamp) {
            if (mRepeatCount++ > 5) {
                return false;
            }
        } else {
            mRepeatCount = 0;
        }
        mLastTimestamp = point;

        point += mAppToSfDelay;

        bool moreThanOneRefreshPeriodElapsed =
            mBaseTime + mRefreshPeriod * 1.5 < point;
        if (moreThanOneRefreshPeriodElapsed) {
            do {
                mBaseTime += mRefreshPeriod;
            } while (mBaseTime + mRefreshPeriod * 1.5 < point);
            mBaseTime += mRefreshPeriod;
            ++mStats.lateSteps;  // EPIC CHANGE
            // Long waits pollute the filter so don't adjust refreshPeriod.
            return true;
        }

        std::chrono::nanoseconds delta = (point - (mBaseTime + mRefreshPeriod));
        if (delta < -mRefreshPeriod / 2) {
            // Also ignore short intervals
            ++mStats.ignored;  // EPIC CHANGE
            return true;
        }

        // EPIC CHANGE BEGIN: diagnostics
        mRecentErrors[mErrorCount % kRecentErrors] = delta;
        ++mErrorCount;
        mStats.maxAbsError =
            std::max(mStats.maxAbsError, delta < 0ns ? -delta : delta);
        // EPIC CHANGE END

        // Exponential smoothing factor = 0.04 avoids roughness.
        mRefreshPeriod += delta / 25;

        // EPIC CHANGE BEGIN: keep the period within 10% of the
        // reported refresh period. A correct timer never needs to leave that
        // band, and a drifted timer cannot settle on a whole multiple of the
        // period (stable with exact vsync timestamps) or wander off grid; with
        // an unreported rate change it ticks at the band edge instead. The
        // filter restarts on a reported period change, so the band follows it.
        if (mPeriodClamp) {
            const auto minPeriod = mConfiguredPeriod * 9 / 10;
            const auto maxPeriod = mConfiguredPeriod * 11 / 10;
            const auto unclamped = mRefreshPeriod;
            mRefreshPeriod = std::clamp(mRefreshPeriod, minPeriod, maxPeriod);
            if (mRefreshPeriod != unclamped) {
                ++mStats.clampHits;
                if (!mLoggedClamp) {
                    mLoggedClamp = true;
                    FILTER_LOGI(
                        "Filter%d: period clamp engaged: %.3f ms limited to "
                        "%.3f ms (reported period %.3f ms)",
                        mThread, toMs(unclamped), toMs(mRefreshPeriod),
                        toMs(mConfiguredPeriod));
                }
            }
        }
        // EPIC CHANGE END
        mBaseTime += mRefreshPeriod;

        return true;
    }

    void sleep(std::chrono::nanoseconds offset) {
        if (offset < -(mRefreshPeriod / 2) || offset > mRefreshPeriod / 2) {
            offset = 0ms;
        }

        const auto now = std::chrono::steady_clock::now();
        auto targetTime = mBaseTime + mRefreshPeriod + offset;
        while (targetTime < now) {
            targetTime += mRefreshPeriod;
        }

        std::this_thread::sleep_until(targetTime);
    }

   private:
    std::chrono::nanoseconds mRefreshPeriod;
    const std::chrono::nanoseconds mConfiguredPeriod;  // EPIC CHANGE
    const std::chrono::nanoseconds mAppToSfDelay;
    time_point mBaseTime = std::chrono::steady_clock::now();

    time_point mLastTimestamp = std::chrono::steady_clock::now();
    std::optional<std::chrono::nanoseconds> mSfToVsyncDelay;
    int32_t mRepeatCount = 0;
    // EPIC CHANGE BEGIN
    const int32_t mThread;
    bool mPeriodClamp = true;
    bool mLoggedClamp = false;
    Stats mStats;
    std::array<std::chrono::nanoseconds, kRecentErrors> mRecentErrors{};
    size_t mErrorCount = 0;
    // EPIC CHANGE END
};

}  // anonymous namespace

namespace swappy {

// EPIC CHANGE BEGIN
void ChoreographerFilter::setUseVsyncTime(bool enabled) {
    gUseVsyncTime.store(enabled, std::memory_order_relaxed);
}

void ChoreographerFilter::setPeriodClamp(bool enabled) {
    gPeriodClamp.store(enabled, std::memory_order_relaxed);
}

void ChoreographerFilter::setLogging(bool enabled) {
    gLogging.store(enabled, std::memory_order_relaxed);
}
// EPIC CHANGE END

ChoreographerFilter::ChoreographerFilter(std::chrono::nanoseconds refreshPeriod,
                                         std::chrono::nanoseconds appToSfDelay,
                                         Worker doWork)
    : mRefreshPeriod(refreshPeriod),
      mAppToSfDelay(appToSfDelay),
      mDoWork(doWork) {
    Settings::getInstance()->addListener([this]() { onSettingsChanged(); });

    std::lock_guard<std::mutex> lock(mThreadPoolMutex);
    mUseAffinity = Settings::getInstance()->getUseAffinity();
    launchThreadsLocked();
}

ChoreographerFilter::~ChoreographerFilter() {
    std::lock_guard<std::mutex> lock(mThreadPoolMutex);
    terminateThreadsLocked();
}

void ChoreographerFilter::onChoreographer(
    std::optional<std::chrono::nanoseconds> sfToVsyncDelay,
    std::optional<std::chrono::steady_clock::time_point> vsyncTime) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(mMutex);
    // Prefer the vsync time Android passed with the callback. The arrival time
    // also contains the callback's delivery delay, which varies from frame to
    // frame. The Timer folds every timestamp error into its period estimate,
    // and that delay biases it: under uneven delivery the period can drift to
    // two or more refresh periods and halve the frame rate. Fall back to the
    // arrival time if the vsync time is missing or not plausible.
    constexpr auto kMaxVsyncTimeAge = std::chrono::seconds(1);
    // EPIC CHANGE BEGIN: switchable (Swappy_setFilterUseVsyncTime),
    // with one-time diagnostics per filter start
    const bool wantVsyncTime = gUseVsyncTime.load(std::memory_order_relaxed);
    const bool vsyncTimePlausible =
        vsyncTime && *vsyncTime <= now && now - *vsyncTime < kMaxVsyncTimeAge;
    const bool useVsyncTime = wantVsyncTime && vsyncTimePlausible;
    mLastTimestamp = useVsyncTime ? *vsyncTime : now;

    if (!mLoggedFirstCallback) {
        mLoggedFirstCallback = true;
        if (vsyncTime) {
            FILTER_LOGI(
                "first callback: vsync time supplied, arrival - vsync = %.3f "
                "ms; timestamp used: %s",
                toMs(now - *vsyncTime), useVsyncTime ? "vsync" : "arrival");
        } else {
            FILTER_LOGI(
                "first callback: no vsync time supplied; timestamp used: "
                "arrival");
        }
    }
    if (wantVsyncTime && !vsyncTimePlausible) {
        ++mFallbackCount;
        if (!mLoggedFirstFallback) {
            mLoggedFirstFallback = true;
            if (!vsyncTime) {
                FILTER_LOGW(
                    "falling back to the arrival time: no vsync time "
                    "supplied");
            } else if (*vsyncTime > now) {
                FILTER_LOGW(
                    "falling back to the arrival time: vsync time %.3f ms in "
                    "the future",
                    toMs(*vsyncTime - now));
            } else {
                FILTER_LOGW(
                    "falling back to the arrival time: vsync time %.3f ms old",
                    toMs(now - *vsyncTime));
            }
        }
    }
    // EPIC CHANGE END
    mSfToVsyncDelay = sfToVsyncDelay;
    ++mSequenceNumber;
    mCondition.notify_all();
}

void ChoreographerFilter::launchThreadsLocked() {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mIsRunning = true;
        // EPIC CHANGE BEGIN
        mFallbackCount = 0;
        mLoggedFirstCallback = false;
        mLoggedFirstFallback = false;
        // EPIC CHANGE END
    }

    const int32_t numThreads = getNumCpus() > 2 ? 2 : 1;
    // EPIC CHANGE BEGIN: one-time diagnostics
    const FilterOptions options = FilterOptions::current();
    FILTER_LOGI(
        "filter start: refresh period %.3f ms, app-to-SF "
        "offset %.3f ms, %d thread(s); vsync stamps %s, period clamp %s "
        "(+-10%%), per-second log %s",
        toMs(mRefreshPeriod), toMs(mAppToSfDelay), numThreads,
        onOff(options.useVsyncTime), onOff(options.periodClamp),
        onOff(options.logging));
    // EPIC CHANGE END
    for (int32_t thread = 0; thread < numThreads; ++thread) {
        mThreadPool.push_back(
            Thread([this, thread]() { threadMain(mUseAffinity, thread); }));
    }
}

void ChoreographerFilter::terminateThreadsLocked() {
    {
        std::lock_guard<std::mutex> lock(mMutex);
        mIsRunning = false;
        mCondition.notify_all();
    }

    for (auto& thread : mThreadPool) {
        thread.join();
    }
    mThreadPool.clear();
}

void ChoreographerFilter::onSettingsChanged() {
    // EPIC CHANGE BEGIN: read the settings under the pool lock, otherwise a concurrent
    // notification can restart the threads with an older snapshot
    std::lock_guard<std::mutex> lock(mThreadPoolMutex);
    const bool useAffinity = Settings::getInstance()->getUseAffinity();
    const Settings::DisplayTimings displayTimings =
        Settings::getInstance()->getDisplayTimings();
    // EPIC CHANGE END
    if (useAffinity == mUseAffinity &&
        mRefreshPeriod == displayTimings.refreshPeriod &&
        mAppToSfDelay == displayTimings.sfOffset - displayTimings.appOffset) {  // EPIC CHANGE
        return;
    }

    terminateThreadsLocked();
    mUseAffinity = useAffinity;
    mRefreshPeriod = displayTimings.refreshPeriod;
    mAppToSfDelay = displayTimings.sfOffset - displayTimings.appOffset;
    SWAPPY_LOGV(
        "onSettingsChanged(): refreshPeriod=%lld, appOffset=%lld, "
        "sfOffset=%lld",
        (long long)displayTimings.refreshPeriod.count(),
        (long long)displayTimings.appOffset.count(),
        (long long)displayTimings.sfOffset.count());
    launchThreadsLocked();
}

void ChoreographerFilter::threadMain(bool useAffinity, int32_t thread) {
    // EPIC CHANGE BEGIN: switches and diagnostics
    Timer timer(mRefreshPeriod, mAppToSfDelay, thread);
    FilterOptions options = FilterOptions::current();
    timer.setPeriodClamp(options.periodClamp);

    // Once a second, compare this thread's ticks with the Choreographer
    // callbacks. A thread that stays well below the callback rate is stuck on
    // a multiple of the period (or Swappy's period is stale): warn once per
    // filter start, and say once if it recovers.
    constexpr auto kWindow = std::chrono::seconds(1);
    constexpr int64_t kMinCallbacks = 10;
    constexpr int kSlowWindowsToWarn = 2;
    auto windowStart = std::chrono::steady_clock::now();
    int64_t windowTicks = 0;
    int64_t windowStartSequence = -1;
    int64_t windowStartFallbacks = 0;
    int slowWindows = 0;
    bool warnedSlow = false;
    bool loggedRecovery = false;
    // EPIC CHANGE END

    {
        int cpu = getNumCpus() - 1 - thread;
        if (cpu >= 0) {
            setAffinity(cpu);
        }
    }

    std::string threadName = "Filter";
    threadName += swappy::to_string(thread);
    pthread_setname_np(pthread_self(), threadName.c_str());

    std::unique_lock<std::mutex> lock(mMutex);
    while (true) {
        auto timestamp = mLastTimestamp;
        auto delay = mSfToVsyncDelay;
        const auto workDuration = mWorkDuration.load(std::memory_order_relaxed);
        // EPIC CHANGE BEGIN
        const int64_t sequence = mSequenceNumber;
        const int64_t fallbacks = mFallbackCount;
        // EPIC CHANGE END
        lock.unlock();

        // EPIC CHANGE BEGIN: pick up switch changes, and the
        // per-second diagnostics
        {
            const FilterOptions current = FilterOptions::current();
            if (current != options) {
                // A change to the timestamp source or the clamp restarts the
                // timer, so the new setting starts from a known state instead
                // of whatever the old one drifted to.
                const bool restartTimer =
                    current.useVsyncTime != options.useVsyncTime ||
                    current.periodClamp != options.periodClamp;
                options = current;
                timer.setPeriodClamp(options.periodClamp);
                if (restartTimer) {
                    timer.restart();
                    // Start a fresh measurement window for the new settings.
                    windowStart = std::chrono::steady_clock::now();
                    windowStartSequence = sequence;
                    windowStartFallbacks = fallbacks;
                    windowTicks = 0;
                    slowWindows = 0;
                    warnedSlow = false;
                    loggedRecovery = false;
                }
                if (thread == 0) {
                    FILTER_LOGI(
                        "switches changed: vsync stamps %s, period clamp %s, "
                        "per-second log %s%s",
                        onOff(options.useVsyncTime),
                        onOff(options.periodClamp), onOff(options.logging),
                        restartTimer ? "; filter timers restarted" : "");
                }
            }

            const auto now = std::chrono::steady_clock::now();
            if (windowStartSequence < 0) {
                windowStartSequence = sequence;
                windowStartFallbacks = fallbacks;
            } else if (now - windowStart >= kWindow) {
                const int64_t callbacks = sequence - windowStartSequence;
                const Timer::Stats stats = timer.takeStats();
                const double ratio = (double)timer.period().count() /
                                     (double)timer.configuredPeriod().count();
                const bool slow = callbacks >= kMinCallbacks &&
                                  windowTicks * 4 < callbacks * 3;
                slowWindows = slow ? slowWindows + 1 : 0;
                if (slowWindows == kSlowWindowsToWarn && !warnedSlow) {
                    warnedSlow = true;
                    FILTER_LOGW(
                        "Filter%d: ticking below 3/4 of the Choreographer "
                        "callback rate for %d s: last 1 s %lld ticks, %lld "
                        "callbacks; timer period %.3f ms (%.2fx the reported "
                        "%.3f ms), app-to-SF offset %.3f ms, vsync stamps "
                        "%s, period clamp %s, fallbacks %lld; last errors "
                        "(us): %s",
                        thread, kSlowWindowsToWarn, (long long)windowTicks,
                        (long long)callbacks, toMs(timer.period()), ratio,
                        toMs(timer.configuredPeriod()), toMs(mAppToSfDelay),
                        onOff(options.useVsyncTime),
                        onOff(options.periodClamp),
                        (long long)(fallbacks - windowStartFallbacks),
                        timer.recentErrors().c_str());
                } else if (warnedSlow && !slow && !loggedRecovery &&
                           callbacks >= kMinCallbacks) {
                    loggedRecovery = true;
                    FILTER_LOGI(
                        "Filter%d: no longer below 3/4 of the callback rate: last 1 s %lld "
                        "ticks, %lld callbacks; timer period %.3f ms",
                        thread, (long long)windowTicks, (long long)callbacks,
                        toMs(timer.period()));
                }
                if (options.logging) {
                    FILTER_LOGI(
                        "Filter%d: 1 s: %lld callbacks, %lld ticks, timer "
                        "period %.3f ms (%.3fx), clamp hits %lld, fallbacks "
                        "%lld, late steps %lld, ignored %lld, max |error| "
                        "%.3f ms",
                        thread, (long long)callbacks, (long long)windowTicks,
                        toMs(timer.period()), ratio,
                        (long long)stats.clampHits,
                        (long long)(fallbacks - windowStartFallbacks),
                        (long long)stats.lateSteps, (long long)stats.ignored,
                        toMs(stats.maxAbsError));
                }
                windowStart = now;
                windowTicks = 0;
                windowStartSequence = sequence;
                windowStartFallbacks = fallbacks;
            }
        }
        // EPIC CHANGE END

        // If we have received the same timestamp multiple times, it probably
        // means that the app has stopped sending them to us, which could
        // indicate that it's no longer running. If we detect that, we stop
        // until we see a fresh timestamp to avoid spinning forever in the
        // background.
        if (!timer.addTimestamp(timestamp)) {
            lock.lock();
            mCondition.wait(lock, [=]() {
                return !mIsRunning || (mLastTimestamp != timestamp);
            });
            timestamp = mLastTimestamp;
            delay = mSfToVsyncDelay;
            lock.unlock();
            timer.addTimestamp(timestamp);
        }

        if (!mIsRunning) break;

        timer.sleep(-workDuration);
        ++windowTicks;  // EPIC CHANGE
        {
            std::unique_lock<std::mutex> workLock(mWorkMutex);
            const auto now = std::chrono::steady_clock::now();
            if (now - mLastWorkRun > mRefreshPeriod / 2) {
                // Assume we got here first and there's work to do
                gamesdk::ScopedTrace trace("doWork");
                mWorkDuration.store(mDoWork(delay), std::memory_order_relaxed);
                mLastWorkRun = now;
            }
        }
        lock.lock();
    }
}

}  // namespace swappy
