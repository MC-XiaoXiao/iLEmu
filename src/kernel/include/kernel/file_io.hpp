// This Source Code Form is subject to the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "filesystem/bsd_file_lock.hpp"
#include "foundation/host_file_io.hpp"
#include "foundation/host_file_sync.hpp"
#include "foundation/shared_file_writeback.hpp"
#include "kernel/guest_read_buffer.hpp"
#include "kernel/open_file_offset.hpp"
#include <deque>
#include <filesystem>
#include <functional>

namespace ilemu {
struct FileIoOperation {
    enum class Kind { Read, Write, Synchronize, MappingSync, HostCall };
    Kind kind;
    std::uint32_t owner;
    std::uint32_t descriptor;
    std::uint64_t description_identifier { };
    std::shared_ptr<bsd::RegularFileOpenDescription> description;
    std::filesystem::path path;
    OpenFileOffset cursor;
    std::shared_ptr<const GuestFileIoState> mapping_identity;
    std::uint64_t writeback_revision { };
    std::optional<std::uint64_t> position;
    bool append { false };
    std::uint32_t address { };
    std::vector<GuestReadVector> vectors;
    std::vector<std::byte> input;
    std::size_t size { };
    std::shared_ptr<HostFileIoRequest> request;
    std::shared_ptr<HostFileSyncRequest> sync_request;
    std::shared_ptr<FileWritebackRequest> mapping_sync;
    std::shared_ptr<HostWorkToken> host_work;
    std::function<void()> host_call;
    // Return false after installing the next host_call to retain the same
    // FIFO slot across a host/kernel/host operation. Only terminal completion
    // may publish a result or wake its guest continuation.
    std::function<bool(FileIoOperation&, AddressSpace*)> host_complete;
    std::uint32_t notification_signal { };
    std::int32_t result { -1 };
    std::uint32_t error { };
    bool synchronous { true };
    bool abandoned { false };
    bool cancelled { false };
    bool committed { false };
    std::function<std::uint32_t(std::uint64_t, std::size_t)> admit_write;
    std::function<void()> finish_write;
    [[nodiscard]] bool ready() const;
};

// Accessed only during serialized kernel dispatch/completion. Slots include
// host execution AND kernel commit, bounding all in-flight payload storage.
// FIFO commit also orders append EOF selection and shared dup/fork cursors.
class FileIoQueue {
public:
    [[nodiscard]] bool admits(std::size_t size) const;
    void push(std::shared_ptr<FileIoOperation> operation);
    // Serialized callers can separate the FIFO mutation from worker start.
    void stage(std::shared_ptr<FileIoOperation> operation);
    void retire_front();
    [[nodiscard]] std::shared_ptr<FileIoOperation> front() const;
    [[nodiscard]] bool empty() const
    {
        return operations_.empty() && admissions_.empty();
    }
    [[nodiscard]] bool can_submit(std::size_t size) const
    {
        return admissions_.empty() && admits(size);
    }
    void wait(std::shared_ptr<FileIoOperation> operation)
    {
        admissions_.push_back(std::move(operation));
    }
    [[nodiscard]] std::shared_ptr<FileIoOperation> admission() const;
    void retire_admission() { admissions_.pop_front(); }
    // Admissions carry no issued host work and can be freed on image exit.
    void prune_abandoned_admissions()
    {
        std::erase_if(admissions_,
            [](const auto& operation) { return operation->abandoned; });
    }
    void pop();
    void abandon(std::uint32_t owner);
    void abandon(std::uint32_t owner,
        const std::function<bool(const FileIoOperation&)>& matches)
    {
        for (const auto* list : { &operations_, &admissions_ }) {
            for (const auto& operation : *list) {
                if (operation->owner != owner || !matches(*operation))
                    continue;
                operation->abandoned = true;
                if (!operation->request && !operation->sync_request &&
                    !operation->host_work)
                    operation->cancelled = true;
            }
        }
    }
    void repeat_write(FileIoOperation& operation);
    void cancel(const std::shared_ptr<FileIoOperation>& operation);
    [[nodiscard]] bool owns(std::uint32_t owner) const;
    void set_shared_file_writer(std::shared_ptr<HostSharedFileWriter> writer)
    {
        shared_file_writer_ = std::move(writer);
    }
    void start_ready();

private:
    void start();
    static constexpr std::size_t maximum_operations = 64;
    static constexpr std::size_t maximum_bytes = 64U * 1024U * 1024U;
    std::size_t bytes_ { };
    std::deque<std::shared_ptr<FileIoOperation>> operations_;
    std::deque<std::shared_ptr<FileIoOperation>> admissions_;
    std::unique_ptr<HostFileIo> io_;
    std::unique_ptr<HostFileSynchronizer> synchronizer_;
    std::unique_ptr<HostResourceController> metadata_worker_;
    std::shared_ptr<HostSharedFileWriter> shared_file_writer_;
};
} // namespace ilemu
