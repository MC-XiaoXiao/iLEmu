// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "../transport/kernel_reply.hpp"
#include "kernel/mach_arm_thread_state.hpp"
#include "mach/thread_act_mig_ids.hpp"

namespace ilemu::thread_mig {

// XNU thread_act.defs: register state is a counted array of natural_t.
class State {
    using Owner = std::pair<std::uint32_t, std::uint32_t>;
    using Routine = xnu::mig::thread_act::Routine;
    static constexpr auto get_id = xnu::mig::thread_act::id(Routine::thread_get_state);
    static constexpr auto act_get_id = xnu::mig::thread_act::id(Routine::act_get_state);
    static constexpr auto set_id = xnu::mig::thread_act::id(Routine::thread_set_state);
    static constexpr auto act_id = xnu::mig::thread_act::id(Routine::act_set_state);
    static constexpr auto maximum_state_words = darwin::arm_thread::maximum_state_word_count;
    static constexpr std::uint32_t maximum_request_size = 40U + 4U * maximum_state_words;
    static constexpr auto payload_words = 4U + maximum_state_words;

    static bool gets_state(std::uint32_t id)
    { return id == get_id || id == act_get_id; }

public:
    static bool handles(std::uint32_t id)
    { return gets_state(id) || id == set_id || id == act_id; }

    static bool handles_arm64_get(std::uint32_t id)
    { return id == get_id; }

    template <typename Query>
    static std::optional<std::uint32_t> dispatch_arm64_get_locked(
        KernelSharedState& state, const ProcessContext& process,
        KernelSharedState::MachMessage& request, const Query& query)
    {
        using namespace darwin::arm_thread;
        using mach_support::read_little_word;
        const auto reply = [&](const Result& result) {
            return mach_ipc::enqueue_kernel_reply_locked(
                state, request, get_id, result.payload());
        };
        const auto bytes = std::span { request.bytes };
        if (!valid_state_envelope(bytes) || bytes.size() != 40U)
            return reply(Result { darwin::mig::bad_arguments });

        const auto thread = mach_support::find_thread_owner(
            state, request.destination);
        const auto reply_port = request.reply_object
            ? state.mach_port_objects.lookup(*request.reply_object)
            : std::nullopt;
        if (read_little_word(bytes, 32U) != general_state64_flavor ||
            read_little_word(bytes, 36U) < general_state64_word_count ||
            request.destination_send_object != request.destination ||
            !thread || thread->first != process.pid ||
            !reply_port || reply_port->receive_owner != process.pid) {
            return reply(Result { darwin::mach::invalid_argument });
        }
        const auto* registers = query(thread->second);
        if (!registers)
            return reply(Result { darwin::mach::invalid_argument });

        Result result;
        result.words[3] = general_state64_word_count;
        result.count = 4U + general_state64_word_count;
        auto word = result.words.begin() + 4U;
        const auto write_register = [&](std::uint64_t value) {
            *word++ = static_cast<std::uint32_t>(value);
            *word++ = static_cast<std::uint32_t>(value >> 32U);
        };
        for (const auto value : registers->x)
            write_register(value);
        write_register(registers->sp);
        write_register(registers->pc);
        *word = registers->pstate;
        return reply(result);
    }

    template <typename Processor, typename Query, typename Update>
    static std::optional<std::uint32_t> dispatch_locked(Processor& cpu,
        KernelSharedState& state, const ProcessContext& process,
        std::uint32_t object, KernelSharedState::MachMessage& request,
        const Query& query, const Update& update, std::unique_lock<std::mutex>& lock)
    {
        const auto id = mach_support::read_little_word(request.bytes, 20U);
        const auto result = evaluate_locked(cpu, state, process, object,
            id, request.bytes, query, update, lock);
        return mach_ipc::enqueue_kernel_reply_locked(state, request, id, result.payload());
    }

