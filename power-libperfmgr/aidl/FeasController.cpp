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

#define ATRACE_TAG (ATRACE_TAG_POWER | ATRACE_TAG_HAL)
#define LOG_TAG "powerhal-libperfmgr"

#include "FeasController.h"

#include <android-base/file.h>
#include <android-base/logging.h>
#include <android-base/properties.h>
#include <android-base/stringprintf.h>
#include <json/json.h>
#include <perfmgr/HintManager.h>
#include <utils/Trace.h>

#if defined(__BIONIC__)
#include <sys/system_properties.h>
#endif

#include <algorithm>
#include <cerrno>
#include <sstream>

namespace aidl::google::hardware::power::impl::pixel {
namespace {
using ::aidl::android::hardware::power::Mode;
using namespace std::chrono_literals;
constexpr char kSeqProp[] = "vendor.powerhal.feas.seq";
constexpr char kEnableProp[] = "persist.vendor.feas.enable";

bool Write(const char *node, int value) {
    if (::android::base::WriteStringToFile(std::to_string(value),
                                            std::string("/sys/kernel/feas/") + node)) return true;
    if (errno != EAGAIN) PLOG(WARNING) << "FEAS: " << node;
    return false;
}

bool ReadOptionalUInt(const Json::Value &root, const char *key, uint32_t minVal,
                      uint32_t maxVal, uint32_t *out) {
    if (!root.isMember(key)) return true;
    if (!root[key].isUInt()) return false;
    const uint32_t val = root[key].asUInt();
    if (val < minVal || val > maxVal) return false;
    *out = val;
    return true;
}
}  // namespace

FeasController *FeasController::GetInstance() {
    static FeasController instance;
    return &instance;
}

void FeasController::Init() {
    std::lock_guard lock(mMutex);
    std::string text;
    if (!::android::base::ReadFileToString("/vendor/etc/feas.json", &text)) return;
    Json::Value root;
    std::istringstream stream(text);
    std::string error;
    if (!Json::parseFromStream(Json::CharReaderBuilder{}, stream, &root, &error) ||
        !root.isObject() || !root["BudgetPct"].isObject()) {
        LOG(ERROR) << "Invalid FEAS configuration: " << error;
        return;
    }
    const auto &budget = root["BudgetPct"];
    for (auto key : {"Standard", "Performance", "Battery"}) {
        if (!budget[key].isUInt() || budget[key].asUInt() < 30 ||
            budget[key].asUInt() > 95) {
            LOG(ERROR) << "Invalid FEAS budget: " << key;
            return;
        }
    }
    if (!root["MaxFps"].isUInt() || root["MaxFps"].asUInt() < 30 ||
        root["MaxFps"].asUInt() > 144) {
        LOG(ERROR) << "Invalid FEAS MaxFps";
        return;
    }
    // These depend on the SoC, so there is no default that fits every device.
    for (auto key : {"BigMinKhz", "TouchPrimeMinKhz"}) {
        if (!root[key].isUInt() || root[key].asUInt() < 100000 ||
            root[key].asUInt() > 10000000) {
            LOG(ERROR) << "Invalid FEAS frequency: " << key;
            return;
        }
    }

    Profiles p{};
    p.standard = budget["Standard"].asUInt();
    p.performance = budget["Performance"].asUInt();
    p.battery = budget["Battery"].asUInt();
    p.maxFps = root["MaxFps"].asUInt();
    p.bigMinKhz = root["BigMinKhz"].asUInt();
    p.touchPrimeMinKhz = root["TouchPrimeMinKhz"].asUInt();

    if (!ReadOptionalUInt(root, "LatePct", 25, 150, &p.latePct) ||
        !ReadOptionalUInt(root, "RescueHoldMs", 1, 20, &p.rescueHoldMs) ||
        !ReadOptionalUInt(root, "TouchBoostMs", 0, 500, &p.touchBoostMs)) {
        LOG(ERROR) << "Invalid FEAS optional policy parameter in feas.json";
        return;
    }

    mProfiles = p;
    // Apps remember the epochs they were denied in, so a restarted HAL must not
    // reuse one. The property reads 0 between sessions; uptime keeps growing.
    const auto uptime = std::chrono::duration_cast<std::chrono::seconds>(
            Clock::now().time_since_epoch());
    mNextSeq = std::max<uint32_t>(static_cast<uint32_t>(uptime.count()),
                                  ::android::base::GetUintProperty<uint32_t>(kSeqProp, 0U)) + 1U;
    mSupported = true;
    ApplyStaticTunablesLocked();
    DisableLocked();
    mWorker = std::thread(&FeasController::WaitForDeadline, this);
#if defined(__BIONIC__)
    if (this == GetInstance()) {
        std::thread(&FeasController::WatchEnableProp, this).detach();
    }
#endif
}

FeasController::~FeasController() {
    {
        std::lock_guard lock(mMutex);
        mStopping = true;
        mChanged.notify_one();
    }
    if (mWorker.joinable()) mWorker.join();
}

std::optional<FeasController::Config> FeasController::Resolve(
        const Session &game, const PowerState &state, const Profiles &profiles,
        Clock::time_point now) {
    if (game.uid <= 0 || !state.interactive || state.inactive || state.fixed ||
        now < state.launch || now < state.loading) return std::nullopt;
    const auto budget = state.lowPower || game.gameMode == 3 ? profiles.battery :
                        game.gameMode == 2 ? profiles.performance : profiles.standard;
    return Config{game.uid, game.targetFps, budget,
                  state.lowPower ? std::min(60U, profiles.maxFps) : profiles.maxFps};
}

void FeasController::ApplyStaticTunablesLocked() {
    Write("big_min_khz", static_cast<int>(mProfiles.bigMinKhz));
    Write("late_pct", static_cast<int>(mProfiles.latePct));
    Write("rescue_hold_ms", static_cast<int>(mProfiles.rescueHoldMs));
    Write("touch_prime_min_khz", static_cast<int>(mProfiles.touchPrimeMinKhz));
    Write("touch_boost_ms", static_cast<int>(mProfiles.touchBoostMs));
}

bool FeasController::DisableLocked() {
    // Revoke producer epoch gate first. Always try kernel teardown operations.
    bool ok = ::android::base::SetProperty(kSeqProp, "0");
    ok &= Write("enable", 0);
    ok &= Write("active_uid", 0);
    mDirty = !ok;
    mApplied.reset();
    mAppliedSeq = 0U;
    return ok;
}

void FeasController::ReconcileLocked() {
    if (!mSupported) return;
    auto desired = Resolve(mSession, mState, mProfiles, Clock::now());
    if (!::android::base::GetBoolProperty(kEnableProp, false)) desired.reset();
    if (!mDirty && desired == mApplied) return;
    if (mDirty || !desired || (mApplied && mApplied->uid != desired->uid)) {
        if (!DisableLocked() || !desired) return;
    }
    const auto &c = *desired;
    if (!mApplied) {
        ApplyStaticTunablesLocked();
    }
    if (!Write("mode_budget_pct", static_cast<int>(c.budget)) ||
        !Write("max_fps", static_cast<int>(c.maxFps)) ||
        !Write("target_fps", c.targetFps)) {
        DisableLocked();
        return;
    }
    if (!mApplied) {
        uint32_t seq = mNextSeq++;
        if (mNextSeq == 0U) mNextSeq = 1U;
        if (!Write("active_uid", c.uid) || !Write("enable", 1) ||
            !::android::base::SetProperty(kSeqProp, std::to_string(seq))) {
            DisableLocked();
            return;
        }
        mAppliedSeq = seq;
    }
    mApplied = c;
}

void FeasController::SetSession(Session game) {
    std::lock_guard lock(mMutex);
    if (mApplied && ::android::base::GetUintProperty<uint32_t>(kSeqProp, 0U) != mAppliedSeq) {
        mDirty = true;
    }
    if (mSession.uid && mSession.uid != game.uid) mState.loading = {};
    mSession = game;
    ReconcileLocked();
    mChanged.notify_one();
}

void FeasController::OnPowerMode(Mode mode, bool enabled) {
    std::lock_guard lock(mMutex);
    if (!mSupported) return;
    switch (mode) {
        case Mode::LAUNCH:
            mState.launch = enabled ? Clock::now() + 5500ms : Clock::time_point{};
            break;
        case Mode::GAME_LOADING:
            mState.loading = enabled ? Clock::now() + 10500ms : Clock::time_point{};
            break;
        case Mode::FIXED_PERFORMANCE: mState.fixed = enabled; break;
        case Mode::LOW_POWER: mState.lowPower = enabled; break;
        case Mode::DISPLAY_INACTIVE: mState.inactive = enabled; break;
        case Mode::INTERACTIVE: mState.interactive = enabled; break;
        default: return;
    }
    ReconcileLocked();
    mChanged.notify_one();
}

void FeasController::WaitForDeadline() {
    std::unique_lock lock(mMutex);
    while (!mStopping) {
        auto deadline = Clock::time_point::max();
        for (auto hold : {mState.launch, mState.loading}) {
            if (hold != Clock::time_point{}) deadline = std::min(deadline, hold);
        }
        if (deadline == Clock::time_point::max()) {
            mChanged.wait(lock);
        } else {
            mChanged.wait_until(lock, deadline);
            auto now = Clock::now();
            bool expired = false;
            if (mState.launch != Clock::time_point{} && mState.launch <= now) {
                mState.launch = {};
                expired = true;
            }
            if (mState.loading != Clock::time_point{} && mState.loading <= now) {
                mState.loading = {};
                expired = true;
            }
            if (expired) ReconcileLocked();
        }
    }
}

void FeasController::WatchEnableProp() {
#if defined(__BIONIC__)
    const prop_info *pi = __system_property_find(kEnableProp);
    uint32_t areaSerial = __system_property_area_serial();
    while (pi == nullptr) {
        uint32_t nextArea = areaSerial;
        __system_property_wait(nullptr, areaSerial, &nextArea, nullptr);
        areaSerial = nextArea;
        pi = __system_property_find(kEnableProp);
    }

    uint32_t serial = __system_property_serial(pi);
    while (true) {
        uint32_t nextSerial = serial;
        __system_property_wait(pi, serial, &nextSerial, nullptr);
        serial = nextSerial;

        std::lock_guard lock(mMutex);
        if (mStopping) return;
        ReconcileLocked();
    }
#endif
}

bool FeasController::NotifyTouchBoost(int32_t durationMs) {
    std::lock_guard lock(mMutex);
    if (!mApplied) return false;

    int target = 1;
    if (durationMs < 0) {
        target = 0;
    } else if (durationMs > 0) {
        target = std::clamp<int>(durationMs, 40, 500);
    }

    if (!Write("touch_boost", target)) return false;
    ATRACE_NAME("FEAS:TouchBoost");
    ::android::perfmgr::HintManager::GetInstance()->EndHint("INTERACTION");
    return true;
}

void FeasController::DumpToFd(int fd) {
    std::string out;
    {
        std::lock_guard lock(mMutex);
        if (!mSupported) return;
        out = ::android::base::StringPrintf(
                "\nFEAS: uid=%d mode=%d fps=%d armed=%d seq=%u dirty=%d budget=%u maxFps=%u bigMinKhz=%u\n",
                mSession.uid, mSession.gameMode, mSession.targetFps, mApplied.has_value(),
                mAppliedSeq, mDirty, mApplied ? mApplied->budget : 0,
                mApplied ? mApplied->maxFps : 0, mProfiles.bigMinKhz);
    }
    std::string status;
    ::android::base::ReadFileToString("/sys/kernel/feas/status", &status);
    ::android::base::WriteStringToFd(out + status, fd);
}
}  // namespace aidl::google::hardware::power::impl::pixel
