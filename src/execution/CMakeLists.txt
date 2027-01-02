# SPDX-License-Identifier: GPL-3.0-or-later
# The execution module can also build without the simulator or a Dynarmic build.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    cmake_minimum_required(VERSION 3.20)
    project(ilemu_execution LANGUAGES CXX)
endif()

add_library(ilemu_execution INTERFACE)
add_library(iLEmu::execution ALIAS ilemu_execution)
target_compile_features(ilemu_execution INTERFACE cxx_std_20)
target_include_directories(ilemu_execution INTERFACE
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")

find_path(ILEMU_OAKNUT_INCLUDE_DIR oaknut/oaknut.hpp
    HINTS "${CMAKE_CURRENT_SOURCE_DIR}/../../external/dynarmic/externals/oaknut/include"
    DOC "Independent Oaknut assembler include directory"
    NO_CMAKE_FIND_ROOT_PATH)
if(NOT ILEMU_OAKNUT_INCLUDE_DIR)
    message(FATAL_ERROR "Oaknut headers required; set ILEMU_OAKNUT_INCLUDE_DIR")
endif()

add_subdirectory(arm)
add_subdirectory(arm_memory)
add_subdirectory(arm_interpreter)
add_subdirectory(arm_to_arm64)
add_subdirectory(host_execution)
add_subdirectory(native_a32)
