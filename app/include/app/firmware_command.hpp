// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string>
#include <vector>
namespace ilemu {
class Output;
void firmware_storage_command(
    const std::vector<std::string>& arguments, Output& output);
}
