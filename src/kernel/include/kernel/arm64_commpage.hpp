// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace ilemu {

class AddressSpace64;
class DarwinVersion;
struct DeviceModel;

void initialize_arm64_commpage(
    AddressSpace64& memory, const DeviceModel& device, DarwinVersion version);

} // namespace ilemu
