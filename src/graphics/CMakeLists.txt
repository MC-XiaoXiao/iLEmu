# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_graphics STATIC
    boot_logo.cpp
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
add_library(iLEmu::graphics ALIAS ilemu_graphics)
ilemu_configure_module(ilemu_graphics)
target_link_libraries(ilemu_graphics
    PUBLIC iLEmu::foundation
    PRIVATE PNG::PNG Threads::Threads)
