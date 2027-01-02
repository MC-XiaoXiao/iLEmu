// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

namespace ilemu {

class AddressSpace64;
class DarwinVersion;
struct DeviceModel;

void initialize_arm64_commpage(
    AddressSpace64& memory, const DeviceModel& device, DarwinVersion version);

} // namespace ilemu
