// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage GLES textures, framebuffers and their backing surface
// lifetimes.

#pragma once

#include "graphics/gles_pixel_unpack.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <utility>
#include <vector>

namespace ilemu {

class AddressSpace;
class GlesRenderer;
class GlesRendererOwner;
class GlesTextureTarget;
class HostSurface;
class SurfaceStore;

class GlesResourceStore {
public:
    struct TextureLevel {
        TextureLevel() = default;
        TextureLevel(std::uint32_t image_width, std::uint32_t image_height,
            std::uint32_t format, std::vector<std::uint32_t> pixels,
            std::optional<std::uint32_t> surface, std::uint64_t image_revision,
            std::shared_ptr<HostSurface> native_surface = { },
            std::uint64_t generation = 0)
            : width { image_width }, height { image_height },
              internal_format { format }, surface_id { surface },
              revision { image_revision }, host_surface { std::move(native_surface) },
              host_generation { generation }
        {
            set_pixels(std::move(pixels));
        }

        [[nodiscard]] std::span<const std::uint32_t> pixels() const
        {
            if (immutable_)
                return *immutable_;
            if (argb_)
                return *argb_;
            return etc2_ ? decoded_pixels() : std::span<const std::uint32_t> {};
        }
        // Renderers own transient decoded storage. Never evict a span
        // borrowed by another immutable draw or a software reader.
        [[nodiscard]] std::span<const std::uint32_t> upload_pixels(
            std::vector<std::uint32_t>& scratch) const;
        [[nodiscard]] std::size_t pixel_count() const
        {
            if (immutable_)
                return immutable_->size();
            return etc2_ ? static_cast<std::size_t>(width) * height : argb_ ? argb_->size() : 0;
        }
        void set_etc2(std::vector<std::byte> bytes);
        [[nodiscard]] std::uint32_t base_format() const;
        void drop_pixel_cache()
        {
            immutable_.reset();
            argb_.reset();
            argb_generation = 0;
        }
        void set_pixels(std::vector<std::uint32_t> pixels)
        {
            immutable_.reset();
            etc2_.reset();
            texels.reset();
            argb_ = pixels.empty() ? nullptr
                : std::make_shared<std::vector<std::uint32_t>>(std::move(pixels));
        }
        void set_shared_pixels(std::shared_ptr<const std::vector<std::uint32_t>> pixels)
        {
            texels.reset();
            argb_.reset();
            etc2_.reset();
            immutable_ = std::move(pixels);
        }
        void assign_pixels(std::span<const std::uint32_t> pixels)
        {
            etc2_.reset();
            texels.reset();
            if (immutable_) {
                argb_ = std::make_shared<std::vector<std::uint32_t>>(pixels.begin(), pixels.end());
                immutable_.reset();
            } else if (argb_ && argb_.use_count() == 1)
                argb_->assign(pixels.begin(), pixels.end());
            else
                argb_ = std::make_shared<std::vector<std::uint32_t>>(
                    pixels.begin(), pixels.end());
        }
        [[nodiscard]] std::vector<std::uint32_t>& writable_pixels()
        {
            texels.reset();
            if (immutable_) {
                argb_ = std::make_shared<std::vector<std::uint32_t>>(*immutable_);
                immutable_.reset();
            }
            if (etc2_) {
                const auto decoded = decoded_pixels();
                argb_ = std::make_shared<std::vector<std::uint32_t>>(decoded.begin(), decoded.end());
                etc2_.reset();
            }
            if (!argb_)
                argb_ = std::make_shared<std::vector<std::uint32_t>>();
            else if (argb_.use_count() != 1)
                argb_ = std::make_shared<std::vector<std::uint32_t>>(*argb_);
            return *argb_;
        }

