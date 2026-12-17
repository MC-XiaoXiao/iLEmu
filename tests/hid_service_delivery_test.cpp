// SPDX-License-Identifier: MPL-2.0

#include "hid_service_delivery.hpp"

#include <stdexcept>
#include <string_view>
#include <unordered_set>

namespace {
struct Firmware {
    std::unordered_set<std::string_view> symbols {
        "__IOHIDServiceCopyDispatchQueue", "___IOHIDServiceEventCallback",
        "_CFArrayCreate", "_CFArrayGetValueAtIndex", "_kCFTypeArrayCallBacks",
        "_dispatch_async_f", "_dispatch_release"
    };

    bool symbol_address(std::string_view name) const
    {
        return symbols.contains(name);
    }

    void expect_queue(bool expected) const
    {
        if (ilemu::HidServiceDelivery::available(*this) != expected)
            throw std::runtime_error("unexpected HID service queue selection");
    }
};
} // namespace

int main()
{
    Firmware firmware;
    firmware.expect_queue(true); // Legacy service callback.
    firmware.symbols.emplace("__IOHIDEventSystemDispatchEvent");
    firmware.expect_queue(false); // iOS 7 has no service-level dispatcher.
    firmware.symbols.emplace("__IOHIDServiceDispatchEvent");
    firmware.expect_queue(true);
    firmware.symbols.erase("___IOHIDServiceEventCallback");
    firmware.expect_queue(true);
    for (const auto required : { "__IOHIDServiceCopyDispatchQueue",
             "__IOHIDServiceDispatchEvent", "_CFArrayCreate",
             "_CFArrayGetValueAtIndex", "_kCFTypeArrayCallBacks",
             "_dispatch_async_f", "_dispatch_release" }) {
        auto incomplete = firmware;
        incomplete.symbols.erase(required);
        incomplete.expect_queue(false);
    }
}
