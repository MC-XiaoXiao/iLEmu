// SPDX-License-Identifier: GPL-3.0-or-later
#include "android_battery.hpp"
#include "android_host.hpp"
#include "debug/control_channel.hpp"
#include <algorithm>
#include <jni.h>
#include <utility>

namespace ilemu {
std::shared_ptr<BatteryInput> android_battery()
{
    static auto input = std::make_shared<BatteryInput>();
    return input;
}
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostBattery_update(
    JNIEnv*, jobject, jint percent, jboolean externalConnected,
    jboolean externalChargeCapable, jboolean isCharging, jboolean fullyCharged)
{
    ilemu::BatteryStatus status;
    status.current_capacity =
        static_cast<std::uint32_t>(std::clamp(percent, 0, 100));
    status.external_connected = externalConnected;
    status.external_charge_capable = externalChargeCapable;
    status.is_charging = isCharging;
    status.fully_charged = fullyCharged;
    if (ilemu::android_battery()->publish(status)) {
        ilemu::LiveControlCommand command;
        command.kind = ilemu::LiveControlCommandKind::BatterySync;
        ilemu::post_android_control(std::move(command));
    }
}

extern "C" JNIEXPORT void JNICALL Java_com_xxiao_ilemu_HostBattery_clear(
    JNIEnv*, jobject)
{
    ilemu::android_battery()->reset();
}
