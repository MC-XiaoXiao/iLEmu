// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

namespace ilemu {

struct BootOptions;
struct DarwinConfiguration;
class Output;
class SessionHost;

namespace runtime_detail {

    void run_arm64_session(const BootOptions& options,
        const DarwinConfiguration& configuration, SessionHost& host,
        Output& output);

} // namespace runtime_detail
} // namespace ilemu
