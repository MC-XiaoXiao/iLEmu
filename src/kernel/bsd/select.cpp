/* SPDX-License-Identifier: MPL-2.0 */
// XNU bsd/kern/sys_generic.c: select and pselect share descriptor scanning;
// pselect installs its temporary mask atomically with entering the wait.
#include "kernel/kernel.hpp"
#include "kernel/darwin_abi.hpp"
#include "support.hpp"
#include <limits>

namespace ilemu {

void CompatibilityKernel::dispatch_bsd_select(Cpu& cpu, std::uint32_t number)
{
    auto& registers = cpu.registers();
    const bool pselect = number == 394U;
    std::optional<std::uint64_t> timeout_deadline;
    bool poll_only { };
    if (registers[4] != 0U) {
        const auto seconds_word = memory_.read32(registers[4]);
        const auto fraction_word = memory_.read32(registers[4] + 4U);
        if (!seconds_word || !fraction_word) {
            bsd_error(cpu, darwin::error::bad_address);
            return;
        }
        const auto seconds = static_cast<std::int32_t>(*seconds_word);
        const auto fraction = static_cast<std::int32_t>(*fraction_word);
        const auto fraction_limit = pselect ? 1'000'000'000U : 1'000'000U;
        if (seconds < 0 || fraction < 0 ||
            static_cast<std::uint32_t>(fraction) >= fraction_limit) {
            bsd_error(cpu, darwin::error::invalid_argument);
            return;
        }
        const auto duration = static_cast<std::uint64_t>(seconds) * 1'000'000'000ULL +
            static_cast<std::uint64_t>(fraction) * (pselect ? 1ULL : 1'000ULL);
        poll_only = duration == 0U;
        const auto now = shared_state_->clock.now();
        timeout_deadline = duration > std::numeric_limits<std::uint64_t>::max() - now
            ? std::numeric_limits<std::uint64_t>::max() : now + duration;
    }
    const bool temporary_mask = pselect && registers[5] != 0U;
    if (temporary_mask) {
        const auto mask = memory_.read32(registers[5]);
        if (!mask) {
            bsd_error(cpu, darwin::error::bad_address);
            return;
        }
        signal_state_.suspend(cpu.processor_id(), *mask);
    }
    const auto descriptor_count = registers[0];
    if (descriptor_count > 1024U) {
        if (temporary_mask)
            signal_state_.resume(cpu.processor_id());
        bsd_error(cpu, bsd_support::invalid_argument);
        return;
    }
    const auto words = (descriptor_count + 31U) / 32U;
    PendingSelect pending;
    pending.descriptor_count = descriptor_count;
    pending.read_address = registers[1];
    pending.write_address = registers[2];
    pending.exception_address = registers[3];
    pending.deadline = timeout_deadline;
    pending.temporary_mask = temporary_mask;
    for (const auto& [address, bits] : {
             std::pair { pending.read_address, &pending.read_words },
             std::pair { pending.write_address, &pending.write_words },
             std::pair { pending.exception_address, &pending.exception_words } }) {
        bits->resize(words);
        if (address == 0U)
            continue;
        for (std::uint32_t word = 0; word < words; ++word) {
            const auto value = memory_.read32(address + word * 4U);
            if (!value) {
                if (temporary_mask)
                    signal_state_.resume(cpu.processor_id());
                bsd_error(cpu, bsd_support::bad_address);
                return;
            }
            (*bits)[word] = *value;
        }
    }
    auto& record = thread_wait_record(cpu.processor_id());
    PendingMultiplex multiplex;
    multiplex.invocation = std::move(pending);
    record.continuation = std::move(multiplex);
    begin_multiplex_wait(cpu, WaitKind::Select, poll_only);
}

} // namespace ilemu
