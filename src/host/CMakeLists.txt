# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_host_audio STATIC
    audio/ffmpeg_audio_decoder.cpp)
add_library(iLEmu::host_audio ALIAS ilemu_host_audio)
ilemu_configure_module(ilemu_host_audio)
target_link_libraries(ilemu_host_audio PUBLIC iLEmu::media)
if(TARGET iLEmu::ffmpeg)
    target_link_libraries(ilemu_host_audio PRIVATE iLEmu::ffmpeg)
    target_compile_definitions(ilemu_host_audio PRIVATE
        ILEMU_HAS_FFMPEG=1)
endif()

add_library(ilemu_host_video STATIC video/ffmpeg_video_decoder.cpp)
add_library(iLEmu::host_video ALIAS ilemu_host_video)
if(ANDROID)
    target_sources(ilemu_host_video PRIVATE video/android_video_encoder.cpp)
    target_link_libraries(ilemu_host_video PRIVATE mediandk)
else()
    target_sources(ilemu_host_video PRIVATE video/ffmpeg_video_encoder.cpp)
endif()
ilemu_configure_module(ilemu_host_video)
target_link_libraries(ilemu_host_video PUBLIC iLEmu::media)
if(TARGET iLEmu::ffmpeg AND TARGET iLEmu::swscale)
    target_link_libraries(ilemu_host_video PRIVATE iLEmu::ffmpeg iLEmu::swscale)
    target_compile_definitions(ilemu_host_video PRIVATE ILEMU_HAS_FFMPEG=1)
endif()

add_library(ilemu_host_graphics STATIC
    graphics/native_gles.cpp)
add_library(iLEmu::host_graphics ALIAS ilemu_host_graphics)
ilemu_configure_module(ilemu_host_graphics)
target_link_libraries(ilemu_host_graphics PUBLIC iLEmu::graphics)
if(ANDROID)
    target_sources(ilemu_host_graphics PRIVATE
        graphics/egl_program_renderer.cpp graphics/egl_framebuffer_fetch.cpp
        graphics/egl_android_program_target.cpp)
    target_link_libraries(ilemu_host_graphics PRIVATE EGL GLESv2 android)
    target_compile_definitions(ilemu_host_graphics PRIVATE ILEMU_HAS_HOST_GLES=1)
elseif(UNIX AND NOT APPLE AND PkgConfig_FOUND)
    pkg_check_modules(HOST_GLES QUIET IMPORTED_TARGET egl glesv2)
    if(TARGET PkgConfig::HOST_GLES)
        target_sources(ilemu_host_graphics PRIVATE
            graphics/egl_program_renderer.cpp graphics/egl_framebuffer_fetch.cpp)
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_sources(ilemu_host_graphics PRIVATE graphics/egl_fd_program_target.cpp)
        endif()
        target_link_libraries(ilemu_host_graphics PRIVATE PkgConfig::HOST_GLES)
        target_compile_definitions(ilemu_host_graphics PRIVATE ILEMU_HAS_HOST_GLES=1)
    endif()
