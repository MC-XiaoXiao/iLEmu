/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "app/executor_factory.hpp"
#include "arm64/executor.hpp"
#include "arm64/shared_compilation_cache.hpp"
#include "arm_interpreter/interpreter.hpp"
#include "host_execution/code_memory.hpp"
#include "native_a32/executor.hpp"
#include <cstdlib>
#include <stdexcept>

namespace ilemu {
execution::ExecutorFactory make_executor_factory(std::string_view backend,
    const std::filesystem::path& native_a32_runner)
{
    if (backend == "dynarmic")
        return { };
    if (backend == "interpreter")
        return { [](std::size_t) {
            return std::make_unique<execution::ArmInterpreter>();
        }, { } };
    if (backend == "native-a32") {
        if (!execution::NativeA32Executor::available())
            throw std::runtime_error(
                "native-a32 requires a little-endian AArch64 Linux or Android host");
        auto path = native_a32_runner;
        if (path.empty()) {
            if (const char* configured = std::getenv("ILEMU_NATIVE_A32_RUNNER"))
                path = configured;
        }
        if (path.empty())
            throw std::runtime_error(
                "native-a32 requires the AArch32 runner executable; set ILEMU_NATIVE_A32_RUNNER");
        path = std::filesystem::absolute(path);
        return execution::NativeA32Executor::make_factory(std::move(path));
    }
    if (backend == "arm64") {
        if (!execution::Arm64Executor::available())
            throw std::runtime_error("ARM64 executor requires an AArch64 host");
        std::shared_ptr<execution::CodeAllocator> allocator =
            host::make_code_allocator();
        auto shared = std::make_shared<execution::SharedCompilationCache>(allocator);
        return { [allocator = std::move(allocator), shared](std::size_t bytes) {
            return std::make_unique<execution::Arm64Executor>(
                *allocator, bytes, shared);
        }, { execution::NativeCacheLayout::Storage::Local,
            execution::Arm64Executor::minimum_cache_bytes }, std::move(shared) };
    }
    throw std::invalid_argument(
        "--executor must be dynarmic, interpreter, arm64 or native-a32");
}
}
