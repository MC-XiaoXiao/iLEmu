// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../support.hpp"
#include "protection.hpp"
#include "mapping_range.hpp"
#include "mapping_options.hpp"
#include "foundation/host_file_mapping.hpp"
#include "foundation/host_file_pager.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"

#include <algorithm>
#include <mutex>
#include <utility>

namespace ilemu {

void CompatibilityKernel::wait_for_file_page(Cpu& cpu, FilePageFault fault)
{
    const ProcessTableBoundary boundary { *shared_state_ };
    const std::lock_guard lock { mutex_ };
    auto& record = thread_wait_record(cpu.processor_id());
    const auto read = fault.read;
    record.continuation = std::move(fault);
    shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::FilePageFault,
        { WaitKind::FilePageFault, reinterpret_cast<std::uintptr_t>(read.get()) });
    read->subscribe(host_completions_, { record.processor, record.generation });
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
    refresh_pending_event_processor_locked(cpu.processor_id());
}

void CompatibilityKernel::dispatch_bsd_mmap(Cpu& cpu)
{
    if (shared_state_->shared_file_writer->pending()) {
        static_cast<void>(defer_filesystem_dispatch(cpu, 197U));
        return;
    }
    PendingFileMapping mapping;
    std::copy_n(cpu.registers().begin(), mapping.arguments.size(),
        mapping.arguments.begin());
    complete_bsd_mapping(cpu, std::move(mapping));
}

