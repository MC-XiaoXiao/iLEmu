# SPDX-License-Identifier: MPL-2.0
# Explicit opt-in checks; no firmware or root filesystem is required.
if(MSVC)
    add_compile_options(/UNDEBUG)
else()
    add_compile_options(-UNDEBUG)
endif()

add_executable(ilemu_arm64_clock_check arm64_hardware_clock.cpp)
target_link_libraries(ilemu_arm64_clock_check PRIVATE
    iLEmu::foundation_memory iLEmu::foundation iLEmu::mach)

add_executable(ilemu_arm64_workqueue_check arm64_workqueue.cpp)
target_link_libraries(ilemu_arm64_workqueue_check PRIVATE iLEmu::kernel iLEmu::runtime)
target_include_directories(ilemu_arm64_workqueue_check PRIVATE "${PROJECT_SOURCE_DIR}/src/runtime")
target_compile_definitions(ilemu_arm64_workqueue_check PRIVATE
    "ILEMU_WORKQUEUE_VOLUME=\"${CMAKE_CURRENT_BINARY_DIR}/arm64_workqueue_volume\"")

add_executable(ilemu_arm64_process_path_check arm64_process_path.cpp)
target_link_libraries(ilemu_arm64_process_path_check PRIVATE iLEmu::kernel)
target_compile_definitions(ilemu_arm64_process_path_check PRIVATE
    "ILEMU_PROCESS_PATH_VOLUME=\"${CMAKE_CURRENT_BINARY_DIR}/arm64_process_path_volume\"")

add_executable(ilemu_arm64_seatbelt_check arm64_seatbelt.cpp)
target_link_libraries(ilemu_arm64_seatbelt_check PRIVATE iLEmu::kernel)
target_include_directories(ilemu_arm64_seatbelt_check PRIVATE "${PROJECT_SOURCE_DIR}/src/kernel")

add_executable(ilemu_arm64_pid_suspension_check arm64_pid_suspension.cpp)
target_link_libraries(ilemu_arm64_pid_suspension_check PRIVATE iLEmu::kernel)
target_compile_definitions(ilemu_arm64_pid_suspension_check PRIVATE
    "ILEMU_SUSPENSION_VOLUME=\"${CMAKE_CURRENT_BINARY_DIR}/arm64_pid_suspension_volume\"")

add_executable(ilemu_arm64_shared_region_check arm64_shared_region.cpp)
target_link_libraries(ilemu_arm64_shared_region_check PRIVATE
    iLEmu::kernel iLEmu::foundation_memory iLEmu::foundation)

add_executable(ilemu_arm64_memory_callbacks_check arm64_memory_callbacks.cpp)
target_link_libraries(ilemu_arm64_memory_callbacks_check PRIVATE
    iLEmu::foundation_memory iLEmu::foundation)
target_include_directories(ilemu_arm64_memory_callbacks_check PRIVATE
    "${PROJECT_SOURCE_DIR}/src/foundation")

add_executable(ilemu_gles_draw_readback_check gles_draw_readback.cpp)
target_link_libraries(ilemu_gles_draw_readback_check PRIVATE
    iLEmu::host_graphics iLEmu::runtime iLEmu::kernel)

add_executable(ilemu_arm64_keybag_state_check arm64_keybag_state.cpp)
target_link_libraries(ilemu_arm64_keybag_state_check PRIVATE iLEmu::kernel)
target_compile_definitions(ilemu_arm64_keybag_state_check PRIVATE
    "ILEMU_KEYBAG_VOLUME=\"${CMAKE_CURRENT_BINARY_DIR}/arm64_keybag_volume\"")

add_executable(ilemu_display_vsync_check display_vsync.cpp)
target_link_libraries(ilemu_display_vsync_check PRIVATE iLEmu::kernel iLEmu::app_sdl)

add_executable(ilemu_arm64_mach_importance_check arm64_mach_importance.cpp)
target_link_libraries(ilemu_arm64_mach_importance_check PRIVATE iLEmu::kernel)
target_include_directories(ilemu_arm64_mach_importance_check PRIVATE "${PROJECT_SOURCE_DIR}/src/kernel")
target_compile_definitions(ilemu_arm64_mach_importance_check PRIVATE
    "ILEMU_IMPORTANCE_VOLUME=\"${CMAKE_CURRENT_BINARY_DIR}/arm64_importance_volume\"")

add_executable(ilemu_arm64_kevent_check arm64_kevent.cpp)
target_link_libraries(ilemu_arm64_kevent_check PRIVATE iLEmu::kernel)
target_include_directories(ilemu_arm64_kevent_check PRIVATE "${PROJECT_SOURCE_DIR}/src/kernel")
target_compile_definitions(ilemu_arm64_kevent_check PRIVATE
    "ILEMU_KEVENT_VOLUME=\"${CMAKE_CURRENT_BINARY_DIR}/arm64_kevent_volume\"")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(ilemu_arm64_file_sync_check arm64_file_sync.cpp)
    target_link_libraries(ilemu_arm64_file_sync_check PRIVATE iLEmu::kernel iLEmu::runtime)
    target_include_directories(ilemu_arm64_file_sync_check PRIVATE "${PROJECT_SOURCE_DIR}/src/runtime")
    target_link_options(ilemu_arm64_file_sync_check PRIVATE "LINKER:--wrap=fsync")
endif()
