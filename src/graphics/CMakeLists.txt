# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_graphics STATIC
    boot_logo.cpp
    metal/metal_ir.cpp
    metal/msl_frontend.cpp
    metal/air_module.cpp
    metal/air_control_flow.cpp
    metal/llvm_bitstream.cpp
    metal/metallib_reader.cpp
    metal/spirv_builder.cpp
    metal/spirv_emitter.cpp
    display.cpp
    framebuffer_composition.cpp
    core_animation_remote_abi.cpp
    gles_renderer.cpp
    gles_frame_draw.cpp
    gles_primitive_assembler.cpp
    gles_resources.cpp
    gles_texture_formats.cpp
    gles_program_binary.cpp
    gles_rasterizer.cpp
    gles_math.cpp
    host_graphics.cpp
    frame_file_presenter.cpp
    opengles_guest_capabilities.cpp
    eagl_dispatch_profile.cpp
    gles_program_interface_profile.cpp
    gles_filter_profile.cpp
    gles_program_state.cpp
    gles_program_renderer.cpp
    gles_program_worker.cpp
    gles_prepared_textures.cpp
    presentation_tracker.cpp
    surface_store.cpp)
target_sources(ilemu_graphics PRIVATE touch_replay.cpp)
if(NOT TARGET PNG::PNG)
    find_package(PNG REQUIRED)
endif()
function(embed_boot_logo filename variable)
    set(path "${CMAKE_CURRENT_SOURCE_DIR}/assets/${filename}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    file(READ "${path}" bytes HEX)
    string(REGEX REPLACE "(..)" "0x\\1," bytes "${bytes}")
    set(${variable} "${bytes}" PARENT_SCOPE)
endfunction()
embed_boot_logo(boot-placeholder.png BOOT_PLACEHOLDER_1X_BYTES)
embed_boot_logo(boot-placeholder@2x.png BOOT_PLACEHOLDER_2X_BYTES)
configure_file(assets/boot_placeholder.hpp.in boot_placeholder.hpp @ONLY)
target_include_directories(ilemu_graphics PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

# Dynarmic executes the same context-first ARM text as native A32. Keep
# Linux builds without a cross assembler on the ordinary GLI call aliases.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_program(ILEMU_GLI_CLANG clang)
    find_program(ILEMU_GLI_OBJCOPY llvm-objcopy)
    if(ILEMU_GLI_CLANG AND ILEMU_GLI_OBJCOPY)
        set(guest "${CMAKE_CURRENT_BINARY_DIR}/gles_guest_gli")
        set(source "${PROJECT_SOURCE_DIR}/src/kernel/graphics")
        set(embed "${PROJECT_SOURCE_DIR}/cmake/embed_arm_guest.cmake")
        add_custom_command(OUTPUT "${guest}.inc"
            BYPRODUCTS "${guest}.o" "${guest}.bin"
            COMMAND "${ILEMU_GLI_CLANG}" --target=armv6-none-eabi -c
                "${source}/gles_guest_gli.S" -o "${guest}.o"
            COMMAND "${ILEMU_GLI_OBJCOPY}" -O binary --only-section=.text
                "${guest}.o" "${guest}.bin"
            COMMAND "${CMAKE_COMMAND}" "-DINPUT=${guest}.bin"
                "-DOUTPUT=${guest}.inc" -P "${embed}"
            DEPENDS "${source}/gles_guest_gli.S" "${source}/gles_guest_entry.inc"
                "${source}/gles_guest_draw.inc" "${embed}" VERBATIM)
        target_sources(ilemu_graphics PRIVATE "${guest}.inc")
        set_property(SOURCE eagl_dispatch_profile.cpp APPEND PROPERTY
            COMPILE_DEFINITIONS ILEMU_GLES_GUEST_GLI)
    else()
        message(STATUS "GLI guest frontend disabled (requires clang and llvm-objcopy)")
    endif()
endif()

add_library(iLEmu::graphics ALIAS ilemu_graphics)
ilemu_configure_module(ilemu_graphics)
target_link_libraries(ilemu_graphics
    PUBLIC iLEmu::foundation
    PRIVATE PNG::PNG Threads::Threads)
