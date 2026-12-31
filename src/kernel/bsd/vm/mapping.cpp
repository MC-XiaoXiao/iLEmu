// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "../support.hpp"
#include "protection.hpp"
#include "mapping_range.hpp"
#include "mapping_options.hpp"
#include "foundation/host_file_mapping.hpp"
#include "foundation/file_page_transform.hpp"
#include "kernel/darwin_abi.hpp"
#include "kernel/kernel.hpp"
#include "../posix_shared_memory.hpp"
#include "../../mach/support.hpp"

#include <algorithm>
#include <mutex>
#include <utility>

namespace ilemu {
namespace {
    // A later mprotect can grant execute access to private data. Use the VM's
    // transform exclusion for portable code identities without changing any
    // page bytes or detaching clean pages from the vnode cache.
    class DataMapping final : public FilePageTransform {
    public:
        std::shared_ptr<GuestPageBacking> apply(FilePageCache&,
            std::shared_ptr<GuestPageBacking> page, std::uint64_t) const override
        {
            return page;
        }
    };
} // namespace

void CompatibilityKernel::wait_for_file_page(Cpu& cpu, FilePageFault fault)
{
    const std::lock_guard lock { mutex_ };
    pending_file_page_faults_.insert_or_assign(cpu.processor_id(), std::move(fault));
    process_.waiting_for_events = true;
    cpu.halt(Dynarmic::HaltReason::UserDefined5);
    refresh_pending_event_processor_locked(cpu.processor_id());
}

void CompatibilityKernel::dispatch_bsd_mmap(Cpu& cpu)
{
    const auto& queue = shared_state_->file_io;
    const bool writing = shared_state_->shared_file_writer->pending();
    if (writing || !queue.empty()) {
        const auto& r = cpu.registers();
        // MAP_FIXED can retire unrelated shared pages. Writable shared
        // mappings, namespace fallbacks and special objects stay ordered.
        const auto independent = [&] {
            if (r[3] & darwin::map_flag::fixed)
                return false;
            if (r[3] & darwin::map_flag::anonymous)
                return true;
            if ((r[3] & darwin::map_flag::shared) && (r[2] & 2U))
                return false;
            const auto file = regular_file_open_descriptions_.find(r[4]);
            if (file == regular_file_open_descriptions_.end() ||
                !file->second->is_regular_file() || file->second->posix_shared_memory ||
                !file_rename_effects_.empty())
                return false;
            const auto fd = file->second->host_descriptor();
            return (queue.empty() || !queue.conflicts_with_read(fd)) &&
                (!writing || !shared_state_->shared_mapping_page_cache->pending_writeback(fd));
        };
        if (!independent()) {
            static_cast<void>(defer_filesystem_dispatch(cpu, 197U));
            return;
        }
    }
    PendingFileMapping mapping;
    std::copy_n(cpu.registers().begin(), mapping.arguments.size(),
        mapping.arguments.begin());
    complete_bsd_mapping(cpu, std::move(mapping));
}

bool CompatibilityKernel::deliver_pending_file_mapping(Cpu& cpu)
{
    const auto found = pending_file_mappings_.find(cpu.processor_id());
    if (found == pending_file_mappings_.end() ||
        !found->second.preparation->ready())
        return false;
    if (shared_state_->shared_file_writer->pending()) {
        const auto result = found->second.preparation->result();
        if ((found->second.arguments[3] & darwin::map_flag::fixed) ||
            (result && *result && found->second.cache->pending_writeback(
                (*result)->io_state->file_descriptor)))
            return false;
    }
    auto mapping = std::move(found->second);
    pending_file_mappings_.erase(found);
    process_.waiting_for_events = false;
    cpu.clear_halt();
    complete_bsd_mapping(cpu, std::move(mapping));
    return true;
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
            const auto found = file_descriptors_.find(fd);
            if (found == file_descriptors_.end()) {
                const auto device = virtual_descriptors_.find(fd);
                const auto character = bpf_descriptors_.contains(fd) ||
                    (device != virtual_descriptors_.end() &&
                        bsd_support::is_virtual_character_device(device->second));
                bsd_error(cpu, character ? 19U /* ENODEV */
                    : descriptor_valid(fd) ? bsd_support::invalid_argument
                                           : bsd_support::bad_file_descriptor);
                return;
            }
            mapping.path = found->second;
            const auto descriptor_flags = file_status_flags_.contains(fd)
                ? file_status_flags_.at(fd) : darwin::open_flag::read_only;
            // Clean private file pages follow descriptor writes too; COW
            // detaches on the first private store. Use the vnode cache whose
            // mutation boundary already reflects completed descriptor I/O.
            mapping.cache = shared_state_->shared_mapping_page_cache;
            if (const auto block = virtual_block_descriptors_.find(fd);
                block != virtual_block_descriptors_.end()) {
                bsd_error(cpu, block->second.second ? 19U : 22U);
                return;
            }
            const auto description = ensure_regular_file_open_description(fd);
            if (!description) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }
            const auto& object = description->posix_shared_memory;
            if (object && mapped_size == 0U) {
                bsd_success(cpu, 0);
                return;
            }
            if (!object && !description->is_regular_file()) {
                bsd_error(cpu, bsd_support::invalid_argument);
                return;
            }

