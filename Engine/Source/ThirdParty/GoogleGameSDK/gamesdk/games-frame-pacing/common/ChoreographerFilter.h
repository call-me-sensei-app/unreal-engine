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

#pragma once

#include <atomic>  // EPIC CHANGE
#include <condition_variable>
#include <mutex>
#include <optional>
#include <vector>

#include "Settings.h"
#include "Thread.h"

namespace swappy {

class ChoreographerFilter {
   public:
    using Worker = std::function<std::chrono::nanoseconds(
        std::optional<std::chrono::nanoseconds>)>;

    explicit ChoreographerFilter(std::chrono::nanoseconds refreshPeriod,
                                 std::chrono::nanoseconds appToSfDelay,
                                 Worker doWork);
    ~ChoreographerFilter();

    void onChoreographer(
        std::optional<std::chrono::nanoseconds> sfToVsyncDelay,
        std::optional<std::chrono::steady_clock::time_point> vsyncTime);

    // EPIC CHANGE BEGIN: filter switches (Swappy_setFilter*).
    // Process-wide and read by the running filter threads, so they can be set
    // from any thread, before or after init.
    static void setUseVsyncTime(bool enabled);
    static void setPeriodClamp(bool enabled);
    static void setLogging(bool enabled);
    // EPIC CHANGE END

   private:
    void launchThreadsLocked();
    void terminateThreadsLocked();

    void onSettingsChanged();

    void threadMain(bool useAffinity, int32_t thread);

    std::mutex mThreadPoolMutex;
    bool mUseAffinity = true;
    std::vector<Thread> mThreadPool;

    std::mutex mMutex;
    std::condition_variable mCondition;
    // Workers also read the stop flag outside the callback lock.
    std::atomic<bool> mIsRunning{true};
    int64_t mSequenceNumber = 0;
    std::chrono::steady_clock::time_point mLastTimestamp;
    std::optional<std::chrono::nanoseconds> mSfToVsyncDelay;
    // EPIC CHANGE BEGIN: diagnostics, guarded by mMutex and
    // reset each time the threads launch
    int64_t mFallbackCount = 0;
    bool mLoggedFirstCallback = false;
    bool mLoggedFirstFallback = false;
    // EPIC CHANGE END

    std::mutex mWorkMutex;
    std::chrono::steady_clock::time_point mLastWorkRun;
    // The next sleep may be scheduled by the other worker.
    std::atomic<std::chrono::nanoseconds> mWorkDuration{std::chrono::nanoseconds{0}};

    std::chrono::nanoseconds mRefreshPeriod;
    std::chrono::nanoseconds mAppToSfDelay;
    const Worker mDoWork;
};

}  // namespace swappy
