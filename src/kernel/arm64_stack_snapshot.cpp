/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "kernel/arm64_darwin_kernel.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/darwin_errno.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "mach/xnu_scheduler.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <limits>
#include <new>
#include <span>
#include <vector>

namespace ilemu {
namespace {

    // Darwin 13 osfmk/kern/debug.h, corroborated by the N51 packed KDP writer.
    constexpr std::uint32_t save_loadinfo = 0x02;
    constexpr std::uint32_t global_memory = 0x04;
    constexpr std::uint32_t memory_magic = 0xbfcabcde;
    constexpr std::uint32_t task_magic = 0xdecafbad;
    constexpr std::uint32_t thread_magic = 0xfeedface;
    constexpr std::uint32_t user64 = 1;
    constexpr std::uint32_t kernel64 = 2;
    constexpr std::size_t uuid_record_size = 24;
    constexpr std::size_t maximum_frames = 1000;

    template <std::unsigned_integral T>
    void put(std::span<std::byte> bytes, std::size_t offset, T value)
    {
        for (std::size_t index = 0; index < sizeof(T); ++index)
            bytes[offset + index] = static_cast<std::byte>(value >> (index * 8));
    }

    template <std::unsigned_integral T>
    std::optional<T> resident_value(const AddressSpace64& memory, std::uint64_t address)
    {
        std::array<std::byte, sizeof(T)> bytes { };
        if (!memory.copy_resident(address, bytes))
            return std::nullopt;
        T value = 0;
        for (std::size_t index = 0; index < bytes.size(); ++index)
            value |= std::to_integer<T>(bytes[index]) << (index * 8);
        return value;
    }

    std::uint32_t page_count(std::uint64_t pages)
    {
        return static_cast<std::uint32_t>(std::min<std::uint64_t>(
            pages, std::numeric_limits<std::uint32_t>::max()));
    }

