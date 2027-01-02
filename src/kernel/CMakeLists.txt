# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_kernel_api INTERFACE)
add_library(iLEmu::kernel_api ALIAS ilemu_kernel_api)
target_include_directories(ilemu_kernel_api INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_include_directories(ilemu_kernel_api SYSTEM INTERFACE
    "${ILEMU_BOOST_DIR}")
target_link_libraries(ilemu_kernel_api INTERFACE
    iLEmu::device_state
    iLEmu::foundation
    iLEmu::mach
    iLEmu::filesystem
    iLEmu::network
    iLEmu::storage
    iLEmu::telephony
    iLEmu::media
    iLEmu::bluetooth
    iLEmu::crypto
    iLEmu::graphics
    iLEmu::xnu_adapter)

# Shared catalog for inspection and migrated executable BSD bindings.
add_library(ilemu_syscall_routes STATIC
    routes/table.cpp
    routes/names.cpp
    routes/catalog.cpp
    routes/bsd_policy.cpp
    routes/mach_policy.cpp
    routes/bsd_entries.cpp
    routes/bsd_contract_entries.cpp
    routes/bsd_aliases.cpp
    routes/pthread_entries.cpp
    routes/mach_entries.cpp)
add_library(iLEmu::syscall_routes ALIAS ilemu_syscall_routes)
ilemu_configure_module(ilemu_syscall_routes)
target_include_directories(ilemu_syscall_routes PUBLIC include)
target_link_libraries(ilemu_syscall_routes PUBLIC iLEmu::device_state)

add_library(ilemu_kernel STATIC
    kernel.cpp
    application_installation.cpp
    commpage.cpp
    graphics/device_configuration.cpp
    iokit_method_hle.cpp
    hid_event_system_hle.cpp
    hid_event_transaction.cpp
    hid_service_delivery.cpp
    hid_switch_query.cpp
    clock.cpp
    iokit.cpp
    iokit/diagnostic_data.cpp
    vnode_watch.cpp
    fsevents.cpp
    kevent_timer.cpp
    network.cpp)
target_sources(ilemu_kernel PRIVATE
    arm64_darwin_kernel.cpp
    arm64_data_volume.cpp
    arm64_file_sync.cpp
    arm64_fsevents.cpp
    arm64_filesystem.cpp
    arm64_guarded_descriptor.cpp
    arm64_kevent.cpp
    arm64_mach_message.cpp
    arm64_network.cpp
    arm64_wifi.cpp
    arm64_socket_message.cpp
    arm64_process.cpp
    arm64_stack_snapshot.cpp
    arm64_process_identity.cpp
    arm64_process_information.cpp
    arm64_process_request.cpp
    arm64_psynch.cpp
    arm64_ulock.cpp
    arm64_semaphore.cpp
    arm64_signals.cpp
    arm64_thread_scheduler.cpp
    arm64_threads.cpp
    arm64_workqueue.cpp)
target_sources(ilemu_kernel PRIVATE
    iokit/arm64_display.cpp
    iokit/device_tree.cpp)
target_sources(ilemu_kernel PRIVATE host_socket_waits.cpp)
set(CONSOLE_PROGRESS_ASSET
    "${PROJECT_SOURCE_DIR}/external/xnu-console/GearImage.bin")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CONSOLE_PROGRESS_ASSET}")
file(READ "${CONSOLE_PROGRESS_ASSET}" CONSOLE_PROGRESS_BYTES HEX)
string(REGEX REPLACE "(..)" "0x\\1," CONSOLE_PROGRESS_BYTES "${CONSOLE_PROGRESS_BYTES}")
foreach(scale 1 2)
    set(asset "${PROJECT_SOURCE_DIR}/external/xnu-console/GearImageNative${scale}x.bin")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${asset}")
    file(READ "${asset}" CONSOLE_PROGRESS_NATIVE_${scale}X_BYTES HEX)
    string(REGEX REPLACE "(..)" "0x\\1," CONSOLE_PROGRESS_NATIVE_${scale}X_BYTES
        "${CONSOLE_PROGRESS_NATIVE_${scale}X_BYTES}")
endforeach()
configure_file(iokit/display/console_progress_image.hpp.in
    console_progress_image.hpp @ONLY)
