# This Source Code Form is subject to the terms of the Mozilla Public
# License, v. 2.0. If a copy of the MPL was not distributed with this
# file, You can obtain one at https://mozilla.org/MPL/2.0/.

add_library(ilemu_telephony STATIC
    core_telephony_hle.cpp
    core_telephony_hle64.cpp)
add_library(iLEmu::telephony ALIAS ilemu_telephony)
ilemu_configure_module(ilemu_telephony)
target_link_libraries(ilemu_telephony PUBLIC
    iLEmu::foundation
    iLEmu::network)
