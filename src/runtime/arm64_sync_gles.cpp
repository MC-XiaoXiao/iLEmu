// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_host_gles.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_renderer.hpp"

#include <bit>
#include <chrono>

namespace ilemu::runtime_detail {
namespace {
    constexpr std::uint32_t texture_object = 0x1702;
    constexpr std::uint32_t draw_pixels_apple = 0x8a0a;
    constexpr std::uint32_t object_type = 0x9112;
    constexpr std::uint32_t sync_condition = 0x9113;
    constexpr std::uint32_t sync_status = 0x9114;
    constexpr std::uint32_t sync_flags = 0x9115;
    constexpr std::uint32_t sync_fence = 0x9116;
    constexpr std::uint32_t sync_gpu_commands_complete = 0x9117;
    constexpr std::uint32_t unsignaled = 0x9118;
    constexpr std::uint32_t signaled = 0x9119;
    constexpr std::uint32_t already_signaled = 0x911a;
    constexpr std::uint32_t timeout_expired = 0x911b;
    constexpr std::uint32_t condition_satisfied = 0x911c;
    constexpr std::uint32_t wait_failed = 0x911d;
    constexpr std::uint32_t sync_flush_commands_bit = 1U;

}

bool Arm64HostGles::sync_gles(AddressSpace64& memory, Arm64State& cpu,
    Context& context, Gl operation, std::uint32_t thread)
{
    using namespace gles_abi;
    reap_completed_pipelined_work();
    auto& group = sharegroups_.at(context.sharegroup);
    const auto argument = [&](std::size_t index) {
        return static_cast<std::uint32_t>(cpu.x[index]);
    };
    const auto reject = [&](std::uint32_t error) {
        set_error(context, error);
        return false;
    };
    if (operation == Gl::FinishObjectApple) {
        const auto object = argument(1);
        const auto name = argument(2);
        if (object == texture_object) {
            const auto texture = group.textures.find(name);
            if (name != 0 &&
                (texture == group.textures.end() || !texture->second))
                return reject(invalid_operation);
            if (name && !publish_image(texture->second->storage))
                record_gpu_failure(context);
        } else if (object != draw_pixels_apple && (object != vertex_array || name != 0)) {
            // APPLE_fence names and named vertex array objects do not exist
            // in this GLES implementation. GLsync handles are independent.
            return reject(invalid_operation);
        }
    }
    if (operation == Gl::Finish || operation == Gl::FinishObjectApple) {
        // The completion captures the issuer ledger and finishes both GPU
        // queues. A host wait before submitting it would serialize the FIFO.
        // Leave unrelated IOSurface pixels under their CPU observation gates.
        wait_for_program(thread, context, [this, &context,
            ticket = std::shared_ptr<GlesWorkResult> { }]() mutable {
            if (!ticket)
                ticket = enqueue_render_completion(context);
            if (!continuation_ready(ticket))
                return false;
            if (!ticket->succeeded())
                record_gpu_failure(context);
            return true;
        });
        return false;
    }

    if (operation == Gl::FenceSync) {
        const auto issuer = cpu.x[0];
        cpu.x[0] = 0;
        if (argument(1) != sync_gpu_commands_complete)
            return reject(invalid_enum);
        if (argument(2) != 0)
            return reject(invalid_value);
        if (next_sync_name_ == 0)
            return reject(out_of_memory);
        auto [entry, inserted] = group.syncs.try_emplace(next_sync_name_);
        if (!inserted)
            return reject(out_of_memory);
        try {
            if (const auto ticket = enqueue_render_completion(context)) {
                entry->second = ticket->completion();
                cpu.x[0] = next_sync_name_++;
                return false;
            }
        } catch (...) {
            group.syncs.erase(entry);
            throw;
        }
        group.syncs.erase(entry);
        // A null ticket means transient executor pressure. Retry the same
        // GLI instruction with the original context and no allocated name.
        wait_for_program(thread, context, [] { return gles_host_work_capacity(0); });
        cpu.x[0] = issuer;
        return true;
    }

    if (operation == Gl::ClientWaitSync) {
        if (const auto pending = sync_waits_.find(thread); pending != sync_waits_.end()) {
            if (!pending->second->result)
                return true;
            cpu.x[0] = *pending->second->result;
            sync_waits_.erase(pending);
            return false;
        }
    }

    const auto name = cpu.x[1];
    const auto found = group.syncs.find(name);
    if (operation == Gl::IsSync) {
        cpu.x[0] = found != group.syncs.end();
        return false;
    }
    if (operation == Gl::DeleteSync) {
        if (name == 0)
            return false;
        if (found == group.syncs.end())
            return reject(invalid_value);
        group.syncs.erase(found);
        return false;
    }
    const auto reject_wait = [&](std::uint32_t error) {
        if (operation == Gl::ClientWaitSync)
            cpu.x[0] = wait_failed;
        return reject(error);
    };
    if (found == group.syncs.end())
        return reject_wait(invalid_value);
    const auto& completion = found->second;

    if (operation == Gl::WaitSync) {
        if (argument(2) || cpu.x[3] != UINT64_MAX)
            return reject(invalid_value);
        // All sharegroups submit to the same render FIFO. The fence already
        // orders later GPU commands. Retain its outcome even across deletion.
        if (!completion->ready())
            queue_server_wait(context, thread, completion);
        else if (!completion->succeeded())
            record_gpu_failure(context);
        return false;
    }

    if (operation == Gl::ClientWaitSync) {
        if ((argument(2) & ~sync_flush_commands_bit) != 0)
            return reject_wait(invalid_value);
        if (completion->ready()) {
            if (!completion->succeeded()) {
                record_gpu_failure(context);
                cpu.x[0] = wait_failed;
                return false;
            }
            cpu.x[0] = already_signaled;
            return false;
        }
        const auto timeout = cpu.x[3];
        if (timeout == 0) {
            cpu.x[0] = timeout_expired;
            return false;
        }
        // Admission already queues a GPU submission and wait on the render
        // FIFO. A flush request needs no second submission for this fence.
        auto result = std::make_shared<SyncWaitResult>();
        sync_waits_.emplace(thread, result);
        try {
            using Clock = std::chrono::steady_clock;
            using Ns = std::chrono::nanoseconds;
            auto deadline = Clock::time_point::max();
            if (timeout != UINT64_MAX) {
                const auto now = Clock::now();
                const auto room = std::chrono::duration_cast<Ns>(deadline - now).count();
                if (timeout < static_cast<std::uint64_t>(room))
                    deadline = now + std::chrono::ceil<Clock::duration>(Ns(static_cast<Ns::rep>(timeout)));
            }
            wait_for_program(thread, context, [&context, completion, result, deadline] {
                if (completion->ready()) {
                    if (!completion->succeeded()) {
                        record_gpu_failure(context);
                        result->result = wait_failed;
                    } else {
                        result->result = condition_satisfied;
                    }
                } else if (deadline != Clock::time_point::max() && Clock::now() >= deadline) {
                    result->result = timeout_expired;
                }
                return result->result.has_value();
            });
            host_call_->deadline = deadline;
            if (timeout == UINT64_MAX)
                host_call_->blocked_on = completion;
        } catch (...) {
            sync_waits_.erase(thread);
            throw;
        }
        return true;
    }

    const auto count = std::bit_cast<std::int32_t>(argument(3));
    if (count < 0)
        return reject(invalid_value);
    std::uint32_t value;
    switch (argument(2)) {
    case object_type: value = sync_fence; break;
    case sync_condition: value = sync_gpu_commands_complete; break;
    case sync_status: value = completion->succeeded() ? signaled : unsignaled; break;
    case sync_flags: value = 0; break;
    default: return reject(invalid_enum);
    }
    const auto length = cpu.x[4];
    const auto values = cpu.x[5];
    if ((length && !memory.accessible(length, 4, MemoryPermission::Write)) ||
        (count && (!values || !memory.accessible(values, 4, MemoryPermission::Write))))
        return reject(invalid_value);
    if ((count && !memory.write32(values, value)) ||
        (length && !memory.write32(length, count ? 1U : 0U)))
        return reject(invalid_value);
    return false;
}

} // namespace ilemu::runtime_detail