void CompatibilityKernel::complete_bsd_mapping(
    Cpu& cpu, PendingFileMapping mapping)
{
    auto address = mapping.arguments[0];
    const auto size = mapping.arguments[1];
    const auto protection = mapping.arguments[2];
    const auto flags = mapping.arguments[3];
    const auto fd = mapping.arguments[4];
    const auto offset =
        static_cast<std::uint64_t>(mapping.arguments[5]) |
        (static_cast<std::uint64_t>(mapping.arguments[6]) << 32U);
    const auto range = bsd_vm::MappingRange::from_request(address, size, offset,
        (flags & darwin::map_flag::fixed) != 0U);
    const bsd_vm::MappingOptions options { shared_state_->darwin_version };
    if (!range || !options.valid(flags, fd)) {
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    address = range->address;
    const auto mapped_size = range->size;
    const bsd_vm::Protection contract { shared_state_->darwin_version };
    const auto permissions = contract.permissions(protection);
    const auto shared = (flags & darwin::map_flag::shared) != 0;
    mapping.attributes.inheritance =
        shared ? VmInheritance::Share : VmInheritance::Copy;
    std::shared_ptr<GuestFileBacking> backing;
    if ((flags & darwin::map_flag::anonymous) == 0) {
        if (!mapping.preparation) {
            const auto found = files_.get<&VnodeBackend::path>(fd);
            if (found == nullptr) {
                const auto device = files_.get<&FileGlob::kind>(fd);
                const auto character = files_.has<&SocketBackend::bpf>(fd) ||
                    (device != nullptr &&
                        bsd_support::is_virtual_character_device((*device)));
                bsd_error(cpu, character ? 19U /* ENODEV */
                    : descriptor_valid(fd) ? bsd_support::invalid_argument
                                           : bsd_support::bad_file_descriptor);
                return;
            }
            mapping.path = (*found);
            const auto descriptor_flags = files_.has<&FileGlob::status_flags>(fd)
                ? files_.require<&FileGlob::status_flags>(fd) : darwin::open_flag::read_only;
            // Clean private file pages follow descriptor writes too; COW
            // detaches on the first private store. Use the vnode cache whose
            // mutation boundary already reflects completed descriptor I/O.
            mapping.cache = shared_state_->shared_mapping_page_cache;
            std::shared_ptr<HostFileMappingPreparer> preparer;
            bool posix_shared_memory;
            {
                const std::lock_guard lock { shared_state_->filesystem_mutex };
                posix_shared_memory =
                    shared_state_->volatile_shared_memory_backings.contains(
                        mapping.path);
                if (shared) {
                    mapping.mode = posix_shared_memory
                        ? AddressSpace::PageMappingMode::Shared
                        : AddressSpace::PageMappingMode::SharedFile;
                }
                preparer = shared_state_->file_mapping_preparer;
            }
            // posix_shm.c returns before checking sharing or permissions.
            if (posix_shared_memory && mapped_size == 0U) {
                bsd_success(cpu, 0U);
                return;
            }
            int source_descriptor = -1;
            if (!posix_shared_memory) {
                const auto block = files_.get<&VnodeBackend::block_device>(fd);
                if (block != nullptr) {
                    bsd_error(cpu, (*block).second ? 19U : 22U);
                    return;
                }
                const auto description = ensure_regular_file_open_description(fd);
                if (!description || !description->is_regular_file()) {
                    bsd_error(cpu, bsd_support::invalid_argument);
                    return;
                }
                source_descriptor = description->host_descriptor();
            }
            const auto access = contract.file_mapping(permissions, descriptor_flags,
                shared, posix_shared_memory
                    ? bsd_vm::Protection::Object::PosixSharedMemory
                    : bsd_vm::Protection::Object::File);
            if (access.error != 0U) {
                bsd_error(cpu, access.error);
                return;
            }
            // kern_mman.c validates a vnode and its access mode before the
            // empty-range no-op, but does not prepare pages or replace memory.
            if (mapped_size == 0U) {
                bsd_success(cpu, 0U);
                return;
            }
            // Retain the descriptor's limits across asynchronous preparation;
            // completion must not re-read a closed or reused descriptor.
            mapping.attributes = access.attributes;
            if (preparer) {
                auto request = preparer->prepare(mapping.cache, mapping.path,
                    range->file_offset, mapped_size, source_descriptor);
                if (!request) {
                    bsd_error(cpu, darwin::error::no_memory);
                    return;
                }
                mapping.preparation = std::move(*request);
            } else {
                mapping.preparation = FileMappingPreparation::begin(
                    mapping.cache, mapping.path, range->file_offset,
                    mapped_size, source_descriptor);
            }
            if (!preparer && mapping.preparation)
                mapping.preparation->complete();
            if (!mapping.preparation) {
                bsd_error(cpu, shared ? bsd_support::invalid_argument
                                      : darwin::error::no_memory);
                return;
            }
        }
        const auto result = mapping.preparation->result();
        if (!result) {
            auto& record = thread_wait_record(cpu.processor_id());
            const auto preparation = mapping.preparation;
            record.continuation = std::move(mapping);
            shared_state_->waitq.assert_wait(record, wait_completions_, WaitKind::FileMapping,
                { WaitKind::FileMapping, reinterpret_cast<std::uintptr_t>(preparation.get()) });
            preparation->subscribe(host_completions_, { record.processor, record.generation });
            bsd_success(cpu, 0);
            cpu.halt(Dynarmic::HaltReason::UserDefined5);
            return;
        }
        backing = *result;
        if (!backing) {
            bsd_error(cpu, (flags & darwin::map_flag::shared) != 0
                               ? bsd_support::invalid_argument
                               : darwin::error::no_memory);
            return;
        }
        mapping.preparation->commit();
    }
    if (mapped_size == 0U) {
        bsd_success(cpu, 0U);
        return;
    }
    constexpr auto address_space_end = std::uint64_t { 1 } << 32U;
    const auto overlaps = [&](std::uint32_t candidate) {
        const auto end = static_cast<std::uint64_t>(candidate) + mapped_size;
        if (end > address_space_end) {
            return true;
        }
        const auto region = memory_.mapping_region_at_or_after(candidate);
        return region && static_cast<std::uint64_t>(region->address) < end;
    };
    if ((flags & darwin::map_flag::fixed) == 0) {
        if (address == 0 || overlaps(address)) {
            std::uint64_t candidate = 0x10000000U;
            bool found = false;
            while (candidate + mapped_size <= address_space_end) {
                const auto region = memory_.mapping_region_at_or_after(
                    static_cast<std::uint32_t>(candidate));
                const auto end = candidate + mapped_size;
                if (!region ||
                    static_cast<std::uint64_t>(region->address) >= end) {
                    address = static_cast<std::uint32_t>(candidate);
                    found = true;
                    break;
                }
                candidate =
                    (region->end + AddressSpace::page_size - 1U) &
                    ~(static_cast<std::uint64_t>(AddressSpace::page_size) - 1U);
            }
            if (!found) {
                bsd_error(cpu, darwin::error::no_memory);
                return;
            }
        }
    } else {
        if (static_cast<std::uint64_t>(address) + mapped_size >
            address_space_end) {
            bsd_error(cpu, bsd_support::invalid_argument);
            return;
        }
        static_cast<void>(unmap_memory(cpu, address, mapped_size));
    }
    if ((flags & darwin::map_flag::anonymous) == 0) {
        if (!memory_.map_file_backing(address, mapped_size, permissions,
                std::move(backing), mapping.cache, mapping.mode,
                mapping.attributes)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        static_cast<void>(install_mapped_user_image(
            cpu, mapping.path, address, mapped_size, range->file_offset));
        if (mapping_trace_count_ < 64U) {
            output_.write("[mmap] pid=" + std::to_string(process_.pid) +
                          " address=" + std::to_string(address) +
                          " size=" + std::to_string(size) +
                          " offset=" + std::to_string(offset) +
                          " prot=" + std::to_string(protection) +
                          " flags=" + std::to_string(flags) +
                          " file=" + mapping.path.string() + "\n");
            ++mapping_trace_count_;
        }
    } else {
        if (!memory_.map(address, mapped_size, permissions, mapping.attributes)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        if (mapping_trace_count_ < 64U) {
            output_.write("[mmap] pid=" + std::to_string(process_.pid) +
                          " address=" + std::to_string(address) +
                          " size=" + std::to_string(size) +
                          " offset=" + std::to_string(offset) +
                          " prot=" + std::to_string(protection) +
                          " flags=" + std::to_string(flags) + " anonymous\n");
            ++mapping_trace_count_;
        }
    }
    bsd_success(cpu, address + range->page_offset);
    return;
}

} // namespace ilemu
