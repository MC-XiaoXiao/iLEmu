// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/host_graphics.hpp"
#include "graphics/surface_store.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace ilemu {

// The video processors normally draw into IOSurface-backed framebuffer
// attachments. Resolve both CVPixelBuffer handles through the guest to keep
// CoreVideo object layouts out of the adapter.
class VideoTransform : public std::enable_shared_from_this<VideoTransform> {
    using Word = std::uint32_t;
    using Matrix = std::array<float, 9>;
    static constexpr Matrix identity { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
    static constexpr auto pixel_surface = "_CVPixelBufferGetIOSurface";
    static constexpr auto surface_id = "_IOSurfaceGetID";
    static constexpr auto array_apply = "_AffineTransformArrayApply";

public:
    static void install(UserlandHleRegistry& registry,
        const std::shared_ptr<SurfaceStore>& surfaces)
    {
        registry.register_guest_function(
            "/CoreVideo.framework/CoreVideo", pixel_surface);
        registry.register_guest_function(
            "/IOSurface.framework/IOSurface", surface_id);
        for (const auto* image :
            { "/VideoProcessors/GyroVideoStabilization.videoprocessor",
                "/VideoProcessors/ImageStabilization.videoprocessor" }) {
            for (const auto* symbol :
                { "_AffineTransformApply", array_apply }) {
                registry.register_function(
                    image, symbol,
                    [surfaces](UserlandHleCall& call) {
                        auto op = std::make_shared<VideoTransform>();
                        if (!call.argument(0) || !call.argument(1) ||
                            !call.argument(2) ||
                            !call.symbol_address(pixel_surface) ||
                            !call.symbol_address(surface_id) ||
                            !op->read_transforms(call))
                            return call.resume_original_persistently();
                        op->surfaces_ = surfaces;
                        op->destination_ = call.argument(2);
                        op->resolve(call, call.argument(1));
                    },
                    UserlandHleRegistry::SymbolLookup::ImageAndCacheLocals);
            }
        }
    }

private:
    std::shared_ptr<SurfaceStore> surfaces_;
    Word destination_ { }, source_id_ { }, rows_ { };
    std::vector<Matrix> matrices_;

    bool read_transforms(UserlandHleCall& call)
    {
        const bool array = call.symbol() == array_apply;
        const auto count = array ? call.argument(3) : 1U;
        const auto address = call.argument(array ? 4 : 3);
        rows_ = array ? call.argument(5) : 0U;
        // A single affine transform omits the final homogeneous row.
        const auto elements = array ? 9U : 6U;
        if (std::endian::native != std::endian::little || !address || !count ||
            count > 4096 || (count > 1 && !rows_))
            return false;
        matrices_.resize(count, identity);
        auto bytes = std::as_writable_bytes(std::span { matrices_ });
        if (!call.memory().copy_out(address,
                bytes.first(std::size_t(count) * elements * sizeof(float))))
            return false;
        // Leave projective division and clipping to the firmware renderer.
        return std::ranges::all_of(matrices_, [](const Matrix& m) {
            return m[6] == 0 && m[7] == 0 && m[8] == 1 &&
                   std::ranges::all_of(
                       m, [](float x) { return std::isfinite(x); });
        });
    }

    void resolve(UserlandHleCall& call, Word buffer)
    {
        call.cpu().registers()[0] = buffer;
        if (!call.call_guest_function(pixel_surface,
                [self = shared_from_this()](UserlandHleCall& surface) {
                    if (!surface.argument(0) ||
                        !surface.call_guest_function(
                            surface_id, [self](UserlandHleCall& id) {
                                const auto value = id.argument(0);
                                if (!value)
                                    return id.set_return(0);
                                if (!self->source_id_) {
                                    self->source_id_ = value;
                                    return self->resolve(
                                        id, self->destination_);
                                }
                                id.set_return(self->apply(id.memory(), value));
                            }))
                        surface.set_return(0);
                }))
            call.set_return(0);
    }

    bool apply(AddressSpace& memory, Word destination_id) const
    {
        const auto src = surfaces_->find(source_id_);
        const auto dst = surfaces_->find(destination_id);
        if (!src || !dst || !dst->width || !dst->height ||
            src->width < dst->width || src->height < dst->height ||
            (matrices_.size() > 1 &&
                (dst->height - 1) / rows_ + 1 != matrices_.size()))
            return false;

        // The capture frame includes stabilization margins. Identity and
        // uniform integer translations can copy a crop without resampling.
        const auto& first = matrices_.front();
        const auto left = (src->width - dst->width) * 0.5 + first[2];
        const auto top = (src->height - dst->height) * 0.5 + first[5];
        if (first[0] == 1 && first[1] == 0 && first[3] == 0 && first[4] == 1 &&
            left >= 0 && left <= src->width - dst->width && top >= 0 &&
            top <= src->height - dst->height && left == std::floor(left) &&
            top == std::floor(top) &&
            (!surface_is_nv12(src->pixel_format) ||
                !((unsigned(left) | unsigned(top)) & 1U)) &&
            std::ranges::all_of(
                matrices_, [&](const Matrix& m) { return m == first; })) {
            const HostRectangle region { std::int32_t(left), std::int32_t(top),
                dst->width, dst->height };
            if (!surfaces_->transfer_scaled(
                    memory, source_id_, destination_id, 0, false, &region))
                return false;
            auto preview = surfaces_->camera_preview(source_id_);
            if (preview) {
                preview->x = unsigned(left);
                preview->y = unsigned(top);
                preview->crop_width = dst->width;
                preview->crop_height = dst->height;
            }
            surfaces_->set_camera_preview(destination_id, std::move(preview));
            return true;
        }
        if (!src->valid_nv12() || !dst->valid_nv12() ||
            src->pixel_format != dst->pixel_format ||
            (std::uint64_t(src->base) + src->allocation_size > dst->base &&
                std::uint64_t(dst->base) + dst->allocation_size > src->base))
            return false;
        surfaces_->set_camera_preview(destination_id, std::nullopt);
        return warp_plane(memory, *src, *dst, 0) &&
               warp_plane(memory, *src, *dst, 1);
    }

    bool warp_plane(AddressSpace& memory, const SurfaceStore::Backing& src,
        const SurfaceStore::Backing& dst, unsigned plane) const
    {
        const auto& in = src.planes[plane];
        const auto& out = dst.planes[plane];
        const auto channels = 1U << plane;
        const auto width = src.width >> plane, height = src.height >> plane;
        // Only one input plane and one output row are live. Do not copy
        // padding, plane headers or auxiliary camera data.
        std::vector<std::uint8_t> pixels(std::size_t(src.width) * height);
        for (unsigned y = 0; y < height; ++y) {
            auto row = std::span { pixels }.subspan(
                std::size_t(y) * src.width, src.width);
            if (!memory.copy_out(src.base + in.offset + y * in.bytes_per_row,
                    std::as_writable_bytes(row)))
                return false;
        }
        std::vector<std::uint8_t> row(dst.width);
        const auto left = 0.5 * (src.width - dst.width);
        const auto top = 0.5 * (src.height - dst.height);
        const auto stride = matrices_.size() == 1 ? dst.height : rows_;
        for (unsigned y = 0; y < (dst.height >> plane); ++y) {
            const auto line = (y + 0.5) * channels;
            const auto band = unsigned(line) / stride;
            const auto start = band * stride;
            const auto end = start + std::min(stride, dst.height - start);
            const auto v = (line - start) / (end - start);
            const auto& a = matrices_[band];
            const auto& b = matrices_[std::min<std::size_t>(
                band + 1, matrices_.size() - 1)];
            // The firmware draws a triangle strip with two vertices per
            // matrix and repeats the final pair. Interpolate the transformed
            // coordinates on each side of the strip's diagonal.
            const auto coordinate = [&](unsigned i, double x) {
                const auto first =
                    a[i] * left + a[i + 1] * (top + start) + a[i + 2];
                const auto last =
                    b[i] * left + b[i + 1] * (top + end) + b[i + 2];
                const auto split = dst.width * (1 - v);
                const auto sample = first + v * (last - first) +
                                    a[i] * std::min(x, split) +
                                    b[i] * std::max(0.0, x - split);
                return sample / channels - 0.5;
            };
            for (unsigned x = 0; x < dst.width; x += channels) {
                const auto center = x + channels * 0.5;
                const auto sx =
                    std::clamp(coordinate(0, center), 0.0, double(width - 1));
                const auto sy =
                    std::clamp(coordinate(3, center), 0.0, double(height - 1));
                const auto ix = unsigned(sx), iy = unsigned(sy);
                const auto rx = std::min(ix + 1, width - 1);
                const auto ry = std::min(iy + 1, height - 1);
                for (unsigned c = 0; c < channels; ++c) {
                    const auto horizontal = [&](unsigned py) {
                        const auto* p =
                            pixels.data() + std::size_t(py) * src.width + c;
                        return p[ix * channels] +
                               (sx - ix) *
                                   (p[rx * channels] - p[ix * channels]);
                    };
                    const auto upper = horizontal(iy);
                    row[x + c] = std::uint8_t(
                        upper + (sy - iy) * (horizontal(ry) - upper) + 0.5);
                }
            }
            if (!memory.copy_to_user(
                    dst.base + out.offset + y * out.bytes_per_row,
                    std::as_bytes(std::span { row })))
                return false;
        }
        return true;
    }
};

} // namespace ilemu
