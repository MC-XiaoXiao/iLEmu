/* SPDX-License-Identifier: GPL-3.0-or-later */
// Guest /dev/fsevents records and subscriptions (XNU 2050 bsd/sys/fsevents.h).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace ilemu {

struct KernelSharedState;

enum class FseventType : std::int32_t {
    CreateFile, Delete, StatChanged, Rename, ContentModified, Exchange,
    FinderInfoChanged, CreateDirectory, Chown, XattrModified, XattrRemoved,
};

struct FseventFileInfo {
    std::uint64_t inode {};
    std::uint32_t device {};
    std::uint32_t mode {};
    std::uint32_t uid {};
    std::uint32_t gid {};
};

struct FseventPath {
    std::string path;
    std::optional<FseventFileInfo> info;
};

struct FseventRecord {
    FseventType type {};
    std::uint32_t pid {};
    std::uint64_t timestamp {};
    FseventPath source;
    std::optional<FseventPath> destination;
};

class FseventSubscription;

// A sleeping read owns the reader reservation, but not the open description.
// Closing its last descriptor can therefore drain the sleeping read.
class FseventRead {
public:
    ~FseventRead();
    struct Result {
        bool complete {};
        std::uint32_t error {};
        std::uint32_t count {};
    };
    [[nodiscard]] Result read(std::size_t maximum,
        const std::function<bool(std::span<const std::byte>)>& copy);
private:
    friend class FseventSubscription;
    explicit FseventRead(std::weak_ptr<FseventSubscription> subscription);
    std::weak_ptr<FseventSubscription> subscription_;
    std::uint64_t observed_notification_ {};
    bool waiting_ {};
};

class FseventSubscription : public std::enable_shared_from_this<FseventSubscription> {
public:
    ~FseventSubscription();
    struct State {
        std::uint32_t pending {};
        std::uint64_t generation {};
        std::uint64_t current_id {};
        std::uint64_t write_generation {};
    };
    [[nodiscard]] State state() const;
    [[nodiscard]] std::shared_ptr<FseventRead> begin_read();
    void set_compact();
    void set_extended();
    void exclude_devices(std::vector<std::uint32_t> devices);
private:
    friend class Fsevents;
    friend class FseventRead;
    FseventSubscription(std::span<const std::byte> actions, std::size_t capacity,
        std::shared_ptr<std::atomic_uint64_t> generation);
    mutable std::mutex mutex_;
    std::array<std::int8_t, 11> actions_ {};
    std::size_t capacity_ {};
    std::deque<std::shared_ptr<const FseventRecord>> queue_;
    std::vector<std::uint32_t> excluded_devices_;
    std::shared_ptr<std::atomic_uint64_t> generation_;
    std::uint64_t queue_generation_ {1};
    std::uint64_t current_id_ {};
    std::uint64_t notification_generation_ {};
    bool dropped_ {};
    bool compact_ {};
    bool extended_ {};
    bool reading_ {};
};

class Fsevents {
public:
    [[nodiscard]] std::shared_ptr<FseventSubscription> subscribe(
        std::span<const std::byte> actions, std::int32_t queue_depth);
    [[nodiscard]] bool interested(FseventType type) const;
    void publish(FseventRecord event);
    [[nodiscard]] std::optional<std::uint64_t> next_deadline() const;
    bool service(std::uint64_t now);
    [[nodiscard]] std::uint64_t generation() const noexcept;
private:
    mutable std::mutex mutex_;
    std::vector<std::weak_ptr<FseventSubscription>> subscriptions_;
    std::deque<std::pair<std::weak_ptr<const FseventRecord>, unsigned>> records_;
    std::size_t retained_slots_ {};
    std::atomic_uint64_t delivery_deadline_ {};
    std::atomic_uint32_t interested_types_ {};
    std::shared_ptr<std::atomic_uint64_t> generation_ {
        std::make_shared<std::atomic_uint64_t>(1)};
};

// For asynchronous mutations: captures no CompatibilityKernel or host pointer.
// Paths are host paths beneath rootfs; metadata must be the Guest identity.
void publish_fsevent_record(KernelSharedState& state,
    const std::filesystem::path& rootfs, FseventType type, std::uint32_t pid,
    const std::filesystem::path& source,
    std::optional<std::filesystem::path> destination = {},
    std::optional<FseventFileInfo> source_info = {},
    std::optional<FseventFileInfo> destination_info = {});

} // namespace ilemu
