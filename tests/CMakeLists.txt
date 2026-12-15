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
