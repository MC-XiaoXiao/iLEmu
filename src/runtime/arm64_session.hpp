// SPDX-License-Identifier: GPL-3.0-or-later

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
