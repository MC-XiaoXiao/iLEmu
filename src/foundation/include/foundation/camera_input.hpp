// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace ilemu {

enum class CameraFacing : std::uint8_t { Back, Front, Count };
enum class CameraPixelFormat : std::uint8_t { Nv12, Argb8888 };

struct CameraDeviceDescriptor {
    bool available { };
    unsigned sensor_orientation_degrees { };
    unsigned max_width { }, max_height { };
    bool has_autofocus { }, has_flash { };
};

struct CameraStreamConfig {
    unsigned width { }, height { }, fps { 30 };
};

struct CameraFrameView {
    std::uint64_t sequence { }, timestamp_ns { };
    CameraFacing facing { };
    unsigned width { }, height { }, sensor_orientation_degrees { };
    CameraPixelFormat pixel_format { CameraPixelFormat::Nv12 };
    // NV12 is tight Y followed by width bytes of UV per pair of rows.
    std::vector<std::uint8_t> bytes;
};
using CameraFrameSnapshot = std::shared_ptr<const CameraFrameView>;

struct CameraStreamController {
    std::function<void(CameraFacing, CameraStreamConfig)> on_open_stream;
    std::function<void(CameraFacing)> on_close_stream;
    std::function<void(CameraFacing, unsigned, unsigned)> on_request_still;
    std::function<void(CameraFacing, CameraStreamConfig)> on_prepare_stream;
};

class CameraStreamLease;
class CameraInput;

// A weak reference to the sensor behind an ISP buffer. A video consumer
// must never extend the stream past the guest's Stop or lens switch.
struct CameraPreview {
    std::weak_ptr<CameraInput> input;
    std::weak_ptr<CameraStreamLease> lease;
    CameraFacing facing;
    unsigned rotation;
    bool mirror;
    unsigned width, height;
    // Source region before the preview blit (including stabilization margins).
    unsigned x { }, y { }, crop_width { }, crop_height { };
    std::uint64_t timestamp_ns { };
};

class CameraInput {
public:
    CameraInput();
    CameraInput(const CameraInput&) = delete;
    CameraInput& operator=(const CameraInput&) = delete;
    void reset();
    void set_controller(std::shared_ptr<CameraStreamController>);
    void set_device(CameraFacing, CameraDeviceDescriptor);
    [[nodiscard]] CameraDeviceDescriptor device(CameraFacing) const;
    bool publish_nv12(CameraFacing, unsigned width, unsigned height,
        unsigned orientation, std::uint64_t timestamp_ns,
        std::span<const std::uint8_t> y, unsigned y_stride,
        std::span<const std::uint8_t> u, std::span<const std::uint8_t> v,
        unsigned uv_row_stride, unsigned uv_pixel_stride);
    // Invalidate only on physical close, not a debounced lease release.
    void clear_frames(CameraFacing, bool failed = false);
    [[nodiscard]] bool stream_failed(CameraFacing) const;
    // Runs on the producer thread. Releasing the subscription does not
    // join an in-flight callback.
    using FrameHandler = std::function<void(CameraFrameSnapshot)>;
    [[nodiscard]] std::shared_ptr<void> subscribe(CameraFacing, FrameHandler);
    [[nodiscard]] CameraFrameSnapshot acquire_latest(CameraFacing) const;
    // A sensor power-up hint may prepare an idle device, but does not
    // authorize capture or count as an active stream.
    void prepare_stream(CameraFacing, CameraStreamConfig);
    [[nodiscard]] std::shared_ptr<CameraStreamLease> acquire_stream(
        CameraFacing, CameraStreamConfig);
    // A continuous high-resolution stream can satisfy this hint directly.
    void request_still(CameraFacing, unsigned width, unsigned height);
    [[nodiscard]] std::uint64_t published_frames(CameraFacing) const;
    [[nodiscard]] unsigned active_streams(CameraFacing) const;
    [[nodiscard]] unsigned last_width(CameraFacing) const;
    [[nodiscard]] unsigned last_height(CameraFacing) const;
    [[nodiscard]] unsigned last_orientation(CameraFacing) const;

private:
    struct State;
    std::shared_ptr<State> state_;
};
} // namespace ilemu
