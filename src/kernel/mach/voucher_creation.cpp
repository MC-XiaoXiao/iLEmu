// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Shared voucher creation for the host MIG request and direct Mach trap.

#include "kernel/kernel.hpp"

#include "kernel/darwin_abi.hpp"
#include "kernel/kernel_mach_task_identity.hpp"

#include <mutex>
#include <utility>

#include "support.hpp"
#include "voucher_creation.hpp"

namespace ilemu {

KernelSharedState::InternedVoucher KernelSharedState::intern_mach_voucher_locked(
    MachVoucherState voucher)
{
    if (voucher.empty())
        return { };
    for (const auto& [object, value] : mach_vouchers)
        if (value == voucher)
            return { object, false };
    const auto object = allocate_mach_object();
    if (!mach_port_objects.create(object))
        return { };
    mach_vouchers.emplace(object, std::move(voucher));
    return { object, true };
}

mach_voucher::Creation mach_voucher::create_locked(KernelSharedState& state,
    const ProcessContext& process, std::span<const std::byte> recipes)
{
    MachVoucherState voucher;
    const auto result = voucher.create(recipes,
        [&](std::uint32_t name) -> const MachVoucherState* {
            const auto object = mach_support::resolve_name_with_right(
                state, process.pid, name, xnu::ipc::Right::Send);
            if (!object)
                return nullptr;
            const auto found = state.mach_vouchers.find(*object);
            return found == state.mach_vouchers.end()
                ? nullptr : &found->second;
        }, state.mach_vouchers, state.next_activity_id,
        process.pid, process.execution_policy->importance());
    if (result != darwin::mach::success)
        return { result, {} };

    // XNU's all-default voucher is MACH_VOUCHER_NULL.
    if (voucher.empty())
        return { darwin::mach::success, {} };

    const auto interned = state.intern_mach_voucher_locked(std::move(voucher));
    return { interned.object ? darwin::mach::success : darwin::mach::resource_shortage,
        interned };
}

CompatibilityKernel::MachVoucherCreation CompatibilityKernel::create_mach_voucher(
    std::uint32_t host_name, std::span<const std::byte> recipes)
{
    std::lock_guard mach_lock { shared_state_->mach_mutex };
    const auto host_object = mach_support::resolve_name_with_right(
        *shared_state_, process_.pid, host_name, xnu::ipc::Right::Send);
    if (!host_object ||
        *host_object != mach_task_identity::initial_host_self_name)
        return { darwin::mach::invalid_argument, 0 };

    const auto [error, interned] = mach_voucher::create_locked(*shared_state_, process_, recipes);
    if (error || !interned.object)
        return { error, 0 };
    const auto object = interned.object;
    const auto created = interned.created;
    const auto name = shared_state_->mach_namespaces.copyout(
        process_.pid, object, xnu::ipc::type_mask(xnu::ipc::Right::Send))
                          .value_or(0);
    if (!name && created) {
        shared_state_->mach_vouchers.erase(object);
        static_cast<void>(shared_state_->mach_port_objects.erase(object));
    }
    return { name ? darwin::mach::success : darwin::mach::resource_shortage,
        name };
}

} // namespace ilemu