        std::uint32_t width { };
        std::uint32_t height { };
        // Each layer has its own M4 framebuffer key. Depth describes the mip.
        std::uint32_t depth { 1 };
        std::uint32_t internal_format { };
        // Preserve typed texels for native sampling alongside the ARGB cache.
        std::shared_ptr<const std::vector<std::byte>> texels;
        std::uint32_t pixel_type { };
        [[nodiscard]] std::uint32_t compressed_size() const;
        std::optional<std::uint32_t> surface_id;
        std::uint64_t revision { };
        std::shared_ptr<HostSurface> host_surface;
        std::uint64_t host_generation { };
        bool render_target_inverted_vertical { };
        // Generation represented by argb, independently of the native image.
        std::uint64_t argb_generation { };
        // A copied/forked texture retains its exact native incarnation until
        // its last logical or pending host user releases it.
        std::shared_ptr<GlesTextureTarget> native_lifetime { };

    private:
        // Queued draws retain immutable pixels. Only a later guest mutation
        // separates shared storage; snapshots never copy the image payload.
        std::shared_ptr<std::vector<std::uint32_t>> argb_;
        std::shared_ptr<const std::vector<std::uint32_t>> immutable_;
        struct Etc2;
        std::shared_ptr<Etc2> etc2_;
        [[nodiscard]] std::span<const std::uint32_t> decoded_pixels() const;
    };
    struct Sampler {
        bool operator==(const Sampler&) const = default;
        std::uint32_t min_filter { gles_abi::nearest_mipmap_linear };
        std::uint32_t mag_filter { gles_abi::linear };
        std::uint32_t wrap_s { gles_abi::repeat }, wrap_t { gles_abi::repeat },
            wrap_r { gles_abi::repeat };
        float min_lod { -1000 }, max_lod { 1000 }, max_anisotropy { 1 };
        std::uint32_t compare_mode { }, compare_func { 0x0203 };
        [[nodiscard]] std::uint32_t set(
            std::uint32_t parameter, std::uint32_t word);
        [[nodiscard]] std::optional<double> get(std::uint32_t parameter) const;
    };
    struct TextureParameters : Sampler {
        bool operator==(const TextureParameters&) const = default;
        // Rectangle defaults differ from 2D for exactly these three fields.
        // Explicitly setting a 2D default must still override a rectangle default.
        bool min_filter_set { }, wrap_s_set { }, wrap_t_set { };
        bool generate_mipmap { };
        bool immutable_format { };
        std::uint32_t immutable_levels { }, base_level { }, max_level { 1000 };
        std::array<std::uint32_t, 4> swizzle { 0x1903, 0x1904, 0x1905, 0x1906 };
    };
    struct Texture : TextureParameters {
        std::uint32_t name { };
        std::map<std::uint32_t, TextureLevel> levels;
        std::array<std::int32_t, 4> crop_rect { };
        std::uint32_t target { };
    };
    struct Buffer {
        std::uint32_t name { };
        std::uint32_t usage { };
        std::vector<std::byte> bytes;
        std::uint32_t mapped_address { };
        std::uint32_t mapped_offset { }, mapped_length { }, mapped_access { };
        std::uint64_t mapping_lease { };
    };

    [[nodiscard]] static std::array<std::uint32_t, 6> component_bits(
        std::uint32_t format, std::uint32_t type = 0);
    [[nodiscard]] std::uint32_t write_texture_pixels(std::uint32_t name,
        std::uint32_t level, std::uint32_t x, std::uint32_t y,
        std::uint32_t width, std::uint32_t height,
        std::vector<std::uint32_t> pixels,
        std::optional<std::uint32_t> redefine = std::nullopt);
    [[nodiscard]] std::uint32_t update_compressed_texture_2d(
        AddressSpace& memory, std::uint32_t name, std::uint32_t level,
        std::uint32_t x, std::uint32_t y, std::uint32_t width,
        std::uint32_t height, std::uint32_t format, std::uint32_t image_size,
        std::uint32_t pixels, const Buffer* unpack_buffer = nullptr);
    void reset();
    void inherit_state(const GlesResourceStore& parent, AddressSpace& memory);

    [[nodiscard]] std::uint32_t generate_sampler();
    [[nodiscard]] Sampler* sampler(std::uint32_t name);
    void erase_sampler(std::uint32_t name) { samplers_.erase(name); }

