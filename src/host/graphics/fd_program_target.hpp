/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "graphics/gles_program_target.hpp"
#include <atomic>
#include <cstdint>
#include <memory>
namespace ilemu {
// Host-only external allocations. Successful GL imports consume their FDs.
class FdProgramTarget : public GlesProgramTarget {
public:
    using GlesProgramTarget::GlesProgramTarget;
    Api api() const final { return Api::ExternalMemoryFd; }
    [[nodiscard]] virtual std::uint64_t allocation_id() const = 0;
    [[nodiscard]] virtual std::shared_ptr<const std::atomic<bool>>
    allocation_alive() const = 0;
    [[nodiscard]] virtual std::uint64_t allocation_size() const = 0;
    [[nodiscard]] virtual int export_memory_fd() const = 0;
    [[nodiscard]] virtual int export_vk_to_gl_semaphore_fd() const = 0;
    [[nodiscard]] virtual int export_gl_to_vk_semaphore_fd() const = 0;
    virtual void publish_ready() = 0;
    virtual void complete_release() = 0;
};
}
