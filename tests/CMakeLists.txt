add_executable(hid_identity_test hid_identity_test.cpp)
ilemu_configure_target(hid_identity_test)
target_include_directories(hid_identity_test PRIVATE
    ../src/kernel ../src/kernel/include ../src/foundation/include)
add_test(NAME hid.identity.sequential COMMAND hid_identity_test sequential)
add_test(NAME hid.identity.concurrent COMMAND hid_identity_test concurrent)

add_executable(hid_service_delivery_test hid_service_delivery_test.cpp)
ilemu_configure_target(hid_service_delivery_test)
target_include_directories(hid_service_delivery_test PRIVATE ../src/kernel)
add_test(NAME hid.service_delivery COMMAND hid_service_delivery_test)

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

    if(TARGET ilemu_vulkan_shaders)
        add_executable(gles_vulkan_test gles_vulkan_test.cpp)
        ilemu_configure_target(gles_vulkan_test)
        target_compile_options(gles_vulkan_test PRIVATE -UNDEBUG)
        target_include_directories(gles_vulkan_test PRIVATE ../src/host/graphics)
        target_link_libraries(gles_vulkan_test PRIVATE iLEmu::host_graphics Vulkan::Vulkan)
        if(HOST_GLES_FOUND)
            target_compile_options(gles_vulkan_test PRIVATE -fno-access-control)
            target_compile_definitions(gles_vulkan_test PRIVATE ILEMU_TEST_EGL=1)
            target_link_libraries(gles_vulkan_test PRIVATE iLEmu::kernel_graphics iLEmu::core iLEmu::media iLEmu::arm)
        endif()
        target_link_options(gles_vulkan_test PRIVATE -Wl,--wrap=vkQueueSubmit)
        add_test(NAME gles.vulkan COMMAND gles_vulkan_test)
        set_tests_properties(gles.vulkan PROPERTIES SKIP_RETURN_CODE 77)
    endif()

    add_executable(shared_cache_plan_test shared_cache_plan_test.cpp)
    ilemu_configure_target(shared_cache_plan_test)
    target_compile_options(shared_cache_plan_test PRIVATE -UNDEBUG -fno-access-control)
    target_link_libraries(shared_cache_plan_test PRIVATE iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME hle.shared_cache_plan COMMAND shared_cache_plan_test)

    add_executable(shared_region_slide_test shared_region_slide_test.cpp)
    ilemu_configure_target(shared_region_slide_test)
    target_compile_options(shared_region_slide_test PRIVATE -UNDEBUG -fno-access-control)
    target_include_directories(shared_region_slide_test PRIVATE ../src/kernel)
    target_link_libraries(shared_region_slide_test PRIVATE iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME shared_region_slide COMMAND shared_region_slide_test)

    add_executable(jit_poll_test jit_poll_test.cpp)
    target_compile_options(jit_poll_test PRIVATE -UNDEBUG -fno-access-control)
    target_include_directories(jit_poll_test PRIVATE ../src/kernel ../src/runtime)
    target_link_libraries(jit_poll_test PRIVATE iLEmu::runtime iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME jit.poll COMMAND jit_poll_test)
endif()

if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(jit_lifecycle_test jit_lifecycle_test.cpp)
    ilemu_configure_target(jit_lifecycle_test)
    target_compile_options(jit_lifecycle_test PRIVATE -UNDEBUG)
    target_include_directories(jit_lifecycle_test PRIVATE ../src/runtime)
    target_link_libraries(jit_lifecycle_test PRIVATE iLEmu::runtime iLEmu::core iLEmu::media iLEmu::arm)
    add_test(NAME jit.lifecycle COMMAND jit_lifecycle_test)

    # The platform codec is Android-only. Exercise the actual pack reader,
    # compressor, signing, rotation and writer with a non-executable test codec.
    find_library(ILEMU_TEST_LZ4 lz4)
    find_path(ILEMU_TEST_LZ4_INCLUDE lz4.h)
    if(ILEMU_TEST_LZ4 AND ILEMU_TEST_LZ4_INCLUDE)
        find_package(OpenSSL REQUIRED COMPONENTS Crypto)
        add_executable(jit_native_cache_test jit_native_cache_test.cpp
            ../src/foundation/jit_native_cache.cpp)
        ilemu_configure_target(jit_native_cache_test)
        target_compile_options(jit_native_cache_test PRIVATE -UNDEBUG)
        target_link_options(jit_native_cache_test PRIVATE -Wl,--wrap=fstatvfs -Wl,--wrap=pread -Wl,--wrap=LZ4_decompress_safe)
        target_compile_definitions(jit_native_cache_test PRIVATE
            ILEMU_NATIVE_CACHE_TESTING
            ILEMU_DYNARMIC_BUILD_FINGERPRINT=${ILEMU_DYNARMIC_BUILD_FINGERPRINT}
            SerializeNativeCodeTemplate=SerializeTestTemplate
            DeserializeNativeCodeTemplate=DeserializeTestTemplate
            NativeCodeTemplateCacheIdentity=TestTemplateIdentity)
        target_include_directories(jit_native_cache_test PRIVATE ${ILEMU_TEST_LZ4_INCLUDE})
        target_link_libraries(jit_native_cache_test PRIVATE iLEmu::foundation
            OpenSSL::Crypto ${ILEMU_TEST_LZ4})
        add_test(NAME jit.native_cache COMMAND jit_native_cache_test)
    endif()
endif()
