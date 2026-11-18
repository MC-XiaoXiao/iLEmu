// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once
#include "mach/clock_mig_ids.hpp"
#include "mach/mach_host_mig_ids.hpp"
#include "mach/mach_port_mig_ids.hpp"
#include "mach/task_mig_ids.hpp"
#include "mach/thread_act_mig_ids.hpp"
#include "mach/vm_map_mig_ids.hpp"
#include "mach/host_priv_mig_ids.hpp"
#include "mach/mach_voucher_mig_ids.hpp"
#include "mach/processor_set_mig_ids.hpp"
#include <array>
#include <cstdint>

namespace ilemu::mach_ipc {
enum class KobjectRoutine {
    Unknown,
    HostLegacy,
    HostSpecial,
    Voucher,
    Processor,
    ExceptionPorts,
    ThreadLifecycle,
    TaskLegacy,
    Semaphore,
    VmInherit,
    VmCopy,
    VmRead,
    VmPurgable,
    VmMemoryEntry,
    VmMap,
    VmRemap,
    VmRegion,

    Clock,
    HostServices,
    HostInformation,
    VmAllocate,
    VmDeallocate,
    VmProtect,
    PortQueries,
    PortRights,
    PortLifecycle,
    PortGuarded,
    PortContext,
    PortMembership,
    PortAttributes,
    PortNotifications,
    TaskTrace,
    TaskInformation,
    TaskEnumeration,
    TaskSpecial,
    TaskLifecycle,
    ThreadInformation,
    ThreadState,
    ThreadPolicy,
};

// ipc_kobject.c: one immutable MIG hash lookup precedes conversion by the routine.
inline KobjectRoutine kobject_routine(std::uint32_t identifier)
{
    struct Bucket {
        std::uint32_t identifier {};
        KobjectRoutine routine { KobjectRoutine::Unknown };
    };
    static constexpr auto buckets = [] {
        std::array<Bucket, 256> result {};
        const auto add = [&](std::uint32_t id, KobjectRoutine routine) {
            auto index = (id * 2654435761U) >> 24U;
            while (result[index].routine != KobjectRoutine::Unknown)
                index = (index + 1U) & 255U;
            result[index] = { id, routine };
        };
        add(xnu::mig::clock::id(xnu::mig::clock::Routine::clock_get_time), KobjectRoutine::Clock);
        add(xnu::mig::clock::id(xnu::mig::clock::Routine::clock_get_attributes), KobjectRoutine::Clock);
        add(xnu::mig::clock::id(xnu::mig::clock::Routine::clock_alarm), KobjectRoutine::Clock);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_get_io_master), KobjectRoutine::HostServices);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_get_clock_service), KobjectRoutine::HostServices);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_info), KobjectRoutine::HostInformation);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_statistics), KobjectRoutine::HostInformation);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_statistics64), KobjectRoutine::HostInformation);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_page_size), KobjectRoutine::HostInformation);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_allocate), KobjectRoutine::VmAllocate);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_deallocate), KobjectRoutine::VmDeallocate);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_protect), KobjectRoutine::VmProtect);
        add(4800U, KobjectRoutine::VmAllocate);
        add(4801U, KobjectRoutine::VmDeallocate);
        add(4802U, KobjectRoutine::VmProtect);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_names), KobjectRoutine::PortQueries);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_type), KobjectRoutine::PortQueries);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_get_refs), KobjectRoutine::PortQueries);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_get_set_status), KobjectRoutine::PortQueries);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_insert_right), KobjectRoutine::PortRights);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_extract_right), KobjectRoutine::PortRights);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_rename), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_allocate_name), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_allocate), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_destroy), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_deallocate), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_mod_refs), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_set_mscount), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_set_seqno), KobjectRoutine::PortLifecycle);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_construct), KobjectRoutine::PortGuarded);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_guard), KobjectRoutine::PortGuarded);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_unguard), KobjectRoutine::PortGuarded);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_move_member), KobjectRoutine::PortMembership);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_insert_member), KobjectRoutine::PortMembership);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_extract_member), KobjectRoutine::PortMembership);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_get_attributes), KobjectRoutine::PortAttributes);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_set_attributes), KobjectRoutine::PortAttributes);
        add(xnu::mig::mach_port::id(xnu::mig::mach_port::Routine::mach_port_request_notification), KobjectRoutine::PortNotifications);
        add(3228U, KobjectRoutine::PortContext);
        add(3229U, KobjectRoutine::PortContext);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_set_info), KobjectRoutine::TaskTrace);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_info), KobjectRoutine::TaskInformation);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_threads), KobjectRoutine::TaskEnumeration);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_get_special_port), KobjectRoutine::TaskSpecial);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_set_special_port), KobjectRoutine::TaskSpecial);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_terminate), KobjectRoutine::TaskLifecycle);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_suspend), KobjectRoutine::TaskLifecycle);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_resume), KobjectRoutine::TaskLifecycle);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_suspend2), KobjectRoutine::TaskLifecycle);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_resume2), KobjectRoutine::TaskLifecycle);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_info), KobjectRoutine::ThreadInformation);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_get_state), KobjectRoutine::ThreadState);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::act_get_state), KobjectRoutine::ThreadState);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_set_state), KobjectRoutine::ThreadState);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::act_set_state), KobjectRoutine::ThreadState);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_policy), KobjectRoutine::ThreadPolicy);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_policy_set), KobjectRoutine::ThreadPolicy);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_policy_get), KobjectRoutine::ThreadPolicy);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_request_notification), KobjectRoutine::HostLegacy);
        add(xnu::mig::mach_host::id(xnu::mig::mach_host::Routine::host_create_mach_voucher), KobjectRoutine::HostLegacy);
        add(xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_get_special_port), KobjectRoutine::HostSpecial);
        add(xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_set_special_port), KobjectRoutine::HostSpecial);
        add(xnu::mig::mach_voucher::id(xnu::mig::mach_voucher::Routine::extract_attr_content), KobjectRoutine::Voucher);
        add(xnu::mig::mach_voucher::id(xnu::mig::mach_voucher::Routine::extract_attr_recipe), KobjectRoutine::Voucher);
        add(xnu::mig::mach_voucher::id(xnu::mig::mach_voucher::Routine::attr_command), KobjectRoutine::Voucher);
        add(xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_processor_sets), KobjectRoutine::Processor);
        add(xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_processor_set_priv), KobjectRoutine::Processor);
        add(xnu::mig::processor_set::id(xnu::mig::processor_set::Routine::processor_set_tasks), KobjectRoutine::Processor);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_set_exception_ports), KobjectRoutine::ExceptionPorts);
        add(xnu::mig::task::id(xnu::mig::task::Routine::task_get_exception_ports), KobjectRoutine::ExceptionPorts);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_set_exception_ports), KobjectRoutine::ExceptionPorts);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_get_exception_ports), KobjectRoutine::ExceptionPorts);
        add(xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_set_exception_ports), KobjectRoutine::ExceptionPorts);
        add(xnu::mig::host_priv::id(xnu::mig::host_priv::Routine::host_get_exception_ports), KobjectRoutine::ExceptionPorts);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_terminate), KobjectRoutine::ThreadLifecycle);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_suspend), KobjectRoutine::ThreadLifecycle);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_resume), KobjectRoutine::ThreadLifecycle);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_abort), KobjectRoutine::ThreadLifecycle);
        add(xnu::mig::thread_act::id(xnu::mig::thread_act::Routine::thread_abort_safely), KobjectRoutine::ThreadLifecycle);
        add(xnu::mig::task::id(xnu::mig::task::Routine::mach_ports_register), KobjectRoutine::TaskLegacy);
        add(xnu::mig::task::id(xnu::mig::task::Routine::mach_ports_lookup), KobjectRoutine::TaskLegacy);
        add(xnu::mig::task::id(xnu::mig::task::Routine::thread_create), KobjectRoutine::TaskLegacy);
        add(xnu::mig::task::id(xnu::mig::task::Routine::thread_create_running), KobjectRoutine::TaskLegacy);
        add(xnu::mig::task::id(xnu::mig::task::Routine::semaphore_destroy), KobjectRoutine::Semaphore);
        add(xnu::mig::task::id(xnu::mig::task::Routine::semaphore_create), KobjectRoutine::Semaphore);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_inherit), KobjectRoutine::VmInherit);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_copy), KobjectRoutine::VmCopy);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_read), KobjectRoutine::VmRead);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_purgable_control), KobjectRoutine::VmPurgable);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::mach_make_memory_entry_64), KobjectRoutine::VmMemoryEntry);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_map), KobjectRoutine::VmMap);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_map_64), KobjectRoutine::VmMap);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_remap), KobjectRoutine::VmRemap);
        add(xnu::mig::vm_map::id(xnu::mig::vm_map::Routine::vm_region_64), KobjectRoutine::VmRegion);
        add(4807U, KobjectRoutine::VmCopy);
        add(4804U, KobjectRoutine::VmRead);
        add(4818U, KobjectRoutine::VmPurgable);
        add(4817U, KobjectRoutine::VmMemoryEntry);
        add(4811U, KobjectRoutine::VmMap);
        add(4813U, KobjectRoutine::VmRemap);
        add(4816U, KobjectRoutine::VmRegion);
        add(3800U, KobjectRoutine::VmRegion);
        return result;
    }();
    auto index = (identifier * 2654435761U) >> 24U;
    while (buckets[index].routine != KobjectRoutine::Unknown) {
        if (buckets[index].identifier == identifier)
            return buckets[index].routine;
        index = (index + 1U) & 255U;
    }
    return KobjectRoutine::Unknown;
}
} // namespace ilemu::mach_ipc
