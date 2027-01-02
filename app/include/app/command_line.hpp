// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

namespace ilemu {

class SessionHost;

// Shared command syntax for desktop and embedded frontends. The caller owns
// the host services and runs one command at a time.
int run_command_line(int argc, char** argv, SessionHost& host);

} // namespace ilemu
