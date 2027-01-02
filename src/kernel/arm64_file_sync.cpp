// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel/arm64_file_sync.hpp"
#include "foundation/darwin_errno.hpp"

#include <atomic>
#include <condition_variable>
#include <limits>
#include <mutex>
#include <new>
#include <system_error>
#include <utility>

namespace ilemu {
namespace {
    constexpr auto unfinished = std::numeric_limits<std::uint32_t>::max();
}

struct Arm64FileSync::Publication {
    std::mutex mutex;
    std::condition_variable changed;
    std::atomic_uint64_t generation { };
    std::function<void()> wake;

    void publish(std::atomic_uint32_t& result, std::uint32_t error)
    {
        {
            const std::lock_guard lock { mutex };
            result.store(error, std::memory_order_release);
            generation.fetch_add(1, std::memory_order_release);
            if (wake)
                wake();
        }
        changed.notify_all();
    }
};

struct Arm64FileSync::Operation : FileIoOperation {
    std::uint32_t slot;
    std::shared_ptr<std::atomic_uint32_t> completion;
};

Arm64FileSync::~Arm64FileSync()
{
    set_wake({ });
    // On orderly session shutdown finish requests still owned by the guest.
    // Image/thread abandonment has already canceled their unissued requests.
    while (pending()) {
        start_front();
        if (const auto front = queue_.front(); front && front->host_work)
            front->host_work->wait_finished();
        static_cast<void>(take_completion());
    }
}

bool Arm64FileSync::submit(std::uint32_t pid, std::uint32_t slot,
    std::shared_ptr<bsd::RegularFileOpenDescription> description,
    Synchronize synchronize)
{
    try {
        if (!publication_)
            publication_ = std::make_shared<Publication>();
        auto operation = std::make_shared<Operation>();
        operation->kind = FileIoOperation::Kind::HostCall;
        operation->owner = pid;
        operation->slot = slot;
        operation->description = std::move(description);
        operation->completion = std::make_shared<std::atomic_uint32_t>(unfinished);
        const auto writeback = capture_arm64_shared_writeback(
            operation->description->host_descriptor());
        operation->host_call = [publication = publication_, writeback,
                                   result = operation->completion,
                                   fd = operation->description->host_descriptor(), synchronize] {
            const auto error = writeback && !writeback->finish(false)->succeeded()
                ? darwin::error::io : synchronize(fd);
            publication->publish(*result, error);
        };
        // A blocked caller can retain one metadata-only admission.
        if (queue_.can_submit(0))
            queue_.stage(operation);
        else
            queue_.wait(operation);
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::system_error&) {
        return false;
    }
    start_front();
    return true;
}

void Arm64FileSync::start_front()
{
    const auto front = std::static_pointer_cast<Operation>(queue_.front());
    if (!front || front->cancelled || front->host_work ||
        front->completion->load(std::memory_order_acquire) != unfinished)
        return;
    try {
        queue_.start_ready();
        if (front->host_work)
            return;
    } catch (const std::bad_alloc&) {
    } catch (const std::system_error&) {
    }
    // Never turn worker exhaustion into a blocking call on the dispatcher.
    publication_->publish(*front->completion,
        front->error ? front->error : darwin::error::no_memory);
}

std::optional<Arm64FileSync::Completion> Arm64FileSync::take_completion()
{
    while (pending()) {
        if (const auto waiter = queue_.admission(); waiter && queue_.admits(0)) {
            try {
                queue_.stage(waiter);
                queue_.retire_admission();
            } catch (const std::bad_alloc&) {
                // Keep the request in order. Retry after the next retirement.
            }
        }
        auto front = queue_.front();
        if (front) {
            start_front();
            const auto& operation = static_cast<const Operation&>(*front);
            if (!operation.cancelled &&
                operation.completion->load(std::memory_order_acquire) == unfinished)
                return std::nullopt;
            queue_.retire_front();
            start_front();
        } else {
            // Promotion failed even with an empty FIFO.
            front = queue_.admission();
            queue_.retire_admission();
            if (!front->cancelled)
                publication_->publish(*static_cast<Operation&>(*front).completion,
                    darwin::error::no_memory);
        }
        const auto& operation = static_cast<const Operation&>(*front);
        if (!operation.abandoned)
            return Completion { operation.owner, operation.slot,
                operation.completion->load(std::memory_order_acquire) };
    }
    return std::nullopt;
}

void Arm64FileSync::abandon(std::uint32_t pid)
{
    queue_.abandon(pid);
    queue_.prune_abandoned_admissions();
}

void Arm64FileSync::abandon_thread(std::uint32_t pid, std::uint32_t slot)
{
    queue_.abandon(pid, [slot](const auto& operation) {
        return static_cast<const Operation&>(operation).slot == slot;
    });
    queue_.prune_abandoned_admissions();
}

void Arm64FileSync::set_wake(std::function<void()> wake)
{
    if (!publication_) {
        if (!wake)
            return;
        publication_ = std::make_shared<Publication>();
    }
    const std::lock_guard lock { publication_->mutex };
    publication_->wake = std::move(wake);
}

std::uint64_t Arm64FileSync::generation() const
{
    return publication_ ? publication_->generation.load(std::memory_order_acquire) : 0;
}

void Arm64FileSync::wait(std::uint64_t observed, std::chrono::nanoseconds duration)
{
    std::unique_lock lock { publication_->mutex };
    publication_->changed.wait_for(lock, duration,
        [&] { return generation() != observed; });
}

void Arm64FileSync::notify_host_activity()
{
    {
        const std::lock_guard lock { publication_->mutex };
        publication_->generation.fetch_add(1, std::memory_order_release);
    }
    publication_->changed.notify_all();
}

} // namespace ilemu
