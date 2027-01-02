/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include "foundation/host_resource_controller.hpp"
#include "foundation/process_loader.hpp"

#include <functional>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace ilemu {

// The loader consumes the worker's resolved path. Interpreter and dyld
// paths are separate guest lookups, always rooted in the same volume.
[[nodiscard]] PreparedProcessImage prepare_resolved_process_image(
    const std::filesystem::path& rootfs, ArmArchitectureVersion architecture,
    ExecutableCatalog* catalog, std::string guest, std::filesystem::path host,
    std::vector<std::string> arguments);

// A script is not a Mach-O. Retain its directive from the parser's first
// descriptor read so interpreter selection cannot race a pathname reopen.
struct InterpreterScript : std::runtime_error {
    static constexpr std::size_t maximum_line = 256;
    explicit InterpreterScript(std::string line)
        : std::runtime_error { "expected a Mach-O, found an interpreter script" }
        , prefix { std::move(line) } {}
    std::string prefix;
};

class ProcessImagePreparation {
public:
    [[nodiscard]] bool ready() const noexcept
    {
        return ready_.load(std::memory_order_acquire);
    }
    // Register before parking. A completion preceding registration is
    // already visible to the first readiness scan.
    void watch(std::function<void()> notify);
    [[nodiscard]] std::uint32_t error() const noexcept { return error_; }
    [[nodiscard]] PreparedProcessImage take_image()
    {
        image_->preparation_admission = std::move(admission_);
        return std::move(*image_);
    }

private:
    friend class HostProcessImagePreparer;
    std::shared_ptr<void> admission_;
    std::optional<PreparedProcessImage> image_;
    std::uint32_t error_ { };
    std::atomic<bool> ready_ { };
    std::mutex mutex_;
    std::function<void()> notify_;
};

// Only host path lookup, immutable reads and parsing run here. The kernel
// retains guest inputs and commits process/VM/scheduler effects after ready().
class HostProcessImagePreparer {
public:
    HostProcessImagePreparer(std::filesystem::path rootfs,
        ArmArchitectureVersion architecture, ExecutableCatalog* catalog = nullptr,
        std::function<void()> wake = {}, bool reliable = false);
    ~HostProcessImagePreparer();
    [[nodiscard]] bool has_reliable_completion_wake() const noexcept { return reliable_; }
    [[nodiscard]] std::shared_ptr<ProcessImagePreparation> prepare(
        std::string path, std::filesystem::path working_directory,
        std::vector<std::string> arguments);

private:
    struct Admission;
    std::filesystem::path rootfs_;
    ArmArchitectureVersion architecture_;
    ExecutableCatalog* catalog_;
    std::shared_ptr<std::atomic<std::size_t>> admitted_ {
        std::make_shared<std::atomic<std::size_t>>() };
    std::function<void()> wake_;
    bool reliable_;
    HostResourceController worker_;
};
} // namespace ilemu
