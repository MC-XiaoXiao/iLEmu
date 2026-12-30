# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_foundation_memory STATIC
    memory/address_space64.cpp
    content_identity.cpp
    memory/file_page_cache.cpp
    memory/native_canonical_storage.cpp
    memory/prepared_file_pages.cpp
    memory/vm_map.cpp)
add_library(iLEmu::foundation_memory ALIAS ilemu_foundation_memory)
ilemu_configure_module(ilemu_foundation_memory)

if(NOT TARGET OpenSSL::Crypto)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
endif()
target_link_libraries(ilemu_foundation_memory PRIVATE OpenSSL::Crypto)

# Android has no public system LZ4 ABI. Pin the small upstream block codec and
# build only that C source, using the same FetchContent workflow as host tools.
include(FetchContent)
FetchContent_Declare(ilemu_native_lz4_source
    URL https://codeload.github.com/lz4/lz4/tar.gz/refs/tags/v1.10.0
    URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b
    SOURCE_SUBDIR no-cmake-subdirectory)
FetchContent_MakeAvailable(ilemu_native_lz4_source)
add_library(ilemu_native_lz4 STATIC "${ilemu_native_lz4_source_SOURCE_DIR}/lib/lz4.c")
set_target_properties(ilemu_native_lz4 PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_include_directories(ilemu_native_lz4 PUBLIC "${ilemu_native_lz4_source_SOURCE_DIR}/lib")

add_library(ilemu_foundation STATIC
    "${ILEMU_BUILD_INFO_SOURCE}"
    address_space.cpp
    address_space_file_fault.cpp
    address_space_exclusive.cpp
    address_space_instructions.cpp
    address_space_instruction_view.cpp
    address_space_native.cpp
    native_cold_pages.cpp
    execution_memory.cpp
    execution_memory_exclusive.cpp
    execution_memory_exchange.cpp
    memory/protection.cpp
    memory/shared_mapping.cpp
    memory/immutable_page.cpp
    address_space_parallel.cpp
    application_display.cpp
    arm_cpu_model.cpp
    arm_unpredictable_instruction.cpp
    cpu.cpp
    cpu64.cpp
    cpu64_memory.cpp
    cpu_independent_executor.cpp
    code_signature.cpp
    darwin_notify_state_hle.cpp
    device_display_profile.cpp
    device_model.cpp
    dynarmic_ir_artifact.cpp
    dyld_cache_local_symbols.cpp
    dyld_shared_cache.cpp
    executable_catalog.cpp
    catalog_file_probe_batch.cpp
    firmware_prepare.cpp
    guest_execution_coordinator.cpp
    guest_cpu_topology.cpp
    guest_exclusive_address_resolver.cpp
    host_resource_controller.cpp
    host_memory.cpp
    host_process_image.cpp
    host_file_mapping.cpp
    host_file_pager.cpp
    host_file_io.cpp
    host_file_sync.cpp
    shared_file_writeback.cpp
    host_file_watcher.cpp
    jit_artifact.cpp
    jit_artifact_diagnostics.cpp
    jit_native_cache.cpp
    jit_code_cache_governor.cpp
    jit_execution_budget.cpp
    jit_tiered_execution.cpp
    jit_page_table.cpp
    jit_translation_profile.cpp
    jit_work_policy.cpp
    jit_work_scheduler.cpp
    macho.cpp
    firmware_routine.cpp
    dyld_cache_lookup_hle.cpp
    memory_routine_hle.cpp
    memory_routine_hle64.cpp
    output.cpp
    performance.cpp
    process_loader.cpp
    rootfs_path_resolver.cpp
    scene_coordinator.cpp
    camera_input.cpp
    sensor_input.cpp
    unicode_search_hle.cpp
    userland_hle_pending.cpp
    userland_hle.cpp
    userland_hle64.cpp
    userland_hle_guard.cpp
    userland_hle_frontend.cpp
    virtual_clock.cpp)
add_library(iLEmu::foundation ALIAS ilemu_foundation)
add_dependencies(ilemu_foundation ilemu_build_info)
ilemu_configure_module(ilemu_foundation)
target_compile_definitions(ilemu_foundation PRIVATE
    ILEMU_DYNARMIC_BUILD_FINGERPRINT=${ILEMU_DYNARMIC_BUILD_FINGERPRINT})
target_include_directories(ilemu_foundation SYSTEM PRIVATE
    "${ILEMU_DYNARMIC_DIR}/externals/mcl/include"
    "${ILEMU_DYNARMIC_DIR}/externals/fmt/include"
    "${ILEMU_BOOST_DIR}")
target_link_libraries(ilemu_foundation PUBLIC
    dynarmic Threads::Threads iLEmu::xnu_adapter
    iLEmu::foundation_memory iLEmu::execution
    PRIVATE OpenSSL::Crypto iLEmu::arm_interpreter)
target_link_libraries(ilemu_foundation PRIVATE ilemu_native_lz4)
if(ANDROID)
    target_link_libraries(ilemu_foundation PRIVATE log)
endif()
if(TARGET iLEmu::plist)
    target_link_libraries(ilemu_foundation PRIVATE iLEmu::plist)
    target_compile_definitions(ilemu_foundation PRIVATE
        ILEMU_HAS_LIBPLIST=1)
endif()