    template <typename Processor, typename Query, typename Update>
    static std::optional<std::uint32_t> try_synchronous_locked(AddressSpace& memory,
        Processor& cpu, KernelSharedState& state, const ProcessContext& process,
        std::span<const std::uint32_t> registers, std::uint32_t bits,
        std::uint32_t reply_name, std::uint32_t receive_address, std::uint32_t id,
        const Query& query, const Update& update, std::unique_lock<std::mutex>& lock)
    {
        const auto size = registers[2];
        if (size < 40U || size > maximum_request_size)
            return std::nullopt;
        std::optional<Owner> owner;
        const auto destination = mach_ipc::validate_kernel_rpc_locked(memory, state,
            process, registers, bits, reply_name, size, 44U, false,
            [&](std::uint32_t object) {
                owner = mach_support::find_thread_owner(state, object);
                return owner.has_value();
            });
        if (!destination)
            return std::nullopt;
        std::array<std::byte, maximum_request_size> storage;
        const auto bytes = std::span { storage }.first(size);
        if (!memory.copy_out(registers[0], bytes) ||
            mach_support::read_little_word(bytes, 16U) != 0U)
            return std::nullopt;
        const auto flavor = mach_support::read_little_word(bytes, 32U);
        const auto count = mach_support::read_little_word(bytes, 36U);
        const auto output_count = gets_state(id) && size == 40U
            ? darwin::arm_thread::reply_word_count(flavor, count) : 0U;
        const auto reply_size = mach_ipc::rpc_reply_size(state, registers,
            output_count ? 40U + 4U * output_count : 36U);
        // Preflight before any update: falling back must not apply it twice.
        if (registers[3] < reply_size ||
            !memory.accessible(receive_address, reply_size, MemoryPermission::Write))
            return std::nullopt;
        state.mach_port_objects.make_send_once(destination->reply_object);
        const auto result = evaluate_locked(cpu, state, process,
            destination->task_object, id, bytes, query, update, lock, owner);
        return mach_ipc::copyout_kernel_reply_locked<payload_words>(memory, state,
            receive_address, registers, destination->reply_object, id, result.payload());
    }

private:
    struct Result {
        std::array<std::uint32_t, payload_words> words { 0U, 1U };
        std::size_t count { 3U };
        explicit Result(std::uint32_t error = 0U) { words[2] = error; }
        std::span<const std::uint32_t> payload() const
        { return std::span { words }.first(count); }
    };

    static bool valid_state_envelope(std::span<const std::byte> bytes)
    {
        return bytes.size() >= 40U &&
               (mach_support::read_little_word(bytes, 0U) &
                   darwin::mig_wire::message_complex_bit) == 0U;
    }

    template <typename Processor, typename Query, typename Update>
    static Result evaluate_locked(Processor& cpu, KernelSharedState& state,
        const ProcessContext& process, std::uint32_t object, std::uint32_t id,
        std::span<const std::byte> bytes, const Query& query, const Update& update,
        std::unique_lock<std::mutex>& lock, std::optional<Owner> owner = std::nullopt)
    {
        using namespace mach_support;
        if (!valid_state_envelope(bytes))
            return Result { darwin::mig::bad_arguments };
        const auto count = read_little_word(bytes, 36U);
        if (gets_state(id) ? bytes.size() != 40U
                         : count > maximum_state_words || bytes.size() != 40U + 4U * count)
            return Result { darwin::mig::bad_arguments };
        if (!owner)
            owner = find_thread_owner(state, object);
        const auto flavor = read_little_word(bytes, 32U);
        const auto output_count = darwin::arm_thread::reply_word_count(flavor, count);
        if (!owner || output_count == 0U)
            return Result { darwin::mach::invalid_argument };
        const auto current = owner->first == process.pid && owner->second == cpu.processor_id();
        const auto register_count = darwin::arm_thread::transfer_word_count(flavor, count);
        // act_{get,set}_state explicitly exclude current_thread().
        if ((id == act_get_id || id == act_id) && current)
            return Result { darwin::mach::invalid_argument };
        // The owner and request have been copied. A remote register access
        // may wait for a worker that itself needs mach_mutex to retire a trap.
        struct Relock {
            std::unique_lock<std::mutex>& lock;
            ~Relock() { if (!lock.owns_lock()) lock.lock(); }
        } relock { lock };
        if (owner->first != process.pid)
            lock.unlock();
        if (!gets_state(id)) {
            std::array<std::uint32_t, darwin::arm_thread::floating_state_word_count> requested;
            for (std::size_t i = 0; i < register_count; ++i)
                requested[i] = read_little_word(bytes, 40U + 4U * i);
            return Result { update && update(owner->first, owner->second, flavor,
                    std::span { requested }.first(register_count))
                    ? darwin::mach::success : darwin::mach::invalid_argument };
        }
        Result result;
        result.words[3] = output_count;
        result.count = 4U + output_count;
        auto output = std::span { result.words }.subspan(4U, output_count);
        const auto registers = output.first(register_count);
        const auto success = query
            ? query(owner->first, owner->second, flavor, registers)
            : current && darwin::arm_thread::read_state(cpu, flavor, registers);
        if (!success)
            return Result { darwin::mach::invalid_argument };
        return result;
    }
};
} // namespace ilemu::thread_mig
