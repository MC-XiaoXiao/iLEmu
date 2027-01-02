# SPDX-License-Identifier: GPL-3.0-or-later

add_library(ilemu_network STATIC
    apple80211_event_stream.cpp
    apple80211_layout.cpp
    darwin_network_abi.cpp
    darwin_route_socket.cpp
    dns_configuration_hle.cpp
    host_network.cpp
    host_socket_events.cpp
    necp_client.cpp
    necp_policy.cpp
    system_configuration_hle.cpp
    wifi_state.cpp)
add_library(iLEmu::network ALIAS ilemu_network)
ilemu_configure_module(ilemu_network)
target_link_libraries(ilemu_network PUBLIC iLEmu::foundation PRIVATE iLEmu::arm)
