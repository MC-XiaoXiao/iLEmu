// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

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
