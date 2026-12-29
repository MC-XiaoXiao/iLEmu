// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Maintain the session executable catalog and background generation
// updates.

#pragma once

#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "foundation/executable_catalog.hpp"
#include "foundation/host_file_watcher.hpp"
#include "foundation/host_resource_controller.hpp"

namespace ilemu {
class CompatibilityKernel;
class Output;
}

namespace ilemu::runtime_detail {

constexpr bool use_session_catalog(bool native_a32, bool explicit_catalog)
{
    return !native_a32 || explicit_catalog;
}

// Owns the session's stable catalog object. Loaders can register mappings in
// it; a completed refresh replaces its contents only at the runtime poll point.
class SessionCatalog {
public:
    enum class Population { FullTree, OnDemand };

    SessionCatalog(std::filesystem::path rootfs,
        ArmArchitectureVersion architecture, std::string manifest,
        Output& output, Population population = Population::FullTree);
    SessionCatalog(const SessionCatalog&) = delete;
    SessionCatalog& operator=(const SessionCatalog&) = delete;
    [[nodiscard]] bool available() const { return loaded_; }
    [[nodiscard]] ExecutableCatalog* index()
    {
        return loaded_ ? &entries_ : nullptr;
    }
    [[nodiscard]] std::size_t resident_bytes_estimate() const
    {
        return entries_.resident_bytes_estimate();
    }
    void save() const;

private:
    friend class CatalogMaintenance;
    std::filesystem::path rootfs_;
    std::string manifest_;
    Output& output_;
    ExecutableCatalog entries_;
    bool loaded_ { };
    // Runtime discovery is partial. Only a loaded manifest or a completed full
    // scan may be published for later catalog/preparation consumers.
    bool manifest_complete_ { };
};

// Bounded file observation and asynchronous catalog refresh. Worker captures
// own their snapshots and completion state, never this object or a kernel.
class CatalogMaintenance {
public:
    CatalogMaintenance(SessionCatalog& catalog,
        ArmArchitectureVersion architecture,
        HostResourceController& host_resources);
    CatalogMaintenance(const CatalogMaintenance&) = delete;
    CatalogMaintenance& operator=(const CatalogMaintenance&) = delete;

    enum class PollMode { Boundary, Quiet, Interactive, Drain };
    void poll(CompatibilityKernel& kernel, bool idle,
        PollMode mode = PollMode::Boundary);
    void publish_stable(CompatibilityKernel& kernel);
    void report_watch_stats() const;
    void report_refresh_stats() const;

private:
    struct Completion {
        std::uint64_t base_revision { };
        std::vector<std::filesystem::path> paths;
        std::map<std::filesystem::path, ExecutableCatalogKnownIdentity>
            known_identities;
        std::shared_ptr<ExecutableCatalog> catalog;
        ExecutableCatalogScanSummary summary;
        std::filesystem::path staged_manifest;
        bool manifest_staged { };
        std::string error;
    };
    struct SharedState {
        std::mutex mutex;
        std::optional<Completion> completion;
    };

    void queue_path(const std::filesystem::path& path,
        std::optional<ExecutableCatalogKnownIdentity> known_identity =
            std::nullopt);
    void accept_completion();
    [[nodiscard]] bool collect_mutations(CompatibilityKernel& kernel);
    void schedule();

    SessionCatalog& catalog_;
    ArmArchitectureVersion architecture_;
    HostResourceController& host_resources_;
    Output& output_;
    std::error_code root_error_;
    std::filesystem::path root_;
    HostFileWatcher watcher_;
    bool registration_reported_ { };
    bool refresh_pending_ { };
    bool structural_pending_ { };
    std::optional<HostResourceController::Clock::time_point> refresh_deadline_;
    std::set<std::filesystem::path> refresh_paths_;
    std::map<std::filesystem::path, ExecutableCatalogKnownIdentity>
        refresh_identities_;
    std::shared_ptr<SharedState> state_ { std::make_shared<SharedState>() };
    std::shared_ptr<HostWorkToken> task_;
    HostResourceController::Clock::time_point next_submission_ { };
    std::uint64_t refresh_events_ { };
    std::uint64_t refresh_count_ { };
    std::uint64_t sequence_ { };
    std::uint64_t scheduled_ { };
    std::uint64_t rejected_ { };
    std::uint64_t stale_ { };
};

} // namespace ilemu::runtime_detail
