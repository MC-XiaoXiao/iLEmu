# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_runtime STATIC
    arm64_gles_bridge.cpp
    arm64_metal_bridge.cpp
    arm64_metal_objc.cpp
    arm64_metal_resources.cpp
    arm64_metal_commands.cpp
    arm64_metal_workgroups.cpp
    arm64_host_gles.cpp
    arm64_gles_state.cpp
    arm64_gles_window.cpp
    arm64_program_gles.cpp
    arm64_sync_gles.cpp
    arm64_process_image.cpp
    arm64_session.cpp
    arm64_perf.cpp
    arm64_thread_contexts.cpp
    boot_options.cpp
    emulator_session.cpp
    guest_host_continuation.cpp
    realtime_pacer.cpp
    resource_policy.cpp
    session_application.cpp
    session_catalog.cpp
    session_device_state.cpp
    session_diagnostics.cpp
    session_snapshots.cpp
    sensor_control.cpp
    input/live_button_scheduler.cpp
    input/live_touch_scheduler.cpp)
add_library(iLEmu::runtime ALIAS ilemu_runtime)
ilemu_configure_module(ilemu_runtime)
target_link_libraries(ilemu_runtime
    PUBLIC iLEmu::foundation iLEmu::device_state iLEmu::graphics iLEmu::network
           iLEmu::debug
    PRIVATE iLEmu::kernel iLEmu::crypto iLEmu::storage iLEmu::bluetooth
            iLEmu::telephony)
