/*
 * Copyright (C) 2026 zclkkk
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

#include <aidl/android/hardware/power/Mode.h>
#include <aidl/vendor/lineage/framepolicy/GameSession.h>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <optional>
#include <thread>

namespace aidl::google::hardware::power::impl::pixel {

class FeasController {
  public:
    using Session = ::aidl::vendor::lineage::framepolicy::GameSession;
    static FeasController *GetInstance();
    void Init();
    void SetSession(Session session);
    void OnPowerMode(::aidl::android::hardware::power::Mode type, bool enabled);
    bool NotifyTouchBoost(int32_t durationMs);
    void DumpToFd(int fd);

  private:
    using Clock = std::chrono::steady_clock;
    struct PowerState {
        bool interactive = true, inactive = false, fixed = false, lowPower = false;
        Clock::time_point launch{}, loading{};
    };
    struct Profiles {
        // Share of a frame, in percent, any game thread may be running.
        uint32_t standard = 77, performance = 70, battery = 82, maxFps = 120;
        // Lowest ceiling allowed on Big, where it needs least energy per unit of work.
        uint32_t bigMinKhz = 0;
        // Lateness that counts as a missed refresh, in percent of a refresh.
        uint32_t latePct = 50;
        uint32_t rescueHoldMs = 4;
        // Lowest ceiling allowed on Prime right after a touch.
        uint32_t touchPrimeMinKhz = 0;
        uint32_t touchBoostMs = 120;
    };
    struct Config {
        int32_t uid, targetFps;
        uint32_t budget, maxFps;
        bool operator==(const Config &) const = default;
    };

    FeasController() = default;
    ~FeasController();
    static std::optional<Config> Resolve(const Session &, const PowerState &, const Profiles &,
                                         Clock::time_point now);
    void ApplyStaticTunablesLocked();
    void ReconcileLocked();
    bool DisableLocked();
    void WaitForDeadline();
    void WatchEnableProp();

    std::mutex mMutex;
    std::condition_variable mChanged;
    std::thread mWorker;
    bool mStopping = false;
    bool mSupported = false;
    bool mDirty = true;
    uint32_t mNextSeq = 1U;
    uint32_t mAppliedSeq = 0U;
    Session mSession{};
    PowerState mState;
    Profiles mProfiles{};
    std::optional<Config> mApplied;
};

}  // namespace aidl::google::hardware::power::impl::pixel
