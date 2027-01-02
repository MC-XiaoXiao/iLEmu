# SPDX-License-Identifier: GPL-3.0-or-later
# Explicit targets only. The session check substitutes a transport double.
function(add_vm_check check dependency)
    add_executable(${check} ${check}.cpp)
    target_include_directories(${check} PRIVATE ../../src/execution/native_a32)
    target_compile_options(${check} PRIVATE -UNDEBUG -fno-access-control)
    target_link_libraries(${check} PRIVATE ${dependency} iLEmu::arm)
endfunction()

if(ANDROID)
    add_vm_check(vm_session_check iLEmu::foundation)
    # Takes the path to a compatible ARMv7 helper on the device.
    add_vm_check(vm_runner_check iLEmu::native_a32)
else()
    add_vm_check(mach_ipc_check "iLEmu::core;iLEmu::media")
    # The file page cache calls back into the foundation path resolver.
    add_vm_check(vm_session_check "$<LINK_GROUP:RESCAN,iLEmu::foundation,iLEmu::foundation_memory>")
endif()
target_sources(vm_session_check PRIVATE ../../src/kernel/bsd/vm/shared_region_slide_v2.cpp)
