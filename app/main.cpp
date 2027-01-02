// SPDX-License-Identifier: GPL-3.0-or-later

#include "app/command_line.hpp"
#include "app/desktop_host.hpp"

int main(int argc, char** argv)
{
    ilemu::DesktopHost host;
    return ilemu::run_command_line(argc, argv, host);
}
