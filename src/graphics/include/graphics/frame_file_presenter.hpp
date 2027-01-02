// SPDX-License-Identifier: GPL-3.0-or-later
//
// Write headless display frames atomically to image files.

#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <vector>

namespace ilemu {

struct DisplayFrame;

// Headless display sink that atomically replaces a PNG, BMP, or portable
// pixmap with the most recently presented frame. The suffix selects PNG/BMP;
// other suffixes retain the original PPM output for compatibility.
class FrameFilePresenter {
public:
    explicit FrameFilePresenter(std::filesystem::path path);

    void present(const DisplayFrame& frame);
    void set_enabled(bool enabled) noexcept;
    bool enabled() const noexcept;

private:
    std::filesystem::path path_;
    std::mutex mutex_;
    std::vector<std::uint32_t> last_png_pixels_;
    std::uint32_t last_png_width_ {};
    std::atomic_bool enabled_ { true };
};

} // namespace ilemu
