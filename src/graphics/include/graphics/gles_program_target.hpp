// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <array>
#include <cstdint>
#include <memory>

namespace ilemu {
enum class AttachmentInitMode : std::uint8_t { Load, Clear, Continue };
inline constexpr std::size_t gles_target_count = 8;
inline constexpr std::uint64_t gles_target_budget = 24U * 1024U * 1024U;
constexpr std::uint64_t gles_target_bytes(std::uint32_t width, std::uint32_t height)
{
    // Reserve RGBA8, packed D24S8 and the optional emulated fetch copy.
    // A later fetch draw can then allocate its copy without evicting a pin.
    return static_cast<std::uint64_t>(width) * height * 12U;
}

class GlesRenderer;
class HostSurface;

// An owned host shader target. Capture and publication stay on the host GPU;
// no driver handles cross into the guest graphics model.
class GlesProgramTarget {
public:
    enum class Api { None, AndroidHardwareBuffer, ExternalMemoryFd };
    using DeviceUuid = std::array<std::uint8_t, 16>;
    struct DeviceIdentity {
        DeviceUuid uuid, driver;
        bool operator==(const DeviceIdentity&) const = default;
    };
    struct Identity {
        Api api { Api::None };
        DeviceIdentity device { };
        bool operator==(const Identity&) const = default;
    };
    [[nodiscard]] Identity identity() const { return { api(), device_ }; }
    virtual ~GlesProgramTarget() = default;
    [[nodiscard]] virtual Api api() const = 0;
    [[nodiscard]] const std::shared_ptr<HostSurface>& surface() const
    {
        return surface_;
    }

    // Worker-only. Publication copies the entire image and returns ownership
    // to the shader API. A later draw consumes this exact snapshot once.
    void published();
    [[nodiscard]] bool reusable_by(const GlesRenderer& renderer,
        const HostSurface& surface, std::uint64_t through) const;
    void invalidate_publication() { published_generation_ = 0; }

protected:
    GlesProgramTarget(std::shared_ptr<GlesRenderer> owner,
        std::shared_ptr<HostSurface> surface, DeviceIdentity device = { })
        : owner_ { std::move(owner) }
        , surface_ { std::move(surface) }
        , device_ { device }
    {
    }
    // The imported allocation must be destroyed before its device.
    std::shared_ptr<GlesRenderer> owner_;
    std::shared_ptr<HostSurface> surface_;
    DeviceIdentity device_;

private:
    std::uint64_t published_generation_ { }, incarnation_ { }, revision_ { };
};
}