    class LegacySnapshot {
    public:
        explicit LegacySnapshot(std::size_t capacity)
            : capacity_ { capacity }
        {
            bytes_.reserve(std::min(capacity, std::size_t { 16'384 }));
        }

        bool append(std::span<const std::byte> data)
        {
            if (data.size() > remaining())
                return false;
            bytes_.insert(bytes_.end(), data.begin(), data.end());
            return true;
        }
        [[nodiscard]] std::size_t remaining() const { return capacity_ - bytes_.size(); }
        [[nodiscard]] std::span<const std::byte> bytes() const { return bytes_; }

    private:
        std::size_t capacity_;
        std::vector<std::byte> bytes_;
    };

    bool is_code(const AddressSpace64& memory, std::uint64_t address)
    {
        return address != 0 && (address & 3U) == 0 &&
               memory.accessible(address, 4, MemoryPermission::Execute);
    }

    struct UserFrame {
        std::uint64_t code;
        std::uint64_t stack;
    };

    std::vector<UserFrame> user_frames(const AddressSpace64& memory, const Arm64State& state)
    {
        std::vector<UserFrame> frames;
        if (!is_code(memory, state.pc) || state.sp == 0 ||
            state.sp >= AddressSpace64::user_address_end)
            return frames;
        const auto stack = memory.region_at_or_after(state.sp);
        if (!stack || stack->address > state.sp ||
            !has_permission(stack->permissions, MemoryPermission::Read) ||
            has_permission(stack->permissions, MemoryPermission::Execute))
            return frames;
        frames.push_back({ state.pc, state.sp });
        auto frame = state.x[29];
        auto link = state.x[30];
        auto lower = state.sp;
        while (frames.size() < maximum_frames && frame >= lower &&
               frame <= stack->end - 16 &&
               (frame & 7U) == 0 && link >= 4 && is_code(memory, link - 4)) {
            frames.push_back({ link, frame });
            const auto next = resident_value<std::uint64_t>(memory, frame);
            const auto saved_link = resident_value<std::uint64_t>(memory, frame + 8);
            if (!next || !saved_link || *next <= frame)
                break;
            lower = frame + 16;
            frame = *next;
            link = *saved_link;
        }
        return frames;
    }

    bool image_uuid_matches(const AddressSpace64& memory, std::uint64_t image,
        std::span<const std::byte, 16> uuid)
    {
        // Accept a UUID only if it belongs to a resident Mach-O image header.
        // A malformed dyld table must not relabel arbitrary guest bytes.
        constexpr std::uint32_t macho64 = 0xfeedfacf;
        constexpr std::uint32_t lc_uuid = 0x1b;
        constexpr std::size_t header_size = 32;
        constexpr std::uint32_t maximum_commands_size = 1U << 20;
        if (image >= AddressSpace64::user_address_end - header_size ||
            resident_value<std::uint32_t>(memory, image) != macho64)
            return false;
        const auto count = resident_value<std::uint32_t>(memory, image + 16);
        const auto size = resident_value<std::uint32_t>(memory, image + 20);
        if (!count || !size || *size > maximum_commands_size || *count > 1024)
            return false;
        auto command = image + header_size;
        const auto end = command + *size;
        for (std::uint32_t index = 0; index < *count && end - command >= 8; ++index) {
            const auto type = resident_value<std::uint32_t>(memory, command);
            const auto length = resident_value<std::uint32_t>(memory, command + 4);
            if (!type || !length || *length < 8 || *length > end - command)
                break;
            if (*type == lc_uuid && *length == uuid_record_size) {
                std::array<std::byte, 16> actual { };
                return memory.copy_resident(command + 8, actual) &&
                       std::ranges::equal(actual, uuid);
            }
            command += *length;
        }
        return false;
    }

    struct DyldLoadInfo {
        std::array<std::byte, 16> cache_uuid { };
        std::uint64_t slide { };
        std::vector<std::byte> images;
        bool too_large { };
    };

    DyldLoadInfo load_info(const AddressSpace64& memory, std::uint64_t address,
        std::size_t capacity, bool include_images)
    {
        DyldLoadInfo info;
        if (address == 0 || address >= AddressSpace64::user_address_end - 0xb0)
            return info;
        const auto version = resident_value<std::uint32_t>(memory, address);
        if (!version || *version < 8)
            return info;
        if (*version >= 12)
            info.slide = resident_value<std::uint64_t>(memory, address + 0x98).value_or(0);
        if (*version >= 13) {
            std::array<std::byte, 16> cache_uuid { };
            if (memory.copy_resident(address + 0xa0, cache_uuid))
                info.cache_uuid = cache_uuid;
        }
        if (!include_images)
            return info;
        const auto count = resident_value<std::uint64_t>(memory, address + 0x58).value_or(0);
        const auto array = resident_value<std::uint64_t>(memory, address + 0x60).value_or(0);
        if (count == 0 || array == 0 || array >= AddressSpace64::user_address_end ||
            count > (AddressSpace64::user_address_end - array) / uuid_record_size)
            return info;
        if (count > capacity / uuid_record_size) {
            info.too_large = true;
            return info;
        }
        info.images.resize(count * uuid_record_size);
        if (!memory.copy_resident(array, info.images)) {
            info.images.clear();
            return info;
        }
        for (std::size_t index = 0; index < count; ++index) {
            const auto offset = index * uuid_record_size;
            const auto image = resident_value<std::uint64_t>(memory, array + offset);
            if (!image || !image_uuid_matches(memory, *image,
                    std::span<const std::byte> { info.images }.subspan(offset + 8).first<16>())) {
                info.images.clear();
                break;
            }
        }
        return info;
    }

    bool append_thread(LegacySnapshot& snapshot, const XnuThreadStatistics& statistics,
        std::uint64_t identifier, const AddressSpace64& memory, const Arm64State& state,
        DarwinVersion version)
    {
        // Packed thread_snapshot gained QoS, I/O counters and a name in
        // Darwin 14, followed by requested QoS and padding in Darwin 15.
        std::array<std::byte, 316> storage {};
        const auto size = version >= DarwinGeneration::Ios9 ? 316U
            : version >= DarwinGeneration::Ios8 ? 311U : 69U;
        auto record = std::span { storage }.first(size);
        if (record.size() > snapshot.remaining())
            return false;
        const auto frames = user_frames(memory, state);
        if (frames.size() > (snapshot.remaining() - record.size()) / 16)
            return false;
        const auto& scheduling = statistics.scheduling;
        auto flags = (scheduling.state == XnuThreadState::Running ||
                         scheduling.state == XnuThreadState::Runnable)
                         ? 4U : 1U; // TH_RUN / TH_WAIT.
        flags |= statistics.suspend_count != 0 ? 2U : 0U;
        flags |= statistics.uninterruptible ? 8U : 0U;
        put(record, 0, thread_magic);
        put(record, 8, static_cast<std::uint32_t>(frames.size()));
        put(record, 28, identifier);
        put(record, 36, statistics.user_ticks);
        put(record, 52, flags);
        put(record, 56, static_cast<std::uint32_t>(scheduling.base_priority));
        put(record, 60, static_cast<std::uint32_t>(scheduling.scheduled_priority));
        record[68] = std::byte { user64 };
        if (version >= DarwinGeneration::Ios8)
            record[69] = static_cast<std::byte>(scheduling.requested_qos.tier);
        if (version >= DarwinGeneration::Ios9)
            record[70] = static_cast<std::byte>(scheduling.requested_qos.tier);
        static_cast<void>(snapshot.append(record));
        for (const auto& frame : frames) {
            std::array<std::byte, 16> bytes { };
            put(bytes, 0, frame.code);
            put(bytes, 8, frame.stack);
            static_cast<void>(snapshot.append(bytes));
        }
        return true;
    }
} // namespace

Arm64DarwinKernel::ReturnValue Arm64DarwinKernel::stack_snapshot(
    const Cpu64& cpu, const Arguments& args)
{
    namespace error = darwin::error;
    if (current_posix_identity().effective_uid != 0)
        return ReturnValue::failure(error::operation_not_permitted);
    constexpr unsigned max_bytes = 8U * 1024U * 1024U;
    const auto capacity = static_cast<std::uint32_t>(args[2]);
    if (capacity == 0 || capacity > max_bytes)
        return ReturnValue::failure(error::invalid_argument);
    const auto flags = static_cast<std::uint32_t>(args[3]);
    if (shared_state_->darwin_version < DarwinGeneration::Ios7 ||
        (flags & ~(save_loadinfo | global_memory)) != 0 || !scheduler_ ||
        !diagnostic_task_query_)
        return ReturnValue::failure(error::not_supported);
    const auto selected = std::bit_cast<std::int32_t>(static_cast<std::uint32_t>(args[0]));
    const XnuThreadId caller { pid(), current_thread_slot_ };
    try {
        LegacySnapshot snapshot(capacity);
        bool truncated = false;
        {
            const std::lock_guard lock { shared_state_->mach_mutex };
            if ((flags & global_memory) != 0) {
                std::vector<const AddressSpace64*> spaces;
                for (const auto& [_, memory] : shared_state_->arm64_task_address_spaces)
                    spaces.push_back(memory);
                const auto memory = AddressSpace64::resident_page_categories(spaces);
                // The stock N51 kernel accounts physical pages in 4 KiB units.
                const auto total = shared_state_->device_ram_bytes / AddressSpace64::page_size;
                std::array<std::byte, 61> record { };
                put(record, 0, memory_magic);
                put(record, 4, page_count(total - std::min<std::uint64_t>(total, memory.total)));
                put(record, 8, page_count(memory.total));
                put(record, 16, page_count(memory.purgeable));
                put(record, 32, page_count(memory.file_backed));
                // There are no guest pager, inactive, wired, or compressed lists.
                // Leave the native pressure-history validity byte clear.
                truncated = !snapshot.append(record);
            }
            for (const auto& [task, record] : shared_state_->processes) {
                if (truncated)
                    break;
                if (record.exited || (selected != -1 && static_cast<std::uint32_t>(selected) != task))
                    continue;
                const auto memory = shared_state_->arm64_task_address_spaces.find(task);
                const auto threads = shared_state_->task_thread_port_objects.find(task);
                const auto task_state = diagnostic_task_query_(task, 0);
                const auto statistics = scheduler_->task_statistics(task, false);
                if (memory == shared_state_->arm64_task_address_spaces.end() ||
                    threads == shared_state_->task_thread_port_objects.end() ||
                    !task_state || !statistics)
                    return ReturnValue::failure(error::not_supported);

                const bool extended = shared_state_->darwin_version >= DarwinGeneration::Ios8;
                std::array<std::byte, 293> storage {};
                auto task_record = std::span { storage }.first(extended ? 293U : 113U);
                if (snapshot.remaining() < task_record.size()) {
                    truncated = true;
                    break;
                }
                const auto& address_space = *memory->second;
                auto dyld = load_info(address_space, task_state->dyld_image_info,
                    snapshot.remaining() - task_record.size(), (flags & save_loadinfo) != 0);
                if (dyld.too_large) {
                    truncated = true;
                    break;
                }
                put(task_record, 0, task_magic);
                put(task_record, 4, task);
                put(task_record, 8, record.incarnation);
                put(task_record, 16, statistics->terminated_user_ticks);
                std::ranges::copy(dyld.cache_uuid, task_record.begin() + 32);
                put(task_record, 48, dyld.slide);
                put(task_record, 56, static_cast<std::uint32_t>(dyld.images.size() / uuid_record_size));
                put(task_record, 60, record.task_user_stop_count + record.task_legacy_stop_count);
                put(task_record, 64, page_count(address_space.resident_page_count()));
                const auto events = address_space.task_vm_events().snapshot();
                put(task_record, 68, events.faults);
                put(task_record, 72, events.pageins);
                put(task_record, 76, events.cow_faults);
                auto task_flags = user64 | kernel64;
                task_flags |= record.pid_suspended ? 0x10U : 0U;
                put(task_record, 80, task_flags);
                auto name = std::as_bytes(std::span { record.command.data(),
                    std::min(record.command.size(), std::size_t { 16 }) });
                if (extended) {
                    put(task_record, 84, record.start_wall_nanoseconds / 1'000'000'000U);
                    put(task_record, 92, record.start_wall_nanoseconds % 1'000'000'000U / 1000U);
                }
                std::ranges::copy(name, task_record.begin() + (extended ? 100 : 84));
                static_cast<void>(snapshot.append(task_record));
                static_cast<void>(snapshot.append(dyld.images));
                for (const auto& [slot, object] : threads->second) {
                    const XnuThreadId thread { task, slot };
                    const auto thread_statistics = scheduler_->statistics(
                        thread, thread == caller ? cpu.pending_slice_ticks() : 0);
                    const Arm64State* state = &cpu.state();
                    if (thread != caller) {
                        const auto context = diagnostic_task_query_(task, slot);
                        state = context ? context->thread_state : nullptr;
                    }
                    if (!thread_statistics || !state)
                        return ReturnValue::failure(error::not_supported);
                    const auto identifier =
                        object / KernelSharedState::synthetic_mach_object_stride;
                    if (!append_thread(snapshot, *thread_statistics, identifier, address_space, *state,
                            shared_state_->darwin_version)) {
                        truncated = true;
                        break;
                    }
                }
            }
        }
        if (snapshot.bytes().empty())
            return ReturnValue::failure(error::no_entry);
        if (!memory_.copy_to_user(args[1], snapshot.bytes()))
            return ReturnValue::failure(error::bad_address);
        return truncated ? ReturnValue::failure(error::no_space_on_device)
                         : ReturnValue { snapshot.bytes().size() };
    } catch (const std::bad_alloc&) {
        return ReturnValue::failure(error::no_memory);
    }
}
} // namespace ilemu
