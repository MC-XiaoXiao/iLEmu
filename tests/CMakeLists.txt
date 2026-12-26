add_executable(hid_identity_test hid_identity_test.cpp)
ilemu_configure_target(hid_identity_test)
target_include_directories(hid_identity_test PRIVATE
    ../src/kernel ../src/kernel/include ../src/foundation/include)
add_test(NAME hid.identity.sequential COMMAND hid_identity_test sequential)
add_test(NAME hid.identity.concurrent COMMAND hid_identity_test concurrent)

add_executable(jit_pressure_test jit_pressure_test.cpp)
ilemu_configure_target(jit_pressure_test)
target_link_libraries(jit_pressure_test PRIVATE iLEmu::foundation)
add_test(NAME jit.pressure COMMAND jit_pressure_test)

add_executable(jit_activity_test jit_activity_test.cpp)
ilemu_configure_target(jit_activity_test)
target_include_directories(jit_activity_test PRIVATE ../src/runtime)
target_link_libraries(jit_activity_test PRIVATE iLEmu::runtime)
add_test(NAME jit.suspended_retirement COMMAND jit_activity_test)

add_executable(hid_accelerometer_test hid_accelerometer_test.cpp)
ilemu_configure_target(hid_accelerometer_test)
target_include_directories(hid_accelerometer_test PRIVATE ../src/kernel/include)
target_link_libraries(hid_accelerometer_test PRIVATE iLEmu::foundation)
add_test(NAME hid.accelerometer COMMAND hid_accelerometer_test)

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_executable(runner_transfer_test runner_transfer_test.c)
    target_compile_options(runner_transfer_test PRIVATE -UNDEBUG -Wall -Wextra)
    add_test(NAME native.runner_transfer COMMAND runner_transfer_test)

    # Exercise Android's pipe/memfd transport with a native Linux helper.
    add_executable(native_memory_test native_memory_test.cpp ../src/execution/native_a32/runner_client.cpp)
    target_compile_definitions(native_memory_test PRIVATE ILEMU_A32_TEST_EXCHANGE
        ILEMU_A32_TEST_HELPER="$<TARGET_FILE:runner_transfer_test>")
    add_dependencies(native_memory_test runner_transfer_test)
    target_compile_options(native_memory_test PRIVATE -UNDEBUG -fno-access-control)
    target_include_directories(native_memory_test PRIVATE ../src/runtime)
    target_link_libraries(native_memory_test PRIVATE iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME native.memory COMMAND native_memory_test)

    find_package(LibArchive REQUIRED)
    add_executable(firmware_mapping_test firmware_mapping_test.cpp)
    target_compile_options(firmware_mapping_test PRIVATE -UNDEBUG)
    target_link_libraries(firmware_mapping_test PRIVATE
        iLEmu::host_firmware iLEmu::foundation LibArchive::LibArchive)
    add_test(NAME firmware.mapping COMMAND firmware_mapping_test)

    add_executable(indexed_polling_test indexed_polling_test.cpp)
    target_compile_options(indexed_polling_test PRIVATE -UNDEBUG -fno-access-control)
    target_include_directories(indexed_polling_test PRIVATE ../src/runtime)
    target_link_libraries(indexed_polling_test PRIVATE iLEmu::runtime iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME native.indexed_polling COMMAND indexed_polling_test)

    # Like the native VM checks, supply a synthetic guest memory image.
    add_executable(gles_frontend_test gles_frontend_test.cpp)
    target_compile_options(gles_frontend_test PRIVATE -UNDEBUG -fno-access-control)
    target_link_libraries(gles_frontend_test PRIVATE iLEmu::core iLEmu::media iLEmu::arm)
    if(HOST_GLES_FOUND)
        target_compile_definitions(gles_frontend_test PRIVATE GLES_TEST_EGL)
        target_link_libraries(gles_frontend_test PRIVATE iLEmu::host_graphics)
    endif()
    if(TARGET ilemu_vulkan_shaders)
        target_compile_definitions(gles_frontend_test PRIVATE GLES_TEST_VULKAN)
        target_link_libraries(gles_frontend_test PRIVATE iLEmu::host_graphics)
    endif()
    # Exercise the real ARM producer when a cross assembler is available.
    find_program(GLES_TEST_CLANG clang)
    find_program(GLES_TEST_OBJCOPY llvm-objcopy)
    if(GLES_TEST_CLANG AND GLES_TEST_OBJCOPY)
        foreach(image gles_guest gles_guest_gli)
            set(guest "${CMAKE_CURRENT_BINARY_DIR}/${image}_test")
            set(source "${PROJECT_SOURCE_DIR}/src/kernel/graphics/${image}.S")
            set(embed "${PROJECT_SOURCE_DIR}/cmake/embed_arm_guest.cmake")
            add_custom_command(OUTPUT "${guest}.inc"
                COMMAND "${GLES_TEST_CLANG}" --target=armv6-none-eabi -c "${source}" -o "${guest}.o"
                COMMAND "${GLES_TEST_OBJCOPY}" -O binary --only-section=.text "${guest}.o" "${guest}.bin"
                COMMAND "${CMAKE_COMMAND}" "-DINPUT=${guest}.bin" "-DOUTPUT=${guest}.inc" -P "${embed}"
                COMMAND "${CMAKE_COMMAND}" -E rm -f "${guest}.o" "${guest}.bin"
                DEPENDS "${source}" "${embed}"
                    "${PROJECT_SOURCE_DIR}/src/kernel/graphics/gles_guest_entry.inc"
                    "${PROJECT_SOURCE_DIR}/src/kernel/graphics/gles_guest_draw.inc" VERBATIM)
            target_sources(gles_frontend_test PRIVATE "${guest}.inc")
        endforeach()
        target_include_directories(gles_frontend_test PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_definitions(gles_frontend_test PRIVATE GLES_TEST_ARM_IMAGE)
    endif()
    add_test(NAME gles.frontend COMMAND gles_frontend_test)
endif()

add_executable(interpreter_assist_test interpreter_assist_test.cpp)
target_compile_options(interpreter_assist_test PRIVATE -UNDEBUG)
target_link_libraries(interpreter_assist_test PRIVATE iLEmu::arm_interpreter)
add_test(NAME arm.interpreter_assist COMMAND interpreter_assist_test)
