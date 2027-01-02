// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace ilemu {

struct ProcessImageRequest {
    std::string path;
    std::vector<std::string> arguments;
    std::vector<std::string> environment;
    std::filesystem::path working_directory = "/";
};

} // namespace ilemu
