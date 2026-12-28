/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "graphics/gles_program_target.hpp"
#include <optional>
namespace ilemu {
// Host-only external allocations. Successful GL imports consume their FDs.
class FdProgramTarget : public GlesProgramTarget {
public:
    using GlesProgramTarget::GlesProgramTarget;
    Api api() const final { return Api::ExternalMemoryFd; }
    [[nodiscard]] virtual std::uint64_t allocation_size() const = 0;
    [[nodiscard]] virtual int export_memory_fd() const = 0;
    [[nodiscard]] virtual int export_ready_fd() const = 0;
    [[nodiscard]] virtual std::optional<std::uint32_t> initial_color() const = 0;
    // Only a successful final GL release permits a new Vulkan acquisition.
    virtual void released() = 0;
    [[nodiscard]] virtual int begin_publication() = 0;
    [[nodiscard]] virtual int publish() = 0;
    [[nodiscard]] virtual bool publication_current(const GlesRenderer&, const HostSurface&) const = 0;
    [[nodiscard]] bool imported() const { return imported_; }
    void mark_imported() { imported_ = true; }

private:
    bool imported_ {};
};
}
