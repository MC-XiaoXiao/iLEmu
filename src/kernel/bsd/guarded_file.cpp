// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
// Guarded file descriptors reuse the normal VFS and descriptor lifecycle.
// ABI reference: XNU bsd/kern/kern_guarded.c, guarded_open_np/guarded_close_np.
#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "support.hpp"
#include <string>
namespace ilemu {
bool CompatibilityKernel::reject_guarded_descriptor(
    Cpu& cpu, std::uint32_t fd, std::uint32_t flags)
{
    const auto guard = files_.get<&FileProc::guard>(fd);
    if (guard == nullptr || ((*guard).flags & flags) == 0U)
        return false;
    output_.line("[guard] fatal descriptor violation pid=" + std::to_string(process_.pid) +
        " fd=" + std::to_string(fd));
    // Preserve the fatal default disposition without performing the forbidden
    // operation. Mach EXC_GUARD exception-port delivery is not modeled yet.
    exit_process(0U, darwin::signal::kill);
    cpu.halt(Dynarmic::HaltReason::UserDefined1);
    return true;
}

void CompatibilityKernel::dispatch_bsd_guarded_file(Cpu& cpu, std::uint32_t number)
{
    auto& registers = cpu.registers();
    if (number == 444U) {
        const auto fd = registers[0];
        const auto old_guard_address = registers[1];
        const auto old_guard_flags = registers[2];
        const auto new_guard_address = registers[3];
        const auto new_guard_flags = registers[4];
        const auto descriptor_flags_address = registers[5];

        std::optional<std::uint64_t> old_guard;
        if (old_guard_address != 0U) {
            old_guard = memory_.read64(old_guard_address);
            if (!old_guard) {
                bsd_error(cpu, darwin::error::bad_address);
                return;
            }
        }
        std::optional<std::uint64_t> new_guard;
        if (new_guard_address != 0U) {
            new_guard = memory_.read64(new_guard_address);
            if (!new_guard) {
                bsd_error(cpu, darwin::error::bad_address);
                return;
            }
        }

        std::uint32_t requested_descriptor_flags = 0U;
        if (descriptor_flags_address != 0U) {
            const auto requested = memory_.read32(descriptor_flags_address);
            if (!requested) {
                bsd_error(cpu, darwin::error::bad_address);
                return;
            }
            requested_descriptor_flags = *requested;
        }

        if (!descriptor_valid(fd)) {
            bsd_error(cpu, bsd_support::bad_file_descriptor);
            return;
        }

        const auto current_flags = files_.has<&FileProc::flags>(fd)
                                       ? files_.require<&FileProc::flags>(fd)
                                       : 0U;
        if (descriptor_flags_address != 0U &&
            !memory_.write32(descriptor_flags_address, current_flags)) {
            bsd_error(cpu, darwin::error::bad_address);
            return;
        }

        const auto found = files_.get<&FileProc::guard>(fd);
        const bool is_guarded = found != nullptr;
        if (is_guarded) {
            if (!old_guard || old_guard_flags == 0U) {
                bsd_error(cpu, darwin::error::invalid_argument);
                return;
            }
            if (*old_guard == 0U || *old_guard != (*found).identifier ||
                old_guard_flags != (*found).flags) {
                bsd_error(cpu, darwin::error::permission_denied);
                return;
            }
        } else if (old_guard || old_guard_flags != 0U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }

        if (new_guard) {
            if (*new_guard == 0U ||
                (new_guard_flags & DarwinFileGuard::duplicate) == 0U ||
                (new_guard_flags & ~DarwinFileGuard::supported_flags) != 0U) {
                bsd_error(cpu, darwin::error::invalid_argument);
                return;
            }
        } else if (new_guard_flags != 0U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        } else if (!is_guarded) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }

        if (new_guard) {
            if (is_guarded) {
                auto updated_flags = current_flags;
                if (((*found).flags & DarwinFileGuard::close) != 0U)
                    updated_flags &= ~DarwinFileGuard::descriptor_close_on_fork;
                if ((new_guard_flags & DarwinFileGuard::close) != 0U ||
                    (requested_descriptor_flags &
                        DarwinFileGuard::descriptor_close_on_fork) != 0U) {
                    updated_flags |= DarwinFileGuard::descriptor_close_on_fork;
                }
                (*found) = DarwinFileGuard { *new_guard, new_guard_flags };
                files_.ensure<&FileProc::flags>(fd) = updated_flags;
            } else {
                files_.insert<&FileProc::guard>(
                    fd, DarwinFileGuard { *new_guard, new_guard_flags });
                auto updated_flags =
                    current_flags | DarwinFileGuard::descriptor_close_on_exec;
                if ((new_guard_flags & DarwinFileGuard::close) != 0U)
                    updated_flags |= DarwinFileGuard::descriptor_close_on_fork;
                files_.ensure<&FileProc::flags>(fd) = updated_flags;
            }
        } else {
            files_.remove<&FileProc::guard>(fd);
            constexpr auto descriptor_flag_mask =
                DarwinFileGuard::descriptor_close_on_exec |
                DarwinFileGuard::descriptor_close_on_fork;
            files_.ensure<&FileProc::flags>(fd) =
                (current_flags & ~descriptor_flag_mask) |
                (requested_descriptor_flags & descriptor_flag_mask);
        }
        bsd_success(cpu, 0U);
        return;
    }
    if (number == 443U) {
        const auto attributes = registers[1];
        if ((attributes & DarwinFileGuard::duplicate) == 0U ||
            (attributes & ~DarwinFileGuard::supported_flags) != 0U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        const auto guard = memory_.read64(registers[0]);
        if (!guard || *guard == 0U) {
            bsd_error(cpu, guard ? darwin::error::invalid_argument
                                : darwin::error::bad_address);
            return;
        }
        dispatch_bsd_kqueue(cpu, darwin::syscall::kqueue);
        if ((cpu.cpsr() & bsd_support::carry_flag) != 0U)
            return;
        const auto fd = registers[0];
        files_.insert<&FileProc::guard>(fd, DarwinFileGuard { *guard, attributes });
        files_.ensure<&FileProc::flags>(fd) = DarwinFileGuard::descriptor_close_on_exec |
            ((attributes & DarwinFileGuard::close) != 0U
                    ? DarwinFileGuard::descriptor_close_on_fork
                    : 0U);
        output_.write("[guard] kqueue pid=" + std::to_string(process_.pid) +
            " fd=" + std::to_string(fd) + "\n");
        return;
    }
    const auto guard = memory_.read64(registers[1]);
    if (!guard) {
        bsd_error(cpu, darwin::error::bad_address);
        return;
    }
    if (number == 485U || number == 486U) {
        const auto fd = registers[0];
        const auto found = files_.get<&FileProc::guard>(fd);
        if (found == nullptr) {
            bsd_error(cpu, descriptor_valid(fd)
                               ? darwin::error::invalid_argument
                               : darwin::error::bad_file_descriptor);
            return;
        }
        if ((*found).identifier != *guard) {
            bsd_error(cpu, darwin::error::permission_denied);
            return;
        }
        registers[1] = registers[2]; // buffer
        registers[2] = registers[3]; // byte count
        if (number == 485U) {
            if (const auto descriptor = files_.get<&FileGlob::kind>(fd);
                descriptor != nullptr &&
                (*descriptor) == "nexus") {
                bsd_error(cpu, darwin::error::no_such_device_or_address);
                return;
            }
            dispatch_bsd_descriptor_memory(cpu, darwin::syscall::write);
            return;
        }
        registers[3] = registers[4]; // offset low word
        registers[4] = registers[5]; // offset high word
        dispatch_bsd_filesystem(cpu, 154U);
        return;
    }
    if (number == 441U || number == 484U) {
        const auto attributes = registers[2];
        const auto flags = registers[3];
        const auto mode = number == 484U ? registers[6] : registers[4];
        constexpr std::uint32_t close_on_exec = 0x01000000U;
        if (*guard == 0U || (flags & close_on_exec) == 0U ||
            (attributes & DarwinFileGuard::duplicate) == 0U ||
            (attributes & ~DarwinFileGuard::supported_flags) != 0U) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        const auto invocation = registers;
        registers[1] = flags;
        if (number == 484U) {
            registers[2] = registers[4]; // data protection class
            registers[3] = registers[5]; // data protection flags
            registers[4] = mode;
            dispatch_bsd_filesystem(cpu, 216U);
        } else {
            registers[2] = mode;
            dispatch_bsd_filesystem(cpu, 5U);
        }
        if (thread_wait_kind(cpu.processor_id()) == WaitKind::FilesystemDispatch) {
            auto& pending = std::get<PendingFilesystemDispatch>(
                thread_waits_[cpu.processor_id()]->continuation);
            pending = PendingFilesystemDispatch { number, invocation };
            return;
        }
        if ((cpu.cpsr() & bsd_support::carry_flag) != 0U)
            return;
        const auto fd = registers[0];
        files_.insert<&FileProc::guard>(fd, DarwinFileGuard { *guard, attributes });
        files_.ensure<&FileProc::flags>(fd) = DarwinFileGuard::descriptor_close_on_exec |
            ((attributes & DarwinFileGuard::close) != 0U
                    ? DarwinFileGuard::descriptor_close_on_fork
                    : 0U);
        output_.write("[guard] open pid=" + std::to_string(process_.pid) +
            " fd=" + std::to_string(fd) + "\n");
        return;
    }
    const auto fd = registers[0];
    const auto found = files_.get<&FileProc::guard>(fd);
    if (found == nullptr) {
        bsd_error(cpu, export_descriptor(fd) ? darwin::error::invalid_argument
                                           : bsd_support::bad_file_descriptor);
        return;
    }
    if ((*found).identifier != *guard) {
        // A mismatched guarded close is fatal even if ordinary close is allowed.
        reject_guarded_descriptor(cpu, fd, DarwinFileGuard::duplicate);
        return;
    }
    if (release_file_descriptor(fd))
        bsd_success(cpu, 0U);
    else
        bsd_error(cpu, bsd_support::bad_file_descriptor);
}
} // namespace ilemu