    struct VolumeUpload {
        std::uint32_t level, x, y, z, width, height, depth, internal_format,
            format, type, pixels, image_size, image_height, skip_images;
        bool subimage, compressed;
    };
    [[nodiscard]] std::uint32_t upload_texture_3d(AddressSpace& memory,
        std::uint32_t name, const VolumeUpload& upload,
        const GlesPixelUnpack& unpack, const Buffer* buffer);
    [[nodiscard]] std::uint32_t texture_storage(std::uint32_t name,
        std::uint32_t levels, std::uint32_t format, std::uint32_t width,
        std::uint32_t height, std::uint32_t depth);
    [[nodiscard]] std::uint32_t copy_texture_levels(std::uint32_t destination,
        std::uint32_t source, std::uint32_t base, std::uint32_t count);

    [[nodiscard]] std::uint32_t generate_texture();
    [[nodiscard]] std::uint32_t generate_buffer();
    void ensure_texture(std::uint32_t name);
    void ensure_buffer(std::uint32_t name);
    void erase_texture(std::uint32_t name);
    void erase_buffer(AddressSpace& memory, std::uint32_t name);
    [[nodiscard]] bool has_texture(std::uint32_t name) const;
    [[nodiscard]] bool has_buffer(std::uint32_t name) const;
    enum class TextureSnapshot { CpuPixels, NativeImages };
    [[nodiscard]] std::size_t texture_snapshot_bytes(
        std::span<const std::uint32_t> names, std::size_t limit,
        TextureSnapshot content = TextureSnapshot::CpuPixels) const;
    // NativeImages requires the caller to retain each physical owner and
    // order surface reads. GPU-only images do not copy stale CPU caches.
    [[nodiscard]] GlesResourceStore snapshot_textures(
        std::span<const std::uint32_t> names,
        TextureSnapshot content = TextureSnapshot::CpuPixels) const;

    [[nodiscard]] std::uint32_t upload_texture_2d(AddressSpace& memory,
        std::uint32_t name, std::uint32_t level, std::uint32_t internal_format,
        std::uint32_t width, std::uint32_t height, std::uint32_t format,
        std::uint32_t type, std::uint32_t pixels, const GlesPixelUnpack& unpack,
        GlesClientBitmapProfile client_bitmap_profile,
        const Buffer* unpack_buffer = nullptr);
    [[nodiscard]] std::uint32_t define_texture_2d(std::uint32_t name,
        std::uint32_t level, std::uint32_t internal_format, std::uint32_t width,
        std::uint32_t height, std::vector<std::uint32_t> pixels);
    [[nodiscard]] std::uint32_t define_texture_2d(std::uint32_t name,
        std::uint32_t level, std::uint32_t internal_format, std::uint32_t width,
        std::uint32_t height, std::shared_ptr<const std::vector<std::uint32_t>> pixels);
    [[nodiscard]] std::uint32_t allocate_texture_2d(std::uint32_t name,
        std::uint32_t level, std::uint32_t internal_format, std::uint32_t width,
        std::uint32_t height);
    [[nodiscard]] std::uint32_t upload_compressed_texture_2d(
        AddressSpace& memory, std::uint32_t name, std::uint32_t level,
        std::uint32_t internal_format, std::uint32_t width,
        std::uint32_t height, std::uint32_t image_size, std::uint32_t pixels, const Buffer* unpack_buffer = nullptr);
    [[nodiscard]] std::uint32_t update_texture_2d(AddressSpace& memory,
        std::uint32_t name, std::uint32_t level, std::uint32_t x,
        std::uint32_t y, std::uint32_t width, std::uint32_t height,
        std::uint32_t format, std::uint32_t type, std::uint32_t pixels,
        const GlesPixelUnpack& unpack,
        GlesClientBitmapProfile client_bitmap_profile,
        const Buffer* unpack_buffer = nullptr);
    [[nodiscard]] std::uint32_t set_texture_parameter(
        std::uint32_t name, std::uint32_t parameter, std::uint32_t value);
    [[nodiscard]] std::uint32_t import_surface_texture(AddressSpace& memory,
        std::uint32_t name, const SurfaceStore& surfaces,
        std::uint32_t surface_id, bool render_target_inverted_vertical,
        std::uint32_t image_format = gles_abi::bgra_apple);
    [[nodiscard]] std::uint32_t refresh_surface_texture(
        AddressSpace& memory, std::uint32_t name, const SurfaceStore& surfaces);
    [[nodiscard]] bool needs_texture_render_target(std::uint32_t name,
        std::uint32_t level, bool writable) const;
    [[nodiscard]] std::shared_ptr<HostSurface> ensure_texture_render_target(
        std::uint32_t name, std::uint32_t level,
        std::shared_ptr<GlesRenderer> renderer,
        std::shared_ptr<GlesRendererOwner> lifetime, std::uint64_t owner,
        std::uint64_t target_namespace, bool writable);
    [[nodiscard]] bool commit_texture_render_target(std::uint32_t name,
        std::uint32_t level, std::span<const std::uint32_t> pixels);
    void update_texture_render_target_generation(
        std::uint32_t name, std::uint32_t level);
    // The ABI adapter copies bytes synchronously. An empty upload source
    // allocates zeroed storage, as glBufferData does for a null pointer.
    using ReadBuffer = std::function<bool(std::span<std::byte>)>;
    [[nodiscard]] std::uint32_t upload_buffer(std::uint32_t name,
        std::uint64_t size, std::uint32_t usage, const ReadBuffer& read);
    [[nodiscard]] std::uint32_t update_buffer(std::uint32_t name,
        std::uint64_t offset, std::uint64_t size, const ReadBuffer& read);
    [[nodiscard]] std::uint32_t upload_buffer(AddressSpace& memory,
        std::uint32_t name, std::uint32_t size, std::uint32_t data,
        std::uint32_t usage);
    [[nodiscard]] std::uint32_t update_buffer(AddressSpace& memory,
        std::uint32_t name, std::uint32_t offset, std::uint32_t size,
        std::uint32_t data);
    [[nodiscard]] bool map_buffer(AddressSpace& memory, std::uint32_t name,
        std::uint32_t address, std::uint32_t mapping_size,
        std::uint32_t offset, std::uint32_t length, std::uint32_t access);
    [[nodiscard]] bool unmap_buffer(AddressSpace& memory, std::uint32_t name);

