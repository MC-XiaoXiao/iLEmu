# SPDX-License-Identifier: GPL-3.0-or-later
add_library(ilemu_arm64 STATIC
    compiler/address_register_plan.cpp
    compiler/address_segments.cpp
    compiler/address_windows.cpp
    compiler/compiler.cpp
    compiler/flag_effects.cpp
    compiler/instruction_window.cpp
    compiler/scalar_register_plan.cpp
    compiler/shift_count_range.cpp

    emit/address_cache.cpp
    emit/address_registers.cpp
    emit/core_vector_move_emitter.cpp
    emit/dsp_multiply_emitter.cpp
    emit/dual_halfword_multiply_emitter.cpp
    emit/exclusive_emitter.cpp
    emit/floating_arithmetic_emitter.cpp
    emit/floating_comparison_emitter.cpp
    emit/floating_emitter.cpp
    emit/floating_immediate_emitter.cpp
    emit/integer_emitter.cpp
    emit/logical_emitter.cpp
    emit/memory_emitter.cpp
    emit/multiple_emitter.cpp
    emit/multiply_emitter.cpp
    emit/parallel_arithmetic_emitter.cpp
    emit/parallel_byte_arithmetic_emitter.cpp
    emit/parallel_saturating_emitter.cpp
    emit/register_shift_emitter.cpp
    emit/saturating_arithmetic_emitter.cpp
    emit/scalar_saturation_emitter.cpp
    emit/simd_conversion_emitter.cpp
    emit/simd_emitter.cpp
    emit/simd_floating_emitter.cpp
    emit/simd_immediate_emitter.cpp
    emit/simd_integer_emitter.cpp
    emit/simd_reverse_emitter.cpp
    emit/simd_shift_emitter.cpp
    emit/system_emitter.cpp
    emit/transform_emitter.cpp
    emit/vector_memory_emitter.cpp
    emit/vector_split_emitter.cpp
    emit/vfp_memory_emitter.cpp

    cache/code_cache.cpp
    cache/continuation_scope.cpp
    cache/native_continuations.cpp
    cache/shared_compilation_cache.cpp
    cache/trace_views.cpp

    runtime/executor.cpp)
add_library(iLEmu::arm64 ALIAS ilemu_arm64)
target_link_libraries(ilemu_arm64 PUBLIC iLEmu::execution PRIVATE iLEmu::arm iLEmu::arm_memory iLEmu::arm_interpreter)
target_include_directories(ilemu_arm64
    PUBLIC "$<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>"
    PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}")
target_include_directories(ilemu_arm64 SYSTEM PRIVATE "${ILEMU_OAKNUT_INCLUDE_DIR}")
target_compile_options(ilemu_arm64 PRIVATE
    $<$<CXX_COMPILER_ID:GNU,Clang>:-Wall;-Wextra;-Wconversion;-Wshadow>)
