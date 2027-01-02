// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <optional>

namespace ilemu {

class UserlandHleCall;

// The drawable's nativeWindow is a firmware-owned function table. Keep its
// allocation and buffer rotation in QuartzCore; GLES only supplies pixels.
class GuestEaglWindow {
public:
    using SurfaceCompletion =
        std::function<void(UserlandHleCall&, std::uint32_t)>;
    using WindowCompletion =
        std::function<void(UserlandHleCall&, bool, std::uint32_t)>;

    [[nodiscard]] static std::optional<GuestEaglWindow> open(
        UserlandHleCall& call, std::uint32_t address);

    void release(UserlandHleCall& call,
        std::function<void(UserlandHleCall&)> completion) const;
    void configure(UserlandHleCall& call, WindowCompletion completion) const;
    void acquire(UserlandHleCall& call, SurfaceCompletion completion) const;
    void present(UserlandHleCall& call, WindowCompletion completion) const;

    [[nodiscard]] std::uint32_t address() const { return address_; }

private:
    explicit GuestEaglWindow(std::uint32_t address) : address_ { address } { }

    std::uint32_t address_ { };
};

} // namespace ilemu
