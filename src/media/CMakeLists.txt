# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_media STATIC
    audio.cpp
    audio_input.cpp
    audio_output_gain.cpp
    pcm_sample_format.cpp
    audio_toolbox_hle.cpp
    celestial_volume_protocol.cpp
    core_audio_hle.cpp
    core_audio_native_io.cpp
    openal_stream_compatibility.cpp
    core_media_hle.cpp
    video_decoder.cpp
    video_encoder.cpp
    h264_encoder_hle.cpp
    vxd390_video_hle.cpp
    jpeg_decoder.cpp
    jpeg_encoder.cpp
    media_library_service.cpp)
add_library(iLEmu::media ALIAS ilemu_media)
ilemu_configure_module(ilemu_media)
target_link_libraries(ilemu_media PUBLIC iLEmu::foundation)
if(NOT TARGET JPEG::JPEG)
    find_package(JPEG REQUIRED)
endif()
target_link_libraries(ilemu_media PRIVATE JPEG::JPEG)
if(TARGET iLEmu::plist)
    target_link_libraries(ilemu_media PRIVATE iLEmu::plist)
    target_compile_definitions(ilemu_media PRIVATE
        ILEMU_HAS_LIBPLIST=1)
endif()
