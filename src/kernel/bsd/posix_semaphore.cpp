// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Implement guest POSIX named semaphore operations using kernel
// semaphore state.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/posix_sem.c

#include "kernel/kernel.hpp"
#include "named_semaphore.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_file_flags.hpp"

#include <cstdint>
#include <mutex>
#include <string>

#include "support.hpp"

namespace ilemu {
namespace {

    constexpr std::uint32_t too_many_open_files = 24;
    constexpr std::string_view descriptor_kind { "posix-semaphore" };

} // namespace

void CompatibilityKernel::dispatch_bsd_posix_semaphore(
    Cpu& cpu, std::uint32_t number)
{
    const auto& registers = cpu.registers();
    if (number == darwin::syscall::posix_semaphore_open) {
        const auto name = memory_.read_c_string(registers[0], 256);
        if (!name) {
            bsd_error(cpu, darwin::error::bad_address);
            return;
        }
        const auto flags = registers[1];
        const auto initial_value = registers[3];
        const auto descriptor = allocate_file_descriptor();
        if (!descriptor) {
            bsd_error(cpu, too_many_open_files);
            return;
        }

        const auto opened = [&] {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            return bsd::named_semaphore::open_locked(*shared_state_, process_,
                *name, flags, registers[2], initial_value);
        }();
        if (opened.error) {
            bsd_error(cpu, opened.error);
            return;
        }
        virtual_descriptors_[*descriptor] = std::string { descriptor_kind };
        const DarwinFileFlags file_flags { shared_state_->darwin_version };
        file_status_flags_[*descriptor] = file_flags.status(flags);
        posix_semaphore_descriptors_[*descriptor] = opened.semaphore;
        output_.write("[posix-semaphore] open pid=" +
                      std::to_string(process_.pid) + " fd=" +
                      std::to_string(*descriptor) + " name=" + *name +
                      " value=" + std::to_string(initial_value) + "\n");
        bsd_success(cpu, *descriptor);
        return;
    }

    if (number == darwin::syscall::posix_semaphore_close) {
        const auto descriptor = registers[0];
        // Native sem_close uses fp_lookup/closef without a semaphore type check.
        if (!release_file_descriptor(descriptor)) {
            bsd_error(cpu, darwin::error::bad_file_descriptor);
            return;
        }
        bsd_success(cpu, 0);
        return;
    }

    if (number == darwin::syscall::posix_semaphore_unlink) {
        const auto name =
            memory_.read_c_string(registers[0], 256);
        if (!name) {
            bsd_error(cpu, darwin::error::bad_address);
            return;
        }
        std::lock_guard mach_lock { shared_state_->mach_mutex };
        if (const auto result = bsd::named_semaphore::unlink_locked(
                *shared_state_, process_, *name))
            bsd_error(cpu, result);
        else
            bsd_success(cpu, 0);
        return;
    }

    // This entry point is a deliberate ENOSYS stub in the matching XNU
    // generation. Preserve that contract independently of its arguments.
    if (number == darwin::syscall::posix_semaphore_get_value) {
        trace_unknown(cpu, "POSIX semaphore syscall", number);
        bsd_error(cpu, bsd_support::not_implemented);
        return;
    }

    static_cast<void>(dispatch_bsd_semaphore_operation(cpu, number, false));
}

bool CompatibilityKernel::dispatch_bsd_semaphore_operation(
    Cpu& cpu, std::uint32_t number, bool lane)
{
    const auto descriptor = cpu.registers()[0];
    const auto descriptor_entry =
        posix_semaphore_descriptors_.find(descriptor);
    if (descriptor_entry == posix_semaphore_descriptors_.end()) {
        bsd_error(cpu, darwin::error::bad_file_descriptor);
        return true;
    }
    const auto semaphore_object = descriptor_entry->second;
    {
        // mutex_ pins the descriptor. Keep mach_mutex across authorization,
        // the no-wait/no-wake decision and the count update. A contended
        // wait or post must return to the owner before changing any state.
        const std::lock_guard lock { shared_state_->mach_mutex };
        if (lane && (!semaphore_object->waiters.empty() ||
                (number == darwin::syscall::posix_semaphore_wait && semaphore_object->count <= 0)))
            return false;
        if (const auto denied = bsd::named_semaphore::authorize_locked(
                *shared_state_, process_.pid)) {
            bsd_error(cpu, denied);
            return true;
        }
        if (number == darwin::syscall::posix_semaphore_try_wait ||
            (lane && number == darwin::syscall::posix_semaphore_wait)) {
            if (semaphore_object->count > 0) {
                --semaphore_object->count;
                bsd_success(cpu, 0);
            } else {
                bsd_error(cpu, darwin::error::would_block);
            }
            return true;
        }
        if (lane && number == darwin::syscall::posix_semaphore_post) {
            const auto result = signal_semaphore_state_locked(*semaphore_object, false, true);
            if (result == 0)
                bsd_success(cpu, 0);
            else
                bsd_error(cpu, darwin::error::invalid_argument);
            return true;
        }
    }

    if (number == darwin::syscall::posix_semaphore_wait) {
        // Darwin represents sem_t as the descriptor returned by sem_open().
        // Reuse the same scheduler-backed Mach semaphore that XNU's psem
        // implementation calls internally so waits block instead of polling.
        wait_on_semaphore_object(cpu, 0, std::nullopt,
            std::nullopt, true, descriptor, std::nullopt, semaphore_object);
        return true;
    }

    if (number == darwin::syscall::posix_semaphore_post) {
        std::optional<WokenThread> woken_thread;
        std::uint32_t result = 0;
        {
            std::lock_guard mach_lock { shared_state_->mach_mutex };
            result = signal_semaphore_state_locked(
                *semaphore_object, false, true, &woken_thread);
        }
        wake_thread_and_maybe_preempt(cpu, woken_thread);
        if (result == 0)
            bsd_success(cpu, 0);
        else
            bsd_error(cpu, darwin::error::invalid_argument);
        return true;
    }

    trace_unknown(cpu, "POSIX semaphore syscall", number);
    bsd_error(cpu, bsd_support::not_implemented);
    return true;
}

} // namespace ilemu