            const auto access = contract.file_mapping(permissions, descriptor_flags,
                shared, object ? bsd_vm::Protection::Object::PosixSharedMemory
                               : bsd_vm::Protection::Object::File);
            if (access.error != 0U) {
                bsd_error(cpu, access.error);
                return;
            }
            // kern_mman.c validates the descriptor before the empty-range
            // no-op, but does not prepare pages or replace memory.
            if (mapped_size == 0U) {
                bsd_success(cpu, 0);
                return;
            }
            mapping.attributes = access.attributes;
            if (object) {
                backing = bsd::posix_shm::mapping(*shared_state_, *object,
                    range->file_offset, std::uint64_t { size } + range->page_offset,
                    mapped_size);
                if (!backing) {
                    bsd_error(cpu, bsd_support::invalid_argument);
                    return;
                }
                mapping.mode = AddressSpace::PageMappingMode::Shared;
            } else {
                if (shared)
                    mapping.mode = AddressSpace::PageMappingMode::SharedFile;
                const auto source_descriptor = description->host_descriptor();
                const bool executable = has_permission(permissions, MemoryPermission::Execute);
                std::shared_ptr<HostFileMappingPreparer> preparer;
                if (executable) {
                    const std::shared_lock lock { shared_state_->filesystem_mutex };
                    preparer = shared_state_->file_mapping_preparer;
                }
                if (!executable) {
                    // No file contents or worker admission needed. Keep the
                    // same pinned descriptor and final generation checks.
                    mapping.preparation = FileMappingPreparation::begin(mapping.cache,
                        mapping.path, range->file_offset, mapped_size, source_descriptor,
                        false, guest_memory_page_size, FileMappingPreparation::Identity::Generation);
                } else if (preparer) {
                    auto request = preparer->prepare(mapping.cache, mapping.path,
                        range->file_offset, mapped_size, source_descriptor);
                    if (!request) {
                        bsd_error(cpu, darwin::error::no_memory);
                        return;
                    }
                    mapping.preparation = *request;
                } else {
                    mapping.preparation =
                        FileMappingPreparation::begin(mapping.cache, mapping.path,
                            range->file_offset, mapped_size, source_descriptor);
                    if (mapping.preparation)
                        mapping.preparation->complete();
                }
                if (!mapping.preparation) {
                    bsd_error(cpu, shared ? bsd_support::invalid_argument
                                          : darwin::error::no_memory);
                    return;
                }
            }
        }
        if (mapping.preparation) {
            const auto result = mapping.preparation->result();
            if (!result) {
                pending_file_mappings_.insert_or_assign(
                    cpu.processor_id(), std::move(mapping));
                process_.waiting_for_events = true;
                bsd_success(cpu, 0);
                cpu.halt(Dynarmic::HaltReason::UserDefined5);
                return;
            }
            backing = *result;
            if (!backing) {
                bsd_error(cpu, shared ? bsd_support::invalid_argument
                                      : darwin::error::no_memory);
                return;
            }
            mapping.preparation->commit();
        }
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
        return (region && static_cast<std::uint64_t>(region->address) < end) ||
            memory_.native_host_load_end(candidate, mapped_size).has_value();
    };
    const bool probe_anywhere = flags == (darwin::map_flag::anonymous |
            darwin::map_flag::private_copy) &&
        permissions == (MemoryPermission::Read | MemoryPermission::Write) &&
        memory_.supports_native_anywhere_probe();
    if (probe_anywhere) {
        constexpr unsigned max_attempts = 16;
        unsigned attempts = 0;
        const auto try_map = [&](std::uint32_t base) {
            ++attempts;
            return memory_.map_anonymous(base, mapped_size, permissions,
                AddressSpace::AnonymousMappingMode::Anywhere, mapping.attributes);
        };
        bool mapped = address != 0 && !overlaps(address) && try_map(address);
        if (!mapped && memory_.supports_native_anywhere_search()) {
            const auto start = attempts != 0 && address == mach_support::default_dynamic_base
                ? address + AddressSpace::page_size : mach_support::default_dynamic_base;
            const auto candidate = memory_.map_native_anonymous_anywhere(
                start, mapped_size, permissions, mapping.attributes);
            if (candidate) {
                address = *candidate;
                mapped = true;
            }
        } else if (!mapped) {
            std::uint64_t start = mach_support::default_dynamic_base;
            // Workers with only the original probe still use bounded retries.
            while (!mapped && attempts < max_attempts &&
                    start + mapped_size <= address_space_end) {
                const auto candidate = mach_support::find_free_guest_region(
                    memory_, static_cast<std::uint32_t>(start), mapped_size);
                if (!candidate)
                    break;
                mapped = *candidate != address && try_map(*candidate);
                if (mapped)
                    address = *candidate;
                else
                    start = std::uint64_t { *candidate } + mapped_size;
            }
        }
        if (!mapped) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
    } else if ((flags & darwin::map_flag::fixed) == 0) {
        if (address == 0 || overlaps(address)) {
            std::uint64_t candidate = 0x10000000U;
            bool found = false;
            while (candidate + mapped_size <= address_space_end) {
                const auto region = memory_.mapping_region_at_or_after(
                    static_cast<std::uint32_t>(candidate));
                const auto end = candidate + mapped_size;
                if (!region ||
                    static_cast<std::uint64_t>(region->address) >= end) {
                    if (const auto blocked = memory_.native_host_load_end(
                            static_cast<std::uint32_t>(candidate), mapped_size)) {
                        candidate = *blocked;
                        continue;
                    }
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
        if (memory_.native_host_load_end(address, mapped_size)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        static_cast<void>(unmap_memory(cpu, address, mapped_size));
    }
    if ((flags & darwin::map_flag::anonymous) == 0) {
        if (!memory_.map_file_backing(address, mapped_size, permissions,
                backing, mapping.cache, mapping.mode,
                mapping.attributes)) {
            bsd_error(cpu, darwin::error::no_memory);
            return;
        }
        if (mapping.mode == AddressSpace::PageMappingMode::CopyOnWrite &&
            backing->content_identity.empty()) {
            static const auto data = std::make_shared<const DataMapping>();
            if (!memory_.transform_file_mapping(address, data)) {
                static_cast<void>(unmap_memory(cpu, address, mapped_size));
                bsd_error(cpu, darwin::error::no_memory);
                return;
            }
        }
        if (!mapping.path.empty()) {
            static_cast<void>(install_mapped_user_image(
                cpu, mapping.path, address, mapped_size, range->file_offset,
                false, { }, backing->io_state->file_descriptor));
        }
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
        if (!probe_anywhere &&
            !memory_.map(address, mapped_size, permissions, mapping.attributes)) {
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
