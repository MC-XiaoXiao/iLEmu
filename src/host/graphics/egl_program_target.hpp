/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include <cstdint>
namespace ilemu {
struct DisplayFrame;
class EglProgramTarget {
public:
    virtual ~EglProgramTarget() = default;
    [[nodiscard]] virtual bool publish(DisplayFrame& frame) = 0;
    [[nodiscard]] virtual bool immutable_storage() const { return false; }
    // Non-zero when the target owns/caches its own GL texture object.
    [[nodiscard]] virtual std::uint32_t cached_texture() const { return 0U; }
    // Queue any GPU release semaphore without flushing so callers destroying
    // multiple imported targets can submit a single glFlush().
    virtual bool queue_release() { return false; }
};
}