endif()
if(ILEMU_ENABLE_VULKAN AND Vulkan_FOUND AND Vulkan_GLSLC_EXECUTABLE)
    set(ILEMU_VMA_DIR
        "${PROJECT_SOURCE_DIR}/external/vulkan-memory-allocator")
    if(NOT EXISTS "${ILEMU_VMA_DIR}/include/vk_mem_alloc.h")
        message(FATAL_ERROR
            "Vulkan Memory Allocator was not found at ${ILEMU_VMA_DIR}.")
    endif()
    set(ILEMU_VULKAN_SHADER_DIR
        "${CMAKE_CURRENT_BINARY_DIR}/graphics/generated/vulkan")
    set(ILEMU_VULKAN_VERTEX_SHADER
        "${ILEMU_VULKAN_SHADER_DIR}/gles.vert.inc")
    set(ILEMU_VULKAN_FRAGMENT_SHADER
        "${ILEMU_VULKAN_SHADER_DIR}/gles.frag.inc")
    set(ILEMU_VULKAN_FETCH_SHADER
        "${ILEMU_VULKAN_SHADER_DIR}/gles_fetch.frag.inc")
    set(ILEMU_VULKAN_COPY_SHADER
        "${ILEMU_VULKAN_SHADER_DIR}/host_copy.frag.inc")
    add_custom_command(
        OUTPUT
            "${ILEMU_VULKAN_COPY_SHADER}"
            "${ILEMU_VULKAN_VERTEX_SHADER}"
            "${ILEMU_VULKAN_FRAGMENT_SHADER}"
            "${ILEMU_VULKAN_FETCH_SHADER}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory
            "${ILEMU_VULKAN_SHADER_DIR}"
        COMMAND "${Vulkan_GLSLC_EXECUTABLE}" -O -mfmt=c
            -fshader-stage=vert
            -o "${ILEMU_VULKAN_VERTEX_SHADER}"
            "${CMAKE_CURRENT_SOURCE_DIR}/graphics/shaders/gles.vert"
        COMMAND "${Vulkan_GLSLC_EXECUTABLE}" -O -mfmt=c
            -fshader-stage=frag
            -o "${ILEMU_VULKAN_FRAGMENT_SHADER}"
            "${CMAKE_CURRENT_SOURCE_DIR}/graphics/shaders/gles.frag"
        COMMAND "${Vulkan_GLSLC_EXECUTABLE}" -O -mfmt=c
            -fshader-stage=frag -DILEMU_INPUT_ATTACHMENT=1
            -o "${ILEMU_VULKAN_FETCH_SHADER}"
            "${CMAKE_CURRENT_SOURCE_DIR}/graphics/shaders/gles.frag"
        COMMAND "${Vulkan_GLSLC_EXECUTABLE}" -O -mfmt=c
            -fshader-stage=frag
            -o "${ILEMU_VULKAN_COPY_SHADER}"
            "${CMAKE_CURRENT_SOURCE_DIR}/graphics/shaders/host_copy.frag"
        DEPENDS
            graphics/shaders/host_copy.frag
            graphics/shaders/gles.vert
            graphics/shaders/gles.frag
        VERBATIM)
    add_custom_target(ilemu_vulkan_shaders DEPENDS
        "${ILEMU_VULKAN_COPY_SHADER}"
        "${ILEMU_VULKAN_VERTEX_SHADER}"
        "${ILEMU_VULKAN_FRAGMENT_SHADER}"
        "${ILEMU_VULKAN_FETCH_SHADER}")
    target_sources(ilemu_host_graphics PRIVATE
        graphics/vulkan_gles_renderer.cpp
        graphics/vulkan_metal_backend.cpp
        graphics/vulkan_present_timing.cpp
        graphics/vulkan_submission_fence.cpp
        graphics/vulkan_image_allocation.cpp
        graphics/vulkan_memory_allocator.cpp)
    if(ANDROID)
        target_sources(ilemu_host_graphics PRIVATE
            graphics/vulkan_android_program_target.cpp)
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_sources(ilemu_host_graphics PRIVATE graphics/vulkan_fd_program_target.cpp)
    endif()
    add_dependencies(ilemu_host_graphics ilemu_vulkan_shaders)
    target_include_directories(ilemu_host_graphics PRIVATE
        "${ILEMU_VULKAN_SHADER_DIR}")
    target_include_directories(ilemu_host_graphics SYSTEM PRIVATE
        "${ILEMU_VMA_DIR}/include")
    target_link_libraries(ilemu_host_graphics PRIVATE Vulkan::Vulkan)
    target_compile_definitions(ilemu_host_graphics PRIVATE
        ILEMU_HAS_VULKAN=1)
endif()

add_library(ilemu_host_system STATIC system/resource_usage.cpp)
add_library(iLEmu::host_system ALIAS ilemu_host_system)
ilemu_configure_module(ilemu_host_system)
target_link_libraries(ilemu_host_system PUBLIC iLEmu::foundation)

add_library(ilemu_host INTERFACE)
add_library(iLEmu::host ALIAS ilemu_host)
target_link_libraries(ilemu_host INTERFACE
    iLEmu::host_audio
    iLEmu::host_video
    iLEmu::host_graphics
    iLEmu::host_system)

# Firmware storage is host work and is shared by desktop commands and Android.
if(ANDROID)
    set(ILEMU_ARCHIVE_TARGET archive_static)
else()
    find_package(LibArchive REQUIRED)
    set(ILEMU_ARCHIVE_TARGET LibArchive::LibArchive)
endif()
add_library(ilemu_host_firmware STATIC
    filesystem/firmware_storage.cpp filesystem/firmware_archive.cpp)
add_library(iLEmu::host_firmware ALIAS ilemu_host_firmware)
ilemu_configure_module(ilemu_host_firmware)
target_link_libraries(ilemu_host_firmware PUBLIC iLEmu::filesystem PRIVATE ${ILEMU_ARCHIVE_TARGET})
target_link_libraries(ilemu_host INTERFACE iLEmu::host_firmware)
