// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve supported sysctl names and numeric object metadata.
//
// Apple public ABI/behavior references (guest profiles may differ):
// https://github.com/apple-oss-distributions/xnu/blob/xnu-792.24.17/bsd/kern/kern_sysctl.c

#include "kernel/darwin_sysctl.hpp"

#include <array>

namespace ilemu::darwin::sysctl {
namespace {

    constexpr std::uint32_t readable = 0x80000000U;
    constexpr std::uint32_t writable = 0x40000000U;
    constexpr std::uint32_t integer_type = 2U;
    constexpr std::uint32_t string_type = 3U;
    constexpr std::uint32_t structure_type = 5U;
    constexpr std::uint32_t quad_type = 4U;

    struct NamedObject {
        std::string_view name;
        std::uint32_t control;
        std::uint32_t selector;
        std::uint32_t kind { readable | integer_type };
        std::string_view format { "I" };
    };

    // Keep this table limited to nodes for which the compatibility kernel has
    // a value handler.
    constexpr std::array named_objects {
        NamedObject {
            "kern.ostype", control_kernel, kernel_operating_system_type,
            readable | string_type, "A" },
        NamedObject {
            "kern.osrelease", control_kernel, kernel_operating_system_release,
            readable | string_type, "A" },
        NamedObject { "kern.osrevision", control_kernel,
            kernel_operating_system_revision },
        NamedObject { "kern.version", control_kernel, kernel_version,
            readable | string_type, "A" },
        NamedObject { "kern.clockrate", control_kernel, kernel_clock_rate,
            readable | structure_type, "S,clockinfo" },
        NamedObject { "kern.maxvnodes", control_kernel, 5,
            readable | writable | integer_type },
        NamedObject { "kern.maxproc", control_kernel, kernel_maximum_processes },
        NamedObject { "kern.maxfiles", control_kernel, 7 },
        NamedObject { "kern.argmax", control_kernel, kernel_argmax },
        NamedObject { "kern.securelevel", control_kernel, kernel_security_level,
            readable | writable | integer_type },
        NamedObject { "kern.hostname", control_kernel, kernel_hostname,
            readable | writable | string_type, "A" },
        NamedObject { "kern.boottime", control_kernel, kernel_boot_time,
            readable | structure_type, "S,timeval" },
        NamedObject { "kern.netboot", control_kernel, kernel_netboot },
        NamedObject { "kern.safeboot", control_kernel, kernel_safeboot },
        NamedObject { "kern.osversion", control_kernel, kernel_build_version,
            readable | string_type, "A" },
        NamedObject { "kern.bootargs", control_kernel, kernel_boot_arguments,
            readable | string_type, "A" },
        NamedObject { "kern.bootsessionuuid", control_kernel,
            kernel_boot_session_uuid, readable | string_type, "A" },
        NamedObject { "kern.monotonicclock_usecs", control_kernel,
            kernel_monotonic_clock_usecs, readable | quad_type, "Q" },
        NamedObject { "hw.machine", control_hardware, hardware_machine,
            readable | string_type, "A" },
        NamedObject { "hw.model", control_hardware, hardware_model,
            readable | string_type, "A" },
        NamedObject { "hw.targettype", control_hardware, hardware_target_type,
            readable | string_type, "A" },
        NamedObject { "hw.ncpu", control_hardware, hardware_cpu_count },
        NamedObject { "hw.byteorder", control_hardware, 4 },
        NamedObject { "hw.physmem", control_hardware, 5 },
        NamedObject { "hw.usermem", control_hardware, 6 },
        NamedObject { "hw.pagesize", control_hardware, 7 },
        NamedObject { "hw.floatingpoint", control_hardware, 11 },
        NamedObject { "hw.vectorunit", control_hardware, 13 },
        NamedObject { "hw.cachelinesize", control_hardware,
            hardware_cache_line },
        NamedObject { "hw.l1icachesize", control_hardware,
            hardware_l1_i_cache_size },
        NamedObject { "hw.l1dcachesize", control_hardware,
            hardware_l1_d_cache_size },
        NamedObject { "hw.l2settings", control_hardware,
            hardware_l2_settings },
        NamedObject { "hw.l2cachesize", control_hardware,
            hardware_l2_cache_size },
        NamedObject { "hw.l3settings", control_hardware,
            hardware_l3_settings },
        NamedObject { "hw.l3cachesize", control_hardware,
            hardware_l3_cache_size },
        NamedObject { "hw.memsize", control_hardware, 24,
            readable | quad_type, "Q" },
        NamedObject { "hw.activecpu", control_hardware,
            hardware_available_cpu },
        NamedObject { "hw.availcpu", control_hardware,
            hardware_available_cpu },
        NamedObject { "hw.physicalcpu", control_hardware,
            hardware_physical_cpu },
        NamedObject { "hw.physicalcpu_max", control_hardware,
            hardware_physical_cpu_max },
        NamedObject { "hw.logicalcpu", control_hardware,
            hardware_logical_cpu },
        NamedObject { "hw.logicalcpu_max", control_hardware,
            hardware_logical_cpu_max },
    };

} // namespace

std::optional<ObjectMetadata> describe_object(
    std::uint32_t control, std::uint32_t selector)
{
    for (const auto& object : named_objects) {
        if (object.control == control && object.selector == selector)
            return ObjectMetadata { object.name, object.kind, object.format };
    }
    return std::nullopt;
}

std::vector<std::byte> encode_object_format(const ObjectMetadata& metadata)
{
    std::vector<std::byte> result(sizeof(metadata.kind) +
                                metadata.format.size() + 1U);
    for (std::size_t index = 0; index < sizeof(metadata.kind); ++index)
        result[index] = static_cast<std::byte>(metadata.kind >> (index * 8U));
    for (std::size_t index = 0; index < metadata.format.size(); ++index)
        result[sizeof(metadata.kind) + index] =
            static_cast<std::byte>(metadata.format[index]);
    return result;
}

std::optional<ObjectIdentifier> resolve_name(std::string_view name)
{
    if (name.ends_with('.')) {
        name.remove_suffix(1);
    }
    for (const auto& object : named_objects) {
        if (object.name == name) {
            return ObjectIdentifier { { object.control, object.selector }, 2 };
        }
    }
    return std::nullopt;
}

} // namespace ilemu::darwin::sysctl
