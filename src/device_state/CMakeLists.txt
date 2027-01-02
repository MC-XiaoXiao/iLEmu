# SPDX-License-Identifier: GPL-3.0-or-later

add_library(ilemu_device_state STATIC
    application_installation.cpp
    darwin_versions.cpp
    darwin_build_version.cpp
    darwin_firmware_identity.cpp
    darwin_configuration.cpp
    darwin_kernel_identity.cpp
    factory_data_volume.cpp
    graphics_services_capabilities.cpp
    launchd_job_catalog.cpp
    legacy_application_containers.cpp
    lockdown_state.cpp
    network_preferences.cpp
    pthread_contract.cpp)
add_library(iLEmu::device_state ALIAS ilemu_device_state)
ilemu_configure_module(ilemu_device_state)
target_link_libraries(ilemu_device_state PUBLIC
    iLEmu::foundation iLEmu::network)
if(TARGET iLEmu::plist)
    target_link_libraries(ilemu_device_state PRIVATE iLEmu::plist iLEmu::crypto)
    target_compile_definitions(ilemu_device_state PRIVATE
        ILEMU_HAS_LIBPLIST=1)
endif()
