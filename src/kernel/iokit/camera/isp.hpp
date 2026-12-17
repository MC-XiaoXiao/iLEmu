// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "kernel/kernel_iokit_camera.hpp"

#include <array>

namespace ilemu::kernel_iokit::camera {

inline constexpr std::string_view h2_service_class = "AppleH2CamIn";
inline constexpr std::string_view h3_service_class = "AppleH3CamIn";
inline constexpr std::string_view h4_service_class = "AppleH4CamIn";
inline constexpr std::array isp_service_classes { h2_service_class,
    h3_service_class, h4_service_class };

MethodResult isp_method_locked(KernelSharedState&, AddressSpace&,
    std::uint32_t connection, std::uint32_t selector,
    std::span<const std::uint64_t> scalars, std::span<const std::byte> input,
    std::uint32_t scalar_capacity, std::uint32_t output_capacity, Output*);

std::uint32_t queue_h3_frame_locked(KernelSharedState&,
    std::uint32_t connection, std::uint32_t callback, std::uint32_t refcon,
    std::uint32_t surface, bool front);
std::uint32_t request_h3_still_locked(
    KernelSharedState&, std::uint32_t connection);
void note_isp_transfer_locked(KernelSharedState&, std::uint32_t source);
void abort_isp_locked(KernelSharedState&, std::uint32_t connection);
std::optional<std::uint64_t> next_isp_deadline_locked(const KernelSharedState&);
void service_due_isp_frames(KernelSharedState&, std::uint32_t pid,
    AddressSpace&, SurfaceStore&, std::uint64_t now);

} // namespace ilemu::kernel_iokit::camera
