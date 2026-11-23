// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Validate process-policy requests and apply native importance assertions.
// Resource enforcement remains with the corresponding resource providers.
// https://github.com/apple-oss-distributions/xnu/blob/xnu-2422.1.72/bsd/kern/process_policy.c

#include "policy.hpp"
#include "foundation/address_space64.hpp"
#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/darwin_process_policy_abi.hpp"

#include "../../mach/support.hpp"
#include "../security/sandbox.hpp"

#include <array>
#include <cstdint>
#include <mutex>

namespace ilemu {

template <typename Memory, typename Address>
static std::uint32_t change_cpu_monitor(const Memory& memory, Address address,
    const KernelSharedState::ProcessRecord& record)
{
    // The stock libproc SET request supplies a proc_policy_cpuusage_attr_t.
    // Its two uint32_t values and two uint64_t values use this layout on
    // both Darwin ABIs.
    std::array<std::byte, 24> attributes { };
    if (!address || !memory.copy_out(address, attributes))
        return darwin::error::bad_address;
    const auto mode = mach_support::read_little_word(attributes, 0);
    const auto percent = mach_support::read_little_word(attributes, 4) & 0xffU;
    constexpr std::uint32_t notify_exception = 5U;
    constexpr std::uint32_t disable_monitor = 0xffU;
    if (mode != notify_exception || percent != disable_monitor ||
        mach_support::read_little_word(attributes, 16) != 0U ||
        mach_support::read_little_word(attributes, 20) != 0U)
        return darwin::error::not_supported;
    constexpr auto cs_valid = 1U;
    if ((record.code_signing_flags & cs_valid) == 0U ||
        !CodeSignature::has_boolean_entitlement(record.code_signature_entitlements,
            "com.apple.private.kernel.override-cpumon")) {
        // XNU requests default monitoring for an unentitled caller.
        return darwin::error::not_supported;
    }

    // The resource provider starts with monitoring disabled. XNU's
    // authenticated disable succeeds even when the monitor was inactive.
    return 0;
}

template <typename Memory, typename Address>
static std::uint32_t control_impl(Memory& memory, KernelSharedState& state,
    const ProcessContext& caller, Output& output, std::uint32_t scope,
    std::uint32_t action, std::uint32_t policy, std::uint32_t subtype,
    Address attributes, std::int32_t target_pid)
{
    using namespace darwin::process_policy;
    if ((scope != scope_process && scope != scope_thread) ||
        !is_action(action))
        return darwin::error::invalid_argument;

    const auto resolved_pid =
        target_pid == 0 ? caller.pid : static_cast<std::uint32_t>(target_pid);
    std::uint32_t result { };
    {
        std::lock_guard mach_lock { state.mach_mutex };
        const auto target = state.processes.find(resolved_pid);
        if (target_pid < 0 || target == state.processes.end() ||
            target->second.exited)
            return darwin::error::no_such_process;
        auto& record = target->second;
        // Embedded XNU permits the real/effective owner or root to control a
        // process. Credentials belong to the guest, never the host user.
        if (resolved_pid != caller.pid && caller.effective_uid != 0U &&
            caller.uid != 0U &&
            caller.effective_uid != record.effective_uid &&
            caller.uid != record.effective_uid)
            return darwin::error::operation_not_permitted;
        const bool checks_scheduling =
            (policy != policy_boost && policy != policy_resource_usage) ||
            (policy == policy_boost && subtype == boost_donation) ||
            (policy == policy_resource_usage && subtype == 3U &&
                resolved_pid != caller.pid);
        if (checks_scheduling) {
            if (const auto denied = bsd::sandbox::enforce_locked(
                    state, caller.pid, { .operation = "system-sched" }))
                return denied;
        }

        const auto legacy_assertion_error = state.darwin_version == DarwinGeneration::Ios7
            ? darwin::error::value_too_large : darwin::mach::failure;
        switch (policy) {
        case policy_apptype:
            if (scope != scope_process ||
                (subtype >= ios_donate_importance &&
                    subtype <= ios_drop_importance &&
                    (action != action_enable || resolved_pid != caller.pid))) {
                result = darwin::error::invalid_argument;
            } else if (subtype == ios_donate_importance) {
                record.execution_policy->importance()->set_donor(true);
            } else if (subtype == ios_hold_importance || subtype == ios_drop_importance) {
                auto& importance = *record.execution_policy->importance();
                if (!importance.accepts())
                    result = darwin::error::invalid_argument;
                else
                    result = (subtype == ios_hold_importance
                        ? importance.hold_legacy() : importance.drop_legacy())
                        ? 0U : legacy_assertion_error;
            } else if (subtype <= 4U) {
                result = darwin::error::not_supported;
            } else {
                result = darwin::error::invalid_argument;
            }
            break;
        case policy_boost:
            if (scope != scope_process || resolved_pid != caller.pid) {
                result = darwin::error::invalid_argument;
            } else if (subtype == boost_donation && action == action_set) {
                record.execution_policy->importance()->set_donor(true);
            } else if (subtype == boost_important &&
                       (action == action_hold || action == action_drop)) {
                auto& importance = *record.execution_policy->importance();
                if (!importance.accepts())
                    result = darwin::error::invalid_argument;
                else
                    result = (action == action_hold
                        ? importance.hold_legacy() : importance.drop_legacy())
                        ? 0U : legacy_assertion_error;
            } else {
                result = darwin::error::invalid_argument;
            }
            break;
        case policy_background:
        case policy_hardware_access:
            result = darwin::error::not_supported;
            break;
        case policy_resource_starvation:
            result = subtype <= 1U && action == action_restore
                         ? darwin::error::not_supported
                         : darwin::error::invalid_argument;
            break;
        case policy_resource_usage:
            result = subtype <= 6U
                         ? darwin::error::not_supported
                         : darwin::error::invalid_argument;
            if (subtype == 3U && action != action_get && action != action_set &&
                action != action_apply && action != action_restore)
                result = darwin::error::invalid_argument;
            if (subtype == 3U && scope == scope_process && action == action_set &&
                resolved_pid == caller.pid)
                result = change_cpu_monitor(memory, attributes, record);
            break;
        case policy_app_lifecycle:
            result = subtype <= 3U
                         ? darwin::error::not_supported
                         : darwin::error::invalid_argument;
            break;
        default:
            result = darwin::error::invalid_argument;
            break;
        }
    }
    output.write("[process-policy] caller=" + std::to_string(caller.pid) +
                  " target=" + std::to_string(resolved_pid) +
                  " scope=" + std::to_string(scope) +
                  " action=" + std::to_string(action) +
                  " policy=" + std::to_string(policy) +
                  " subtype=" + std::to_string(subtype) +
                  " result=" + std::to_string(result) + "\n");
    return result;
}

std::uint32_t kernel_bsd::process_policy::control(AddressSpace& memory,
    KernelSharedState& state, const ProcessContext& caller, Output& output,
    std::uint32_t scope, std::uint32_t action, std::uint32_t policy,
    std::uint32_t subtype, std::uint32_t attributes, std::int32_t target_pid)
{
    return control_impl(memory, state, caller, output, scope, action, policy,
        subtype, attributes, target_pid);
}

std::uint32_t kernel_bsd::process_policy::control(AddressSpace64& memory,
    KernelSharedState& state, const ProcessContext& caller, Output& output,
    std::uint32_t scope, std::uint32_t action, std::uint32_t policy,
    std::uint32_t subtype, std::uint64_t attributes, std::int32_t target_pid)
{
    return control_impl(memory, state, caller, output, scope, action, policy,
        subtype, attributes, target_pid);
}

bool CompatibilityKernel::dispatch_bsd_process_policy(
    Cpu& cpu, std::uint32_t number)
{
    if (number != darwin::process_policy::syscall_number)
        return false;
    const auto& registers = cpu.registers();
    const auto result = kernel_bsd::process_policy::control(
        memory_, *shared_state_, process_, output_, registers[0], registers[1],
        registers[2], registers[3], registers[4], static_cast<std::int32_t>(registers[5]));
    if (result != 0U)
        bsd_error(cpu, result);
    else
        bsd_success(cpu, 0);
    return true;
}

} // namespace ilemu
