# SPDX-License-Identifier: GPL-3.0-or-later
find_package(Threads REQUIRED)

add_library(ilemu_native_a32 STATIC executor.cpp runner_client.cpp)
add_library(iLEmu::native_a32 ALIAS ilemu_native_a32)
target_compile_features(ilemu_native_a32 PUBLIC cxx_std_20)
target_include_directories(ilemu_native_a32 PUBLIC
    "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>")
target_link_libraries(ilemu_native_a32 PUBLIC iLEmu::execution
    PRIVATE iLEmu::arm_interpreter iLEmu::arm_memory Threads::Threads)
target_compile_options(ilemu_native_a32 PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wconversion;-Wshadow>)
