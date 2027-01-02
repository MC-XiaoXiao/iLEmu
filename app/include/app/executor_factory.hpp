/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "execution/factory.hpp"
#include <filesystem>
#include <string_view>

namespace ilemu {
// Empty selects the existing runtime backend; independent host allocation
// stays in the frontend, outside the emulated CPU and memory implementation.
execution::ExecutorFactory make_executor_factory(std::string_view backend,
    const std::filesystem::path& native_a32_runner = {});
}
