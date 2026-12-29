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

#include <cstdint>

namespace aidl::google::hardware::power::impl::pixel {

/*
 * Lets a device act on power hints with code of its own, next to powerhint.json.
 *
 * The device names a shared library that defines getPowerPolicy() in the Soong
 * config variable power_libperfmgr.policy_lib. It is linked into this service.
 */
class PowerPolicy {
  public:
    virtual ~PowerPolicy() = default;

    // Called once, after the Power HAL is registered and before it serves calls.
    // The library may register further services here.
    virtual void start() = 0;
    // Called for every mode, before it is handled.
    virtual void onModeChanged(::aidl::android::hardware::power::Mode type, bool enabled) = 0;
    // Returns true if the policy handles this INTERACTION boost instead.
    virtual bool onInteraction(int32_t durationMs) = 0;
    virtual void dump(int fd) = 0;
};

// Returns nullptr if the device has no policy.
PowerPolicy *getPowerPolicy();

}  // namespace aidl::google::hardware::power::impl::pixel
