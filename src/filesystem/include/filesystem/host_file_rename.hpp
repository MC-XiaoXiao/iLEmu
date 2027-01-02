// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "filesystem/hfs_metadata.hpp"
#include "foundation/host_resource_controller.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <system_error>

namespace ilemu {
struct HostFileRenameResult {
    std::error_code error;
    bool renamed { };
    bool directory { };
    std::optional<hfs::HostIdentity> replaced_identity;
};
class HostFileRenameRequest {
public:
    [[nodiscard]] std::optional<HostFileRenameResult> result() const;

private:
    friend class HostFileRenamer;
    HostFileRenameResult result_;
    std::atomic<bool> finished_ { false };
};
// A single bounded worker preserves submission order. It owns host paths only;
// guest state and completion effects remain on the emulation thread.
class HostFileRenamer {
public:
    ~HostFileRenamer();
    [[nodiscard]] std::shared_ptr<HostFileRenameRequest> rename(
        std::filesystem::path source, std::filesystem::path destination,
        std::function<void()> completion_wake = { });

private:
    HostResourceController worker_;
};
} // namespace ilemu
