# SPDX-License-Identifier: GPL-3.0-or-later

if(NOT TARGET OpenSSL::Crypto)
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
endif()

add_library(ilemu_filesystem STATIC host_file_rename.cpp hfs_metadata.cpp hfs_metadata_persistence.cpp hfs_bulk_attributes.cpp hfs_volume_layout.cpp hfs_catalog_lookup.cpp hfs_quota.cpp)
add_library(iLEmu::filesystem ALIAS ilemu_filesystem)
ilemu_configure_module(ilemu_filesystem)
target_link_libraries(ilemu_filesystem PUBLIC iLEmu::foundation PRIVATE OpenSSL::Crypto)
