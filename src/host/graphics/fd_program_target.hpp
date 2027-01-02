/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "graphics/gles_program_target.hpp"
#include <optional>
namespace ilemu {
// Host-only external allocations. Successful GL imports consume their FDs.
class FdProgramTarget : public GlesProgramTarget {
public:
    using GlesProgramTarget::GlesProgramTarget;
    Api api() const final { return Api::ExternalMemoryFd; }
    // Ownership identities survive handle reuse without pinning a pooled
    // allocation or making an in-flight semaphore appear retired.
    using ImportKey = std::weak_ptr<const void>;
    [[nodiscard]] virtual ImportKey allocation_key() const = 0;
    [[nodiscard]] virtual std::uint64_t allocation_size() const = 0;
    [[nodiscard]] virtual int export_memory_fd() const = 0;
    [[nodiscard]] virtual int export_ready_fd() const = 0;
    [[nodiscard]] virtual std::optional<std::uint32_t> initial_color() const = 0;
    // Only a successful final GL release permits a new Vulkan acquisition.
    virtual void released() = 0;
    // Only the exclusive GL owner can detach and reassign an acquisition.
    // Neither operation signals the external semaphore.
    void detach() { surface_.reset(); }
    virtual bool recycle(const GlesRenderer&, const std::shared_ptr<HostSurface>&,
        bool inverted, bool overwrite) = 0;
    [[nodiscard]] virtual ImportKey begin_publication() = 0;
    [[nodiscard]] virtual int export_publication_fd() const = 0;
    virtual void publish() = 0;
    [[nodiscard]] virtual bool publication_current(const GlesRenderer&, const HostSurface&) const = 0;
    [[nodiscard]] bool imported() const { return imported_; }
    void mark_imported() { imported_ = true; }

private:
    bool imported_ {};
};
}