    [[nodiscard]] Texture* texture(std::uint32_t name);
    [[nodiscard]] const Texture* texture(std::uint32_t name) const;
    [[nodiscard]] Buffer* buffer(std::uint32_t name);
    [[nodiscard]] const Buffer* buffer(std::uint32_t name) const;

private:
    friend class GlesPreparedTextures;
    friend class GlesFrameDraw;
    struct TextureCache {
        std::uint64_t generation {};
        std::size_t count {}, bytes {};
        std::array<std::uint32_t, 8> names {};
        std::shared_ptr<const GlesResourceStore> snapshot;
    };
    mutable TextureCache texture_cache_;
    std::uint64_t texture_generation_ {};
    void invalidate_textures()
    {
        ++texture_generation_;
        texture_cache_.snapshot.reset();
    }
    [[nodiscard]] std::uint64_t allocate_texture_revision();

    std::map<std::uint32_t, Sampler> samplers_;
    std::uint32_t next_sampler_ { 1 };
    std::map<std::uint32_t, std::shared_ptr<Texture>> textures_;
    // Four binding banks, deduplicated by object name. Only a readback
    // completing into a frozen image needs a private mutable copy.
    std::array<std::shared_ptr<const Texture>, 4 * gles_abi::programmable_texture_unit_count> frozen_ {};
    std::size_t frozen_count_ {};
    // Mapping tokens are local to the owning task's VM.
    AddressSpace* mapping_memory_ { };
    std::map<std::uint32_t, Buffer> buffers_;
    std::set<std::uint32_t> generated_buffers_;
    std::uint32_t next_texture_ { 1 };
    std::uint32_t next_buffer_ { 1 };
    std::uint64_t next_texture_revision_ { 1 };
};

[[nodiscard]] std::uint32_t generate_texture_mipmaps(GlesResourceStore&, std::uint32_t name,
    bool cube, std::optional<std::uint32_t> uploaded_level = std::nullopt);

} // namespace ilemu
