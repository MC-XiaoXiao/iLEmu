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
    # Like the native VM checks, supply a synthetic guest memory image.
    add_executable(gles_frontend_test gles_frontend_test.cpp)
    target_compile_options(gles_frontend_test PRIVATE -UNDEBUG -fno-access-control)
    target_link_libraries(gles_frontend_test PRIVATE iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME gles.frontend COMMAND gles_frontend_test)

    add_executable(gles_profile_test gles_profile_test.cpp)
    target_compile_options(gles_profile_test PRIVATE -UNDEBUG)
    target_include_directories(gles_profile_test PRIVATE ../src/graphics)
    target_link_libraries(gles_profile_test PRIVATE iLEmu::graphics)
    add_test(NAME gles.profile COMMAND gles_profile_test)

    add_executable(jit_poll_test jit_poll_test.cpp)
    target_compile_options(jit_poll_test PRIVATE -UNDEBUG -fno-access-control)
    target_include_directories(jit_poll_test PRIVATE ../src/kernel ../src/runtime)
    target_link_libraries(jit_poll_test PRIVATE iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME jit.poll COMMAND jit_poll_test)
endif()
