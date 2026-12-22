// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Resolve virtual kernel-control endpoint names and numeric
// identities.

#include "kernel/kernel_control.hpp"

#include <utility>

namespace ilemu::bsd::kernel_control {

std::optional<std::uint32_t> identifier_for_name(std::string_view name)
{
    if (name == ip_interface_name)
        return ip_interface_identifier;
    if (name == statistics_name)
        return statistics_identifier;
    if (name == source_name)
        return source_identifier;
    return std::nullopt;
}

std::optional<std::string_view> name_for_identifier(std::uint32_t identifier)
{
    if (identifier == ip_interface_identifier)
        return ip_interface_name;
    if (identifier == statistics_identifier)
        return statistics_name;
    if (identifier == source_identifier)
        return source_name;
    return std::nullopt;
}

std::uint32_t Endpoint::enqueue(std::vector<std::byte> reply)
{
    if (reply.size() > receive_space - queued_bytes_)
        return 55; // ENOBUFS
    if (replies_.empty())
        ++read_generation;
    queued_bytes_ += static_cast<std::uint32_t>(reply.size());
    replies_.push_back(std::move(reply));
    return 0;
}

std::span<const std::byte> Endpoint::next() const
{
    return replies_.empty() ? std::span<const std::byte> { } : replies_.front();
}

void Endpoint::consume()
{
    queued_bytes_ -= static_cast<std::uint32_t>(replies_.front().size());
    replies_.pop_front();
}

} // namespace ilemu::bsd::kernel_control