target_sources(ilemu_kernel PRIVATE iokit/display/console.cpp)
target_include_directories(ilemu_kernel PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
add_library(iLEmu::kernel ALIAS ilemu_kernel)
ilemu_configure_module(ilemu_kernel)

add_library(ilemu_kernel_graphics STATIC
    graphics/core_graphics_resample_hle.cpp
    graphics/vimage_tent_hle.cpp
    graphics/core_surface_hle.cpp
    graphics/core_surface_sync.cpp
    graphics/core_surface_import.cpp
    graphics/surface_guest_import.cpp
    graphics/core_surface_scanout.cpp
    graphics/surface_plane_reader.cpp
    graphics/guest_drawable_geometry.cpp
    graphics/guest_eagl_window.cpp
    graphics/mbx2d_hle.cpp
    graphics/mbx_guest.cpp
    graphics/gles_guest.cpp
    graphics/mbx3d_quad_hle.cpp
    graphics/mbx_client_surface.cpp
    graphics/mbx_cpu_draw.cpp
    graphics/mbx_framebuffer_draw.cpp
    graphics/mbx_native_draw.cpp
    graphics/mbx_surface_import.cpp
    graphics/mbx_sync.cpp
    graphics/mobile_framebuffer_hle.cpp
    graphics/mobile_framebuffer_native.cpp
    graphics/mobile_framebuffer_sync.cpp
    graphics/mobile_framebuffer_devices.cpp
    graphics/opengles_hle.cpp
    graphics/opengles_es1_extra.cpp
    graphics/opengles_queries.cpp
    graphics/opengles_lighting.cpp
    graphics/opengles_vertex_arrays.cpp
    graphics/opengles_dispatch_hle.cpp
    graphics/opengles_programmable.cpp
    graphics/opengles_es2_extra.cpp
    graphics/opengles_es3_core.cpp
    graphics/opengles_es3_textures_uniforms.cpp
    graphics/opengles_es3_sync_tf_queries.cpp
    graphics/opengles_sync.cpp
    graphics/opengles_fork.cpp
    graphics/opengles_texture_target.cpp
    graphics/opengles_read_pixels.cpp
    graphics/opengles_surface_sync.cpp
    graphics/opengles_retirement.cpp
    graphics/opengles_program_sync.cpp
    graphics/opengles_program_draw.cpp
    graphics/opengles_frame_draw.cpp
    graphics/opengles_native_clear.cpp
    graphics/opengles_framebuffers.cpp
    graphics/opengles_display_publication.cpp
    graphics/opengles_program_queries.cpp
    graphics/opengles_ext_sso_debug.cpp
    graphics/mbx_connect_hle.cpp)
add_library(iLEmu::kernel_graphics ALIAS ilemu_kernel_graphics)
ilemu_configure_module(ilemu_kernel_graphics)
if(ANDROID)
    # Build the guest text separately from the Android host target. The
    # assembler resolves all local offsets, so no guest linker is required.
    function(ilemu_embed_arm_guest target source)
        get_filename_component(name "${source}" NAME_WE)
        set(guest "${CMAKE_CURRENT_BINARY_DIR}/${name}")
        set(embed "${PROJECT_SOURCE_DIR}/cmake/embed_arm_guest.cmake")
        if(name MATCHES "^gles_guest")
            set(guest_includes graphics/gles_guest_entry.inc graphics/gles_guest_draw.inc)
        endif()
        add_custom_command(OUTPUT "${guest}.inc"
            BYPRODUCTS "${guest}.o" "${guest}.bin"
            COMMAND "${CMAKE_C_COMPILER}" --target=armv6-none-eabi -c
                "${CMAKE_CURRENT_SOURCE_DIR}/${source}" -o "${guest}.o"
            COMMAND "${CMAKE_OBJCOPY}" -O binary --only-section=.text
                "${guest}.o" "${guest}.bin"
            COMMAND "${CMAKE_COMMAND}" "-DINPUT=${guest}.bin"
                "-DOUTPUT=${guest}.inc" -P "${embed}"
            DEPENDS "${source}" "${embed}" ${guest_includes} VERBATIM)
        target_sources(${target} PRIVATE "${guest}.inc")
    endfunction()
    ilemu_embed_arm_guest(ilemu_kernel hid_digitizer.S)
    ilemu_embed_arm_guest(ilemu_kernel hid_sensor_report.S)
    ilemu_embed_arm_guest(ilemu_kernel hid_acceleration.S)
    ilemu_embed_arm_guest(ilemu_kernel hid_call_and_release.S)
    ilemu_embed_arm_guest(ilemu_kernel_graphics graphics/mbx_guest.S)
    ilemu_embed_arm_guest(ilemu_kernel_graphics graphics/gles_guest.S)
    ilemu_embed_arm_guest(ilemu_kernel_graphics graphics/gles_guest_gli.S)
    ilemu_embed_arm_guest(ilemu_kernel_graphics graphics/surface_properties.S)
    target_include_directories(ilemu_kernel_graphics PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
endif()

add_library(ilemu_kernel_bsd_baseband_device STATIC
    bsd/device/baseband/device.cpp
    bsd/device/baseband/offline_control.cpp
    bsd/device/baseband/replay.cpp)
add_library(iLEmu::kernel_bsd_baseband_device ALIAS
    ilemu_kernel_bsd_baseband_device)
ilemu_configure_module(ilemu_kernel_bsd_baseband_device)
target_link_libraries(ilemu_kernel_bsd_baseband_device PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_debug STATIC
    bsd/debug/tracing.cpp)
add_library(iLEmu::kernel_bsd_debug ALIAS
    ilemu_kernel_bsd_debug)
ilemu_configure_module(ilemu_kernel_bsd_debug)
target_link_libraries(ilemu_kernel_bsd_debug PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_sysctl STATIC
    bsd/sysctl/hardware_values.cpp
    bsd/sysctl/name_resolver.cpp
    bsd/sysctl/process_arguments.cpp)
add_library(iLEmu::kernel_bsd_sysctl ALIAS
    ilemu_kernel_bsd_sysctl)
ilemu_configure_module(ilemu_kernel_bsd_sysctl)

add_library(ilemu_kernel_bsd_signal STATIC
    bsd/signal/child.cpp
    bsd/signal/context.cpp
    bsd/signal/delivery.cpp
    bsd/signal/interruption.cpp
    bsd/signal/signal.cpp
    bsd/signal/wait.cpp)
add_library(iLEmu::kernel_bsd_signal ALIAS
    ilemu_kernel_bsd_signal)
ilemu_configure_module(ilemu_kernel_bsd_signal)
target_link_libraries(ilemu_kernel_bsd_signal PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_filesystem_control STATIC
    bsd/filesystem/control.cpp
    bsd/filesystem/working_directory.cpp)
add_library(iLEmu::kernel_bsd_filesystem_control ALIAS
    ilemu_kernel_bsd_filesystem_control)
ilemu_configure_module(ilemu_kernel_bsd_filesystem_control)
target_link_libraries(ilemu_kernel_bsd_filesystem_control PRIVATE
    iLEmu::filesystem
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_filesystem_ownership STATIC
    bsd/filesystem/ownership.cpp)
add_library(iLEmu::kernel_bsd_filesystem_ownership ALIAS
    ilemu_kernel_bsd_filesystem_ownership)
ilemu_configure_module(ilemu_kernel_bsd_filesystem_ownership)
target_link_libraries(ilemu_kernel_bsd_filesystem_ownership PRIVATE
    iLEmu::filesystem
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_filesystem_locking STATIC
    bsd/filesystem/locking.cpp)
add_library(iLEmu::kernel_bsd_filesystem_locking ALIAS
    ilemu_kernel_bsd_filesystem_locking)
ilemu_configure_module(ilemu_kernel_bsd_filesystem_locking)
target_link_libraries(ilemu_kernel_bsd_filesystem_locking PRIVATE
    iLEmu::filesystem
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_filesystem_persistence STATIC
    bsd/filesystem/persistence.cpp
    bsd/filesystem/file_io.cpp
    bsd/filesystem/file_io_queue.cpp
    bsd/filesystem/metadata_io.cpp
    bsd/filesystem/rename.cpp)
add_library(iLEmu::kernel_bsd_filesystem_persistence ALIAS
    ilemu_kernel_bsd_filesystem_persistence)
ilemu_configure_module(ilemu_kernel_bsd_filesystem_persistence)
target_link_libraries(ilemu_kernel_bsd_filesystem_persistence PRIVATE
    iLEmu::filesystem
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_filesystem_timestamps STATIC
    bsd/filesystem/timestamps.cpp)
add_library(iLEmu::kernel_bsd_filesystem_timestamps ALIAS
    ilemu_kernel_bsd_filesystem_timestamps)
ilemu_configure_module(ilemu_kernel_bsd_filesystem_timestamps)
target_link_libraries(ilemu_kernel_bsd_filesystem_timestamps PRIVATE
    iLEmu::filesystem
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_control STATIC
    bsd/network/control/control.cpp
    bsd/network/control/source.cpp
    bsd/network/control/statistics.cpp
    bsd/network/control/syscalls.cpp)
add_library(iLEmu::kernel_bsd_control ALIAS
    ilemu_kernel_bsd_control)
ilemu_configure_module(ilemu_kernel_bsd_control)
target_link_libraries(ilemu_kernel_bsd_control PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_virtual_udp STATIC
    bsd/network/virtual_udp.cpp)
add_library(iLEmu::kernel_bsd_virtual_udp ALIAS
    ilemu_kernel_bsd_virtual_udp)
ilemu_configure_module(ilemu_kernel_bsd_virtual_udp)
target_link_libraries(ilemu_kernel_bsd_virtual_udp PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_virtual_udp_syscalls STATIC
    bsd/network/virtual_udp_syscalls.cpp)
add_library(iLEmu::kernel_bsd_virtual_udp_syscalls ALIAS
    ilemu_kernel_bsd_virtual_udp_syscalls)
ilemu_configure_module(ilemu_kernel_bsd_virtual_udp_syscalls)
target_link_libraries(ilemu_kernel_bsd_virtual_udp_syscalls PRIVATE
    iLEmu::kernel_bsd_virtual_udp
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_process STATIC
    bsd/process/credentials.cpp
    bsd/process/diagnostics.cpp
    bsd/process/information.cpp
    bsd/process/interval_timer.cpp
    bsd/process/memorystatus.cpp
    bsd/process/policy.cpp
    bsd/process/persona.cpp
    bsd/process/persona_registry.cpp
    bsd/process/diagnostic_snapshot.cpp
    bsd/process/stackshot.cpp
    bsd/process/role.cpp
    bsd/process/resource_monitor.cpp
    bsd/process/uuid_policy.cpp
    bsd/process/image.cpp
    bsd/process/spawn.cpp)
add_library(iLEmu::kernel_bsd_process ALIAS
    ilemu_kernel_bsd_process)
ilemu_configure_module(ilemu_kernel_bsd_process)
target_link_libraries(ilemu_kernel_bsd_process PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_bsd_security STATIC
    bsd/security/arm64_extensions.cpp
    bsd/security/arm64_file_extension_issuer.cpp
    bsd/security/code_signing.cpp
    bsd/security/container_registry.cpp
    bsd/security/csr.cpp
    bsd/security/entropy.cpp
    bsd/security/extensions.cpp
    bsd/security/mac.cpp
    bsd/security/sandbox.cpp
    bsd/security/seatbelt_firmware.cpp
    bsd/security/seatbelt_profile.cpp)
add_library(iLEmu::kernel_bsd_security ALIAS
    ilemu_kernel_bsd_security)
ilemu_configure_module(ilemu_kernel_bsd_security)
if(NOT TARGET OpenSSL::Crypto)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
endif()
target_link_libraries(ilemu_kernel_bsd_security PRIVATE
    iLEmu::foundation iLEmu::crypto OpenSSL::Crypto)
if(TARGET iLEmu::plist)
    target_link_libraries(ilemu_kernel_bsd_security PRIVATE iLEmu::plist)
    target_compile_definitions(ilemu_kernel_bsd_security PRIVATE ILEMU_HAS_LIBPLIST=1)
endif()

add_library(ilemu_kernel_bsd_vm_shared_region STATIC
    bsd/vm/shared_region.cpp
    bsd/vm/shared_region_slide_v2.cpp)
add_library(iLEmu::kernel_bsd_vm_shared_region ALIAS
    ilemu_kernel_bsd_vm_shared_region)
ilemu_configure_module(ilemu_kernel_bsd_vm_shared_region)
target_link_libraries(ilemu_kernel_bsd_vm_shared_region PRIVATE
    iLEmu::foundation)

target_sources(ilemu_kernel PRIVATE
    bsd/dispatch.cpp
    bsd/dispatch_table.cpp
    bsd/coalition.cpp
    bsd/network_policy.cpp
    bsd/fsevents.cpp
    bsd/network/nexus_control.cpp
    bsd/network/nexus_options.cpp
    bsd/network/nexus_registry.cpp
    bsd/platform.cpp
    bsd/pthread_runtime.cpp
    bsd/workqueue_kevents.cpp
    bsd/pthread_state.cpp
    bsd/pthread_qos_overrides.cpp
    bsd/pthread_qos_policy.cpp
    bsd/psynch_runtime.cpp
    bsd/psynch.cpp
    bsd/ulock.cpp
    bsd/aio.cpp
    bsd/audit_session.cpp
    bsd/guarded_file.cpp
    bsd/fileport.cpp
    bsd/process.cpp
    bsd/process/fork.cpp
    bsd/process/wait.cpp
    bsd/process/resource_usage.cpp
    bsd/posix_semaphore.cpp
    bsd/filesystem.cpp
    bsd/filesystem/directory.cpp
    bsd/descriptor_lifecycle.cpp
    bsd/descriptor_memory.cpp
    bsd/vm/mapping.cpp
    bsd/bpf.cpp
    bsd/socket.cpp
    bsd/network/interface.cpp
    bsd/network/process_sockets.cpp
    bsd/events.cpp
    bsd/select.cpp
    bsd/apple80211.cpp
    bsd/kqueue.cpp
    bsd/kqueue_changes.cpp
    bsd/kevent_sources.cpp
    bsd/device/offline_serial.cpp
    bsd/device/compass.cpp
    bsd/support.cpp)
target_link_libraries(ilemu_kernel PRIVATE
    iLEmu::syscall_routes
    iLEmu::kernel_bsd_baseband_device
    iLEmu::kernel_bsd_control
    iLEmu::kernel_bsd_debug
    iLEmu::kernel_bsd_filesystem_control
    iLEmu::kernel_bsd_filesystem_persistence
    iLEmu::kernel_bsd_filesystem_timestamps
    iLEmu::kernel_bsd_filesystem_locking
    iLEmu::kernel_bsd_filesystem_ownership
    iLEmu::kernel_bsd_virtual_udp_syscalls
    iLEmu::kernel_bsd_virtual_udp
    iLEmu::kernel_bsd_process
    iLEmu::kernel_bsd_security
    iLEmu::kernel_bsd_vm_shared_region
    iLEmu::kernel_bsd_signal
    iLEmu::kernel_bsd_sysctl)

add_library(ilemu_kernel_iokit_audio STATIC
    iokit/audio/device_catalog.cpp
    iokit/audio/abi.cpp
    iokit/audio/property_notifications.cpp
    iokit/audio/service.cpp)
add_library(iLEmu::kernel_iokit_audio ALIAS
    ilemu_kernel_iokit_audio)
ilemu_configure_module(ilemu_kernel_iokit_audio)
target_link_libraries(ilemu_kernel_iokit_audio PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_iokit_baseband STATIC
    iokit/baseband/ip_appender.cpp
    iokit/baseband/service.cpp)
add_library(iLEmu::kernel_iokit_baseband ALIAS
    ilemu_kernel_iokit_baseband)
ilemu_configure_module(ilemu_kernel_iokit_baseband)
target_link_libraries(ilemu_kernel_iokit_baseband PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_iokit_camera STATIC
    iokit/camera/h3.cpp
    iokit/camera/isp.cpp
    iokit/camera/service.cpp)
add_library(iLEmu::kernel_iokit_camera ALIAS
    ilemu_kernel_iokit_camera)
ilemu_configure_module(ilemu_kernel_iokit_camera)
target_link_libraries(ilemu_kernel_iokit_camera PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_iokit_display STATIC
    iokit/display/arm64_resources.cpp
    iokit/display/arm64_swap_wait.cpp
    iokit/display/backlight.cpp
    iokit/display/vsync.cpp
    iokit/display/frame_info.cpp)
add_library(iLEmu::kernel_iokit_display ALIAS
    ilemu_kernel_iokit_display)
ilemu_configure_module(ilemu_kernel_iokit_display)
target_link_libraries(ilemu_kernel_iokit_display PRIVATE
    iLEmu::foundation
    iLEmu::graphics)
if(TARGET iLEmu::plist)
    target_link_libraries(ilemu_kernel_iokit_display PRIVATE iLEmu::plist)
    target_compile_definitions(ilemu_kernel_iokit_display PRIVATE ILEMU_HAS_LIBPLIST=1)
endif()

add_library(ilemu_kernel_iokit_graphics STATIC
    iokit/graphics/arm64_surface_resource.cpp
    iokit/graphics/device_client.cpp
    iokit/graphics/service.cpp)
add_library(iLEmu::kernel_iokit_graphics ALIAS
    ilemu_kernel_iokit_graphics)
ilemu_configure_module(ilemu_kernel_iokit_graphics)
target_link_libraries(ilemu_kernel_iokit_graphics PRIVATE
    iLEmu::foundation
    iLEmu::kernel_iokit_display)

add_library(ilemu_kernel_iokit_hid STATIC
    iokit/hid/arm64.cpp
    iokit/hid/service.cpp
    iokit/hid/event_queue.cpp)
add_library(iLEmu::kernel_iokit_hid ALIAS
    ilemu_kernel_iokit_hid)
ilemu_configure_module(ilemu_kernel_iokit_hid)
target_link_libraries(ilemu_kernel_iokit_hid PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_iokit_jpeg STATIC
    iokit/jpeg/service.cpp)
add_library(iLEmu::kernel_iokit_jpeg ALIAS
    ilemu_kernel_iokit_jpeg)
ilemu_configure_module(ilemu_kernel_iokit_jpeg)
target_link_libraries(ilemu_kernel_iokit_jpeg PRIVATE
    iLEmu::foundation
    iLEmu::graphics
    iLEmu::media)

add_library(ilemu_kernel_iokit_keybag STATIC
    iokit/keybag/arm64_accelerator.cpp
    iokit/keybag/service.cpp)
add_library(iLEmu::kernel_iokit_keybag ALIAS
    ilemu_kernel_iokit_keybag)
ilemu_configure_module(ilemu_kernel_iokit_keybag)
target_link_libraries(ilemu_kernel_iokit_keybag PRIVATE
    iLEmu::foundation iLEmu::crypto)

add_library(ilemu_kernel_iokit_mbx STATIC
    iokit/mbx/service.cpp)
add_library(iLEmu::kernel_iokit_mbx ALIAS
    ilemu_kernel_iokit_mbx)
ilemu_configure_module(ilemu_kernel_iokit_mbx)
target_link_libraries(ilemu_kernel_iokit_mbx PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_iokit_mobile_file_integrity STATIC
    iokit/mobile_file_integrity/service.cpp)
add_library(iLEmu::kernel_iokit_mobile_file_integrity ALIAS
    ilemu_kernel_iokit_mobile_file_integrity)
ilemu_configure_module(ilemu_kernel_iokit_mobile_file_integrity)
target_link_libraries(ilemu_kernel_iokit_mobile_file_integrity PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_iokit_power STATIC
    iokit/battery.cpp
    iokit/environment.cpp
    iokit/power.cpp)
add_library(iLEmu::kernel_iokit_power ALIAS
    ilemu_kernel_iokit_power)
ilemu_configure_module(ilemu_kernel_iokit_power)
target_link_libraries(ilemu_kernel_iokit_power PRIVATE
    iLEmu::kernel_bsd_security
    iLEmu::foundation)
if(TARGET iLEmu::plist)
    target_link_libraries(ilemu_kernel_iokit_power PRIVATE iLEmu::plist)
    target_compile_definitions(ilemu_kernel_iokit_power PRIVATE ILEMU_HAS_LIBPLIST=1)
endif()

add_library(ilemu_kernel_mach_transport STATIC
    mach/transport/descriptor.cpp
    mach/transport/kernel_mach_ipc.cpp
    mach/transport/receive_wait.cpp)
add_library(iLEmu::kernel_mach_transport ALIAS
    ilemu_kernel_mach_transport)
ilemu_configure_module(ilemu_kernel_mach_transport)

add_library(ilemu_kernel_mach_port STATIC
    mach/port/context.cpp
    mach/port/enumeration.cpp
    mach/port/kernel_rpc.cpp
    mach/port/guarded.cpp
    mach/port/limits.cpp
    mach/port/membership.cpp)
add_library(iLEmu::kernel_mach_port ALIAS
    ilemu_kernel_mach_port)
ilemu_configure_module(ilemu_kernel_mach_port)
target_link_libraries(ilemu_kernel_mach_port PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_mach_processor STATIC
    mach/processor/processor_set.cpp)
add_library(iLEmu::kernel_mach_processor ALIAS
    ilemu_kernel_mach_processor)
ilemu_configure_module(ilemu_kernel_mach_processor)
target_link_libraries(ilemu_kernel_mach_processor PRIVATE
    iLEmu::foundation
    iLEmu::mach)

add_library(ilemu_kernel_mach_task STATIC
    mach/task/identity.cpp
    mach/task/info.cpp
    mach/task/enumeration.cpp
    mach/exception_ports.cpp
    mach/exception_delivery.cpp
    mach/exception.cpp)
add_library(iLEmu::kernel_mach_task ALIAS
    ilemu_kernel_mach_task)
ilemu_configure_module(ilemu_kernel_mach_task)
target_link_libraries(ilemu_kernel_mach_task PRIVATE
    iLEmu::foundation
    iLEmu::mach)

add_library(ilemu_kernel_mach_thread STATIC
    mach/thread/continuations.cpp
    mach/thread/abort.cpp
    mach/thread/creation.cpp
    mach/thread/lifecycle.cpp
    mach/thread/self.cpp
    mach/thread/state.cpp)
add_library(iLEmu::kernel_mach_thread ALIAS
    ilemu_kernel_mach_thread)
ilemu_configure_module(ilemu_kernel_mach_thread)
target_link_libraries(ilemu_kernel_mach_thread PRIVATE
    iLEmu::foundation
    iLEmu::mach)

add_library(ilemu_kernel_mach_vm STATIC
    mach/vm/allocate.cpp
    mach/vm/copy.cpp
    mach/vm/deallocate.cpp
    mach/vm/inherit.cpp
    mach/vm/kernel_rpc.cpp
    mach/vm/map.cpp
    mach/vm/memory_entry.cpp
    mach/vm/protect.cpp
    mach/vm/purgable.cpp
    mach/vm/read.cpp
    mach/vm/remap.cpp
    mach/vm/region.cpp)
add_library(iLEmu::kernel_mach_vm ALIAS
    ilemu_kernel_mach_vm)
ilemu_configure_module(ilemu_kernel_mach_vm)
target_link_libraries(ilemu_kernel_mach_vm PRIVATE
    iLEmu::foundation)

add_library(ilemu_kernel_mach_input STATIC
    mach/input/graphics_services.cpp
    mach/input/graphics_services_input_abi.cpp
    mach/input/graphics_services_keyboard.cpp)
add_library(iLEmu::kernel_mach_input ALIAS ilemu_kernel_mach_input)
ilemu_configure_module(ilemu_kernel_mach_input)
target_link_libraries(ilemu_kernel_mach_input PUBLIC
    iLEmu::foundation
    iLEmu::mach)

target_sources(ilemu_kernel PRIVATE
    arm64_commpage.cpp
    arm64_shared_region.cpp
    mach/support.cpp
    mach/ipc.cpp
    mach/kevent_receive.cpp
    mach/semaphore.cpp
    mach/message.cpp
    mach/send.cpp
    mach/host_message.cpp
    mach/host/calendar_notifications.cpp
    mach/host_special_port.cpp
    mach/voucher_message.cpp
    mach/voucher_creation.cpp
    mach/voucher_state.cpp
    mach/port_message.cpp
    mach/task_vm_message.cpp
    mach/rights_message.cpp
    mach/notification_message.cpp
    mach/send_possible.cpp
    mach/traps.cpp
    mach/dispatch_table.cpp
    mach/traps/clock.cpp
    mach/traps/semaphore.cpp
    mach/traps/task.cpp
    mach/traps/scheduler.cpp
    mach/traps/timer.cpp
    mach/traps/voucher.cpp)
target_link_libraries(ilemu_kernel PRIVATE
    iLEmu::kernel_mach_transport
    iLEmu::kernel_mach_port
    iLEmu::kernel_mach_processor
    iLEmu::kernel_mach_task
    iLEmu::kernel_mach_thread
    iLEmu::kernel_mach_vm
    iLEmu::kernel_mach_input)

target_link_libraries(ilemu_kernel PRIVATE
    iLEmu::kernel_graphics
    iLEmu::device_state
    iLEmu::kernel_iokit_audio
    iLEmu::kernel_iokit_baseband
    iLEmu::kernel_iokit_camera
    iLEmu::kernel_iokit_power
    iLEmu::kernel_iokit_display
    iLEmu::kernel_iokit_graphics
    iLEmu::kernel_iokit_hid
    iLEmu::kernel_iokit_jpeg
    iLEmu::kernel_iokit_keybag
    iLEmu::kernel_iokit_mbx
    iLEmu::kernel_iokit_mobile_file_integrity)
