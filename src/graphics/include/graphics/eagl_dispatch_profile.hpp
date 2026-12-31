// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Recognize the EAGL context and dispatch-table calling conventions.

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace ilemu {

class DyldSharedCache;

namespace eagl_gli {
    inline constexpr std::uint32_t context_priority = 608;
    inline constexpr std::uint32_t framebuffer_swap_signal = 705;
    inline constexpr std::uint32_t iosurface_attachment = 0x38e;
    inline constexpr std::uint32_t iosurface_orientation = 921;
    inline constexpr std::uint32_t shared_es3_objects = 927;
    inline constexpr char explicit_priority_entitlement[] =
        "com.apple.private.allow-explicit-graphics-priority";
}

// The ARM32 GLI ABI keeps an opaque context followed by a function table.
// Resolve slots from the firmware's public wrappers instead of assuming that
// an entry has the same index across driver revisions.
class EaglContextFirstArm32Profile {
public:
    [[nodiscard]] static std::span<const std::uint8_t> guest_frontend();
    // The native GLI dispatch-size query selects the ABI, independently of
    // firmware release names and of the host renderer's capabilities.
    [[nodiscard]] static std::optional<EaglContextFirstArm32Profile>
        from_dispatch_bytes(std::uint32_t bytes);
    [[nodiscard]] std::uint32_t dispatch_bytes() const { return dispatch_bytes_; }
    [[nodiscard]] std::optional<std::uint32_t> client_api(std::uint32_t flags) const;
    static constexpr std::uint32_t context_offset = 0x10U;
    static constexpr std::uint32_t front_dispatch_offset = 0x14U;

    [[nodiscard]] std::optional<std::uint32_t> dispatch_slot(
        std::span<const std::byte> thumb_wrapper) const;

private:
    explicit EaglContextFirstArm32Profile(std::uint32_t bytes)
        : dispatch_bytes_ { bytes } { }
    std::uint32_t dispatch_bytes_;
};

// The stock ARM64 macros can call the private context table directly.
class EaglContextFirstArm64Profile {
public:
    struct QuartzCoreBitmap {
        struct Upload {
            std::uint64_t dispatch_load, return_address;
            std::uint32_t load_instruction, branch_instruction;
            bool mip_loop;
        };
        std::array<Upload, 2> uploads;
        std::uint64_t vtable;
    };
    struct Functions {
        struct HostEntries {
            std::uint64_t choose_pixel_format, destroy_pixel_format, create_context;
            std::uint64_t create_shared, retain_shared, release_shared;
            std::vector<std::uint32_t> slots;
            std::vector<std::uint32_t> programmable_slots { };
            std::vector<std::optional<std::uint32_t>> extension_slots { };
            std::optional<QuartzCoreBitmap> quartzcore_bitmap { };
            std::uint64_t bind_view {}, present_view {}, surface_id {}, get_version {};
        };
        std::uint64_t create_context_with_shared;
        std::uint64_t destroy_context;
        std::uint64_t get_integer;
        std::uint64_t set_integer;
        // One slot per requested GL symbol, in request order.
        std::vector<std::uint32_t> slots;
        std::optional<HostEntries> host;
    };

    [[nodiscard]] static std::optional<EaglContextFirstArm64Profile>
    from_dispatch_bytes(std::uint32_t bytes);
    static constexpr std::uint32_t dispatch_bytes = 0x2058;
    static constexpr std::uint32_t context_offset = 0x20;
    static constexpr std::uint32_t front_dispatch_offset = 0x28;
    static constexpr std::uint32_t back_dispatch_offset =
        front_dispatch_offset + dispatch_bytes;

    [[nodiscard]] std::optional<std::uint32_t> client_api(
        std::uint64_t flags) const;
    [[nodiscard]] std::optional<std::uint32_t> dispatch_slot(
        std::span<const std::byte> arm64_wrapper) const;
    [[nodiscard]] std::optional<Functions> resolve_functions(
        const DyldSharedCache& cache,
        std::span<const std::string_view> gl_symbols,
        std::span<const std::string_view> host_gl_symbols = {},
        std::span<const std::string_view> programmable_symbols = {},
        std::span<const std::string_view> extension_symbols = {}) const;
};

} // namespace ilemu
