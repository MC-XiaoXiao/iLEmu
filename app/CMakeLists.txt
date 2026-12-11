# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_app_control STATIC control/live_control.cpp)
add_library(iLEmu::app_control ALIAS ilemu_app_control)
ilemu_configure_module(ilemu_app_control)
target_link_libraries(ilemu_app_control PUBLIC
    iLEmu::foundation iLEmu::debug)

add_library(ilemu_app_sdl STATIC
    sdl/sdl_display.cpp
    sdl/sdl_input.cpp
    sdl/sdl_audio_sink.cpp)
add_library(iLEmu::app_sdl ALIAS ilemu_app_sdl)
ilemu_configure_module(ilemu_app_sdl)
target_link_libraries(ilemu_app_sdl PUBLIC
    iLEmu::graphics
    iLEmu::media)
if(ILEMU_ENABLE_SDL2 AND TARGET SDL2::SDL2)
    target_link_libraries(ilemu_app_sdl PRIVATE SDL2::SDL2)
    target_compile_definitions(ilemu_app_sdl PRIVATE ILEMU_HAS_SDL2=1)
    if(ILEMU_ENABLE_VULKAN AND Vulkan_FOUND AND Vulkan_GLSLC_EXECUTABLE)
        target_link_libraries(ilemu_app_sdl PRIVATE Vulkan::Headers)
        target_compile_definitions(ilemu_app_sdl PRIVATE ILEMU_HAS_VULKAN=1)
    endif()
endif()

add_library(ilemu_app_commands STATIC
    command_line.cpp firmware_command.cpp executor_factory.cpp arm_benchmark.cpp
    abi_command.cpp routes_command.cpp mig_command.cpp)
add_library(iLEmu::app_commands ALIAS ilemu_app_commands)
ilemu_configure_module(ilemu_app_commands)
target_link_libraries(ilemu_app_commands PUBLIC
    iLEmu::syscall_routes
    iLEmu::host
    iLEmu::runtime
    PRIVATE iLEmu::arm_interpreter iLEmu::arm64 iLEmu::host_execution
            iLEmu::native_a32)

if(NOT ANDROID)
add_executable(ilemu main.cpp desktop_host.cpp)
target_link_libraries(ilemu PRIVATE
    iLEmu::app_commands
    iLEmu::app_control
    iLEmu::app_sdl)
set_target_properties(ilemu PROPERTIES
    RUNTIME_OUTPUT_DIRECTORY "${PROJECT_BINARY_DIR}")
endif()
