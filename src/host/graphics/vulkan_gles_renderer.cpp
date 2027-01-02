// SPDX-License-Identifier: GPL-3.0-or-later
//
// Render guest GLES state and shared surfaces through Vulkan.

#include "vulkan_program_transfer.hpp"
#include "../../kernel/graphics/mobile_framebuffer_composition.hpp"
#include "graphics/frame_work_counters.hpp"
#include "vulkan_gles_renderer.hpp"
#include "vulkan_device_context.hpp"
#include "vulkan_fetch_batch.hpp"
#include "panel_presenter.hpp"
#include "graphics/gles_program_renderer.hpp"
#include "vulkan_memory_allocator.hpp"
#include "vulkan_image_allocation.hpp"
#include "vulkan_present_timing.hpp"
#include "vulkan_submission_fence.hpp"
#if defined(__ANDROID__)
#include "vulkan_android_program_target.hpp"
#include "program_target_fence.hpp"
#include "graphics/program_target_cache.hpp"
#include <unistd.h>
#elif defined(__linux__)
#include "vulkan_fd_program_target.hpp"
#include "graphics/program_target_cache.hpp"
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <typeinfo>
#include <utility>
#include <vector>

#include "graphics/display.hpp"
#include "graphics/gles_abi.hpp"
#include "graphics/gles_primitive_assembler.hpp"
#include "graphics/gles_resources.hpp"
#include "graphics/gles_renderer_owner.hpp"
#include "graphics/gles_sampler_state.hpp"
#include "graphics/gles_texture_mip_chain.hpp"

namespace ilemu {
namespace {

    constexpr VkFormat color_format = VK_FORMAT_B8G8R8A8_UNORM;
    constexpr std::uint64_t fence_timeout_nanoseconds = 5'000'000'000ULL;
    // Keep a full multi-pass compositor frame in one slot. Ordered quads
    // still need a unique, nonzero eight-bit stencil reference per draw.
    constexpr std::size_t maximum_batch_draws = 192;
    constexpr unsigned small_batch_recycle_threshold = 32;
    constexpr auto sets_per_slot = maximum_batch_draws + 1; // immutable white set
    constexpr std::size_t guest_slot_count = 6;
    constexpr std::size_t present_slot_count = 2;
    constexpr std::size_t command_ring_size = guest_slot_count + present_slot_count;
    constexpr VkDeviceSize minimum_vertex_arena_bytes = 512U << 10U;
    constexpr VkDeviceSize minimum_staging_arena_bytes = 2U << 20U;
    constexpr VkDeviceSize staging_alignment = 256U;
    constexpr std::uintmax_t maximum_pipeline_cache_bytes = 64U * 1024U * 1024U;
    constexpr VkDeviceSize mebibyte = 1024U * 1024U;
#if defined(__ANDROID__)
    constexpr VkDeviceSize default_texture_cache_budget = 64U * mebibyte;
    constexpr VkDeviceSize maximum_texture_cache_budget = 64U * mebibyte;
    constexpr VkDeviceSize color_image_block_bytes = 16U * mebibyte;
    constexpr VkDeviceSize render_target_pool_budget = 24U * mebibyte;
#else
    constexpr VkDeviceSize default_texture_cache_budget = 128U * mebibyte;
    constexpr VkDeviceSize maximum_texture_cache_budget = 256U * mebibyte;
    constexpr VkDeviceSize color_image_block_bytes = 32U * mebibyte;
    constexpr VkDeviceSize render_target_pool_budget = 32U * mebibyte;
#endif
    constexpr std::size_t minimum_color_blocks = 1;
    constexpr std::size_t maximum_texture_cache_entries = 4096;
    constexpr std::size_t maximum_render_target_pool_entries = 64;
    constexpr HostSurfaceKey quad_white_surface_key {
        std::numeric_limits<std::uint64_t>::max(),
        std::numeric_limits<std::uint64_t>::max()
    };
    constexpr float host_quad_edge_tolerance = 0.01F;

    VkClearValue argb_clear_value(std::uint32_t argb)
    {
        const auto component = [argb](unsigned shift) {
            return static_cast<float>((argb >> shift) & 255U) / 255.0F;
        };
        VkClearValue value {};
        value.color = { { component(16), component(8), component(0), component(24) } };
        return value;
    }

    bool can_discard_contents(const HostSurface& destination)
    {
        const auto reader = destination.reader();
        if (reader && !reader->ready())
            return false;
        const auto through = gles_executing_work_sequence();
        if (destination.descriptor().kind != PerfSurfaceKind::Scanout || !through)
            return destination.work_succeeded(through);
        // begin_write checked the prior scanout writer. The current
        // composition owns the pending ticket for this overwrite.
        const auto writer = destination.writer();
        return !writer || writer->sequence() > through || writer->succeeded() ||
            (writer->sequence() == through && !writer->ready());
    }

    VkImageAspectFlags stencil_aspect(VkFormat format)
    {
        return format == VK_FORMAT_S8_UINT
                   ? VK_IMAGE_ASPECT_STENCIL_BIT
                   : VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    }

    constexpr VkImageUsageFlags depth24_required_usage =
        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;

    HostPoint expand_quad_triangle_vertex(std::span<const HostPoint> values,
        const std::array<std::size_t, 3>& triangle, std::size_t vertex)
    {
        HostPoint sum { };
        for (const auto index : triangle) {
            sum.x += values[index].x;
            sum.y += values[index].y;
        }
        const auto& value = values[triangle[vertex]];
        constexpr auto scale = 1.0F + 3.0F * host_quad_edge_tolerance;
        return { scale * value.x - host_quad_edge_tolerance * sum.x,
            scale * value.y - host_quad_edge_tolerance * sum.y };
    }

    bool valid_host_quad(std::span<const HostPoint> positions)
    {
        if (positions.size() != 4)
            return false;
        const auto diagonal_x = positions[2].x - positions[0].x;
        const auto diagonal_y = positions[2].y - positions[0].y;
        const auto side = [&](std::size_t vertex) {
            const auto point_x = positions[vertex].x - positions[0].x;
            const auto point_y = positions[vertex].y - positions[0].y;
            return diagonal_x * point_y - diagonal_y * point_x;
        };
        const auto first = side(1);
        const auto second = side(3);
        return (first > host_quad_edge_tolerance &&
                   second < -host_quad_edge_tolerance) ||
               (first < -host_quad_edge_tolerance &&
                   second > host_quad_edge_tolerance);
    }

    void add_damage(
        std::optional<HostRectangle>& damage, HostRectangle rectangle)
    {
        if (!damage) {
            damage = rectangle;
            return;
        }
        const auto x = std::min(damage->x, rectangle.x);
        const auto y = std::min(damage->y, rectangle.y);
        const auto right =
            std::max(static_cast<std::int64_t>(damage->x) + damage->width,
                static_cast<std::int64_t>(rectangle.x) + rectangle.width);
        const auto bottom =
            std::max(static_cast<std::int64_t>(damage->y) + damage->height,
                static_cast<std::int64_t>(rectangle.y) + rectangle.height);
        damage = HostRectangle { x, y, static_cast<std::uint32_t>(right - x),
            static_cast<std::uint32_t>(bottom - y) };
    }

    void require_success(VkResult result, std::string_view operation)
    {
        if (result == VK_SUCCESS)
            return;
        throw std::runtime_error {
            std::string { operation } + " failed with VkResult " +
            std::to_string(static_cast<std::int32_t>(result))
        };
    }

    template <typename Structure>
    Structure make_vulkan_structure(VkStructureType type)
    {
        Structure value { };
        value.sType = type;
        return value;
    }

    std::vector<std::byte> read_pipeline_cache(
        const std::filesystem::path& path)
    {
        if (path.empty())
            return { };
        std::error_code error;
        const auto size = std::filesystem::file_size(path, error);
        if (error || size == 0 || size > maximum_pipeline_cache_bytes)
            return { };
        std::ifstream input { path, std::ios::binary };
        if (!input)
            return { };
        std::vector<std::byte> data(static_cast<std::size_t>(size));
        input.read(reinterpret_cast<char*>(data.data()),
            static_cast<std::streamsize>(data.size()));
        return input ? std::move(data) : std::vector<std::byte> { };
    }

    bool write_pipeline_cache(
        const std::filesystem::path& path, std::span<const std::byte> data)
    {
        if (path.empty() || data.empty())
            return false;
        std::error_code error;
        if (!path.parent_path().empty())
            std::filesystem::create_directories(path.parent_path(), error);
        if (error)
            return false;
        auto temporary = path;
        static std::atomic<std::uint64_t> serial { };
        temporary += ".tmp." + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()) +
            "." + std::to_string(serial.fetch_add(1));
        {
            std::ofstream output { temporary,
                std::ios::binary | std::ios::trunc };
            if (!output)
                return false;
            output.write(reinterpret_cast<const char*>(data.data()),
                static_cast<std::streamsize>(data.size()));
            output.close();
            if (!output) {
                std::filesystem::remove(temporary, error);
                return false;
            }
        }
        // Never unlink a good checkpoint if the atomic replacement fails.
        std::filesystem::rename(temporary, path, error);
        if (error) {
            std::filesystem::remove(temporary, error);
            return false;
        }
        return true;
    }

#if 0
std::vector<std::uint32_t> compile_shader(std::string_view source,
                                          shaderc_shader_kind kind,
                                          std::string_view name) {
    shaderc::Compiler compiler;
    shaderc::CompileOptions options;
    options.SetTargetEnvironment(shaderc_target_env_vulkan,
                                 shaderc_env_version_vulkan_1_0);
    options.SetOptimizationLevel(shaderc_optimization_level_performance);
    const auto result = compiler.CompileGlslToSpv(
        source.data(), source.size(), kind, std::string{name}.c_str(), options);
    if (result.GetCompilationStatus() != shaderc_compilation_status_success) {
        throw std::runtime_error{std::string{name} + ": " +
                                 result.GetErrorMessage()};
    }
    return {result.cbegin(), result.cend()};
}
#endif

    constexpr std::uint32_t vertex_shader_code[] =
#include "gles.vert.inc"
        ;
    constexpr std::uint32_t fragment_shader_code[] =
#include "gles.frag.inc"
        ;

    constexpr std::uint32_t fetch_shader_code[] =
#include "gles_fetch.frag.inc"
        ;
    constexpr std::uint32_t copy_shader_code[] =
#include "host_copy.frag.inc"
        ;

    struct GpuVertex {
        std::array<float, 4> position { };
        std::array<float, 4> color { };
        std::array<float, 2> texture0 { };
        std::array<float, 2> texture1 { };
        std::array<float, 2> texture2 { };
        std::array<float, 2> texture3 { };
        std::array<float, 2> projected_texture0 { };
        std::array<float, 2> projected_texture1 { };
        std::array<float, 2> projected_texture2 { };
        std::array<float, 2> projected_texture3 { };
    };

    VkRect2D framebuffer_fetch_region(std::span<const GpuVertex> vertices,
        const VkViewport& viewport, VkRect2D scissor, VkExtent2D target)
    {
        const VkRect2D full { { 0, 0 }, target };
        if (vertices.empty() || viewport.width <= 0.0F ||
            viewport.height <= 0.0F)
            return full;

        float left = std::numeric_limits<float>::infinity();
        float top = left;
        float right = -left;
        float bottom = right;
        for (const auto& vertex : vertices) {
            const auto w = vertex.position[3];
            if (!(w > 0.0F) || !std::isfinite(w))
                return full;
            const auto x = viewport.x + viewport.width *
                (1.0F + vertex.position[0] / w) * 0.5F;
            const auto y = viewport.y + viewport.height *
                (1.0F - vertex.position[1] / w) * 0.5F;
            if (!std::isfinite(x) || !std::isfinite(y))
                return full;
            left = std::min(left, x);
            top = std::min(top, y);
            right = std::max(right, x);
            bottom = std::max(bottom, y);
        }

        // Include edge pixels and clip to the same scissor used by the draw.
        const auto scissor_right = static_cast<float>(
            static_cast<std::int64_t>(scissor.offset.x) + scissor.extent.width);
        const auto scissor_bottom = static_cast<float>(
            static_cast<std::int64_t>(scissor.offset.y) + scissor.extent.height);
        const auto x0 = std::clamp(std::floor(left - 2.0F),
            static_cast<float>(scissor.offset.x), scissor_right);
        const auto y0 = std::clamp(std::floor(top - 2.0F),
            static_cast<float>(scissor.offset.y), scissor_bottom);
        const auto x1 = std::clamp(std::ceil(right + 2.0F),
            static_cast<float>(scissor.offset.x), scissor_right);
        const auto y1 = std::clamp(std::ceil(bottom + 2.0F),
            static_cast<float>(scissor.offset.y), scissor_bottom);
        if (x1 <= x0 || y1 <= y0)
            return full;
        return { { static_cast<std::int32_t>(x0),
                     static_cast<std::int32_t>(y0) },
            { static_cast<std::uint32_t>(x1 - x0),
                static_cast<std::uint32_t>(y1 - y0) } };
    }

    struct alignas(16) GpuTextureEnvironment {
        std::array<std::int32_t, 4> mode_combine_enabled { };
        std::array<float, 4> color { };
        std::array<std::int32_t, 4> rgb_sources { };
        std::array<std::int32_t, 4> alpha_sources_base_format { };
        std::array<std::int32_t, 4> rgb_operands { };
        std::array<std::int32_t, 4> alpha_operands { };
        std::array<float, 4> scales_rectangle { };
        std::array<float, 4> clamp_rectangle { };
    };

    struct alignas(16) GpuFixedFunctionState {
        std::array<GpuTextureEnvironment, gles_abi::texture_unit_count>
            units { };
        std::array<std::int32_t, 4> target_flags { };
        std::array<std::int32_t, 4> filter_flags { };
        std::array<std::array<float, 4>, GlesFilterProfile::maximum_taps>
            filter_taps { };
        std::array<std::array<float, 4>, 4> filter_color_columns { };
        std::int32_t alpha_function { };
        std::int32_t alpha_reference { };
    };

    static_assert(gles_abi::texture_unit_count == 4);
    static_assert(sizeof(GpuVertex) == 96);
    static_assert(sizeof(GpuTextureEnvironment) == 128);
    static_assert(sizeof(GpuFixedFunctionState) ==
                  128 * gles_abi::texture_unit_count + 32 +
                      16 * GlesFilterProfile::maximum_taps + 64 + 16);

    // Specialization zero selects the full fixed-function shader. Otherwise
    // bound its texture loop by the last enabled unit, keeping untextured
    // draws on the same pipeline as single-texture draws.
    std::uint32_t simple_texture_units(const GlesRasterState& state)
    {
        if (state.filter.operation != GlesFilterProfile::Operation::None ||
            state.fragment_operation != GlesFragmentOperation::TextureEnvironment ||
            state.alpha_test.function != gles_abi::always)
            return 0;
        std::uint32_t count = 1;
        for (std::uint32_t i = 0; i < state.texture_units.size(); ++i) {
            const auto& unit = state.texture_units[i];
            if (!unit.enabled)
                continue;
            if (unit.framebuffer_fetch ||
                (unit.environment.mode != gles_abi::modulate &&
                    unit.environment.mode != gles_abi::replace))
                return 0;
            count = i + 1;
        }
        return count;
    }

    struct StencilFace {
        std::uint32_t function { }, fail { }, zfail { }, zpass { };
        auto operator<=>(const StencilFace&) const = default;
    };

    VkStencilOp stencil_op(std::uint32_t op)
    {
        switch (op) {
        case gles_abi::zero:
            return VK_STENCIL_OP_ZERO;
        case 0x1e01U:
            return VK_STENCIL_OP_REPLACE;
        case 0x1e02U:
            return VK_STENCIL_OP_INCREMENT_AND_CLAMP;
        case 0x1e03U:
            return VK_STENCIL_OP_DECREMENT_AND_CLAMP;
        case 0x150aU:
            return VK_STENCIL_OP_INVERT;
        case 0x8507U:
            return VK_STENCIL_OP_INCREMENT_AND_WRAP;
        case 0x8508U:
            return VK_STENCIL_OP_DECREMENT_AND_WRAP;
        default:
            return VK_STENCIL_OP_KEEP;
        }
    }

    struct PipelineKey {
        bool blend_enabled { };
        std::uint32_t blend_source { };
        std::uint32_t blend_destination { };
        std::uint8_t color_mask { };
        std::optional<std::array<std::uint32_t, 2>> blend_alpha { };
        bool depth_bias { };
        bool ordered_quad { };
        std::uint32_t depth_function { };
        bool depth_write { };
        bool straight_source_over { };
        VkBlendOp color_blend_op { VK_BLEND_OP_ADD };
        VkBlendOp alpha_blend_op { VK_BLEND_OP_ADD };
        bool host_copy { };
        bool input_attachment { };
        std::uint32_t simple_units { };
        VkFormat panel_format { VK_FORMAT_UNDEFINED };

        bool guest_stencil { }, clockwise { };
        StencilFace front { }, back { };

        auto operator<=>(const PipelineKey&) const = default;
    };

    constexpr std::uint32_t constant_alpha_blend_factor = 0x8003U;
    constexpr std::uint32_t one_minus_constant_alpha_blend_factor = 0x8004U;

    PipelineKey host_texture_pipeline_key(HostCompositeMode mode, bool ordered_quad)
    {
        const auto crossfade =
            mode == HostCompositeMode::ConstantAlphaCrossfade;
        auto pipeline_key = PipelineKey { mode != HostCompositeMode::Copy,
            mode == HostCompositeMode::Copy ? gles_abi::one
            : crossfade                     ? constant_alpha_blend_factor
            : mode == HostCompositeMode::PremultipliedSourceOver
                ? gles_abi::one
                : gles_abi::source_alpha,
            mode == HostCompositeMode::Copy ? gles_abi::zero
            : crossfade ? one_minus_constant_alpha_blend_factor
                        : gles_abi::one_minus_source_alpha,
            0x0fU };
        pipeline_key.straight_source_over =
            mode == HostCompositeMode::SourceOver;
        pipeline_key.host_copy = true;
        pipeline_key.ordered_quad = ordered_quad;
        return pipeline_key;
    }

    VkBlendOp blend_op(std::uint32_t equation)
    {
        switch (equation) {
        case gles_abi::func_subtract:
            return VK_BLEND_OP_SUBTRACT;
        case gles_abi::func_reverse_subtract:
            return VK_BLEND_OP_REVERSE_SUBTRACT;
        default:
            return VK_BLEND_OP_ADD;
        }
    }

    VkBlendFactor alpha_blend_factor(VkBlendFactor factor)
    {
        switch (factor) {
        case VK_BLEND_FACTOR_SRC_COLOR:
            return VK_BLEND_FACTOR_SRC_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case VK_BLEND_FACTOR_DST_COLOR:
            return VK_BLEND_FACTOR_DST_ALPHA;
        case VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case VK_BLEND_FACTOR_SRC_ALPHA_SATURATE:
            return VK_BLEND_FACTOR_ONE;
        default:
            return factor;
        }
    }

#if defined(__ANDROID__)
    // The pool and EGL leases share the outer control block. Vulkan slots
    // pin the inner storage through their submission fences. An exclusive
    // lease can return to EGL before slot retirement only with a fresh GPU
    // wait covering the release. Generic recycling requires both to retire.
    struct AndroidAllocation {
        AndroidAllocation(VkPhysicalDevice physical, VkDevice device,
            std::uint32_t width, std::uint32_t height)
            : image { std::make_shared<VulkanProgramTargetAllocation>(physical, device, width, height) } {}

        std::shared_ptr<VulkanProgramTargetAllocation> image;
        std::weak_ptr<HostSurface> published;
        std::optional<std::uint32_t> final_clear;
        std::uint64_t incarnation {}, revision {}, cpu {}, gpu {}, release_serial {};
        bool inverted {};
    };
    // Each acquisition owns one ready fd. Only writable acquisitions have
    // a publication callback, and a sample has no path to become a writer.
    class AndroidImage final : public AndroidProgramTarget, public GlesProgramImageState {
    public:
        using Publish = std::function<bool(const std::shared_ptr<HostSurface>&,
            const std::shared_ptr<AndroidAllocation>&, int, int)>;
        AndroidImage(std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
            std::shared_ptr<AndroidAllocation> allocation, ProgramTargetFence& ready, bool flip, Publish publish)
            : AndroidProgramTarget { std::move(owner), std::move(surface) }
            , allocation_ { std::move(allocation) }, ready_ { ready.take() }, publish_ { std::move(publish) }
        {
            flip_rows = flip;
        }

        AHardwareBuffer* buffer() const override { return allocation_->image->buffer(); }
        std::optional<std::uint32_t> initial_color() const override { return allocation_->image->initial_color; }
        int take_ready_fd() override { return ready_.take(); }
        std::shared_ptr<void> retained_import() const override { return allocation_->image->retained_import(); }
        void retain_import(std::shared_ptr<void> image) override
        {
            allocation_->image->retain_import(std::move(image));
        }
        void sampled_until(std::shared_ptr<ProgramTargetFence> fence) override
        {
            // Never turn a failed retirement into a reusable allocation.
            static const auto unretired = std::make_shared<ProgramTargetFence>(-1);
            allocation_->image->sampled_fence = fence ? std::move(fence) : unretired;
        }
        bool publish(int fd) override
        {
            ProgramTargetFence owned { fd };
            if (!publish_)
                return false;
            allocation_->final_clear = solid_color;
            auto publish = std::exchange(publish_, {});
            return publish(surface_, allocation_, owned.take(), -1);
        }
        bool publish_covered(int borrowed_fd) override
        {
            if (!publish_ || borrowed_fd < 0)
                return false;
            allocation_->final_clear = solid_color;
            auto publish = std::exchange(publish_, {});
            return publish(surface_, allocation_, -1, borrowed_fd);
        }

    private:
        std::shared_ptr<AndroidAllocation> allocation_;
        ProgramTargetFence ready_;
        Publish publish_;
    };

    struct AndroidScratch final : GlesProgramScratch {
        // The device must outlive the allocation even on renderer teardown.
        std::shared_ptr<GlesRenderer> owner;
        std::shared_ptr<AndroidAllocation> allocation;
        std::shared_ptr<void> reusable_storage(const GlesRenderer& renderer) noexcept override
        {
            if (owner.get() != &renderer || allocation.use_count() != 1 ||
                allocation->image.use_count() != 1)
                return {};
            return allocation;
        }
    };

    std::optional<std::uint32_t> uniform_argb(std::span<const std::uint32_t> pixels)
    {
        if (pixels.empty() || pixels.front() != pixels.back() ||
            pixels.front() != pixels[pixels.size() / 2])
            return {};
        const auto color = pixels.front();
        if (std::ranges::all_of(pixels, [color](auto pixel) { return pixel == color; }))
            return color;
        return {};
    }

    void clear_transfer_image(VkCommandBuffer command, VkImage image, std::uint32_t argb)
    {
        const auto value = argb_clear_value(argb);
        const VkImageSubresourceRange range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &value.color, 1, &range);
    }
#endif

    class VulkanGlesRenderer final : public GlesRenderer, public PanelPresenter,
                                     public VulkanSurfaceAccess, public FramebufferTransfer
#if defined(__ANDROID__)
        , public GlesProgramBatchPublisher, public GlesProgramDestinationCapture
#elif defined(__linux__)
        , public VulkanFdProgramOwner
#endif
    {
    public:
        VulkanGlesRenderer(std::filesystem::path pipeline_cache,
            const VulkanPresenterConfiguration* presenter,
            GlesDeviceSelection selection);
        ~VulkanGlesRenderer() override;
        std::shared_ptr<HostMetalDevice> metal_device() override
        {
            std::lock_guard lock { context_->surface_mutex };
            if (auto cached = metal_.lock())
                return cached;
            context_->surfaces = this;
            auto backend = make_vulkan_metal_backend(
                context_, weak_from_this().lock());
            metal_ = backend;
            return backend;
        }
        void with_images(VulkanSurfaceBatch&, const std::function<void()>&) override;
        void present_image(const std::shared_ptr<HostSurface>& surface) override
        {
            if (native_presentation_available() &&
                present(surface) == PresentResult::Failed)
                throw std::runtime_error("Metal surface presentation failed");
        }
        bool copy_framebuffer_to_texture(HostSurface& source,
            HostSurface& destination, const ColorBlit& blit) override
        {
            return encode_copy(source, destination, blit.source, blit.destination,
                HostCompositeMode::Copy, 255, blit.filter,
                blit.flip_y ? HostRotation::FlipVertical : HostRotation::Identity,
                blit.clip, &blit) && flush(destination.key());
        }
#if defined(__ANDROID__)
        GlesProgramTarget::Api program_target_api() const override
        {
            return native_program_target_
                       ? GlesProgramTarget::Api::AndroidHardwareBuffer
                       : GlesProgramTarget::Api::None;
        }
        std::shared_ptr<GlesProgramTarget> capture_program_target(
            std::shared_ptr<HostSurface> surface,
            bool inverted_vertical, ProgramTargetLoad load) override;
        void capture_program_samples(std::span<ProgramCapture> batch) override;
        std::shared_ptr<GlesProgramTarget> capture_destination(
            const std::shared_ptr<HostSurface>& surface, bool inverted,
            ProgramTargetLoad load, DisplayFrame& baseline,
            std::shared_ptr<GlesProgramScratch>* scratch) override;
        void capture_android_targets(std::span<ProgramCapture> batch,
            bool inverted_vertical, ProgramTargetLoad load, DisplayFrame* baseline = nullptr,
            std::shared_ptr<GlesProgramScratch>* scratch = nullptr);
        void publish_targets(GlesProgramRenderer& producer,
            std::span<ProgramPublication*> batch, bool defer_import) override;
#elif defined(__linux__)
        GlesProgramTarget::Api program_target_api() const override
        {
            return native_program_target_
                       ? GlesProgramTarget::Api::ExternalMemoryFd
                       : GlesProgramTarget::Api::None;
        }
        GlesProgramTarget::Identity program_target_identity() const override
        {
            return { program_target_api(), program_device_ };
        }
        std::shared_ptr<GlesProgramTarget> capture_program_target(
            std::shared_ptr<HostSurface> surface,
            bool inverted_vertical, ProgramTargetLoad load) override;
        VulkanFdProgramPublication publish_program_target(
            HostSurface& surface,
            std::shared_ptr<VulkanFdProgramAllocation> allocation,
            std::shared_ptr<VulkanFdSemaphore> written, bool inverted_vertical) override;
        bool publication_current(const HostSurface&, const VulkanFdProgramPublication&) override;
        std::optional<std::uint32_t> program_clear_color(const HostSurface&) override;
#endif

        VulkanGlesRenderer(const VulkanGlesRenderer&) = delete;
        VulkanGlesRenderer& operator=(const VulkanGlesRenderer&) = delete;

        bool draw(DisplayFrame& frame, GlesRenderTargetKey target,
            std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
            const GlesRasterState& state) override;
        bool flush(GlesRenderTargetKey target) override;
        bool finish(GlesRenderTargetKey target) override;
        bool insert_fence(GlesRenderTargetKey target, FenceProbe& probe) override;
        bool synchronize(DisplayFrame& frame, GlesRenderTargetKey target,
            std::optional<HostRectangle>* readback_damage,
            ReadbackStamp* stamp) override;
        bool capture_readback(HostSurface& surface,
            HostSurface::CpuSnapshot& snapshot, ReadbackStamp& stamp,
            PerfCpuMapReason reason,
            std::optional<HostRectangle>* readback_damage) override;
        void acknowledge_readback(GlesRenderTargetKey target,
            const ReadbackStamp& stamp) override;
        void invalidate(GlesRenderTargetKey target) override;
        bool release(std::span<const GlesRenderTargetKey> targets) override;
        bool release_owner(std::uint64_t owner) override;
        [[nodiscard]] std::string_view name() const override
        {
            return renderer_name_;
        }
        [[nodiscard]] bool accelerated() const override { return true; }
        [[nodiscard]] bool hardware_accelerated() const override
        {
            return hardware_accelerated_;
        }
        [[nodiscard]] bool software_fallback_allowed() const override
        {
            return false;
        }
        [[nodiscard]] bool flush_is_clean() const
        {
            return !command_recording_.load(std::memory_order_acquire) &&
                   failure_reason() == PerfFallbackReason::None;
        }
        [[nodiscard]] PerfFallbackReason failure_reason() const override
        {
            return last_failure_reason_.load(std::memory_order_relaxed);
        }
        [[nodiscard]] std::uint64_t resource_bytes() const noexcept override;
        [[nodiscard]] HostNativeImage native_image(
            const HostSurface& surface) const override;
        [[nodiscard]] std::unique_ptr<CommandEncoder>
        create_command_encoder() override;
        [[nodiscard]] bool supports_depth24() const noexcept override
        {
            return depth24_format_.format != VK_FORMAT_UNDEFINED;
        }
        [[nodiscard]] bool supports_stencil8() const noexcept override
        {
            return stencil8_format_.format != VK_FORMAT_UNDEFINED;
        }
        [[nodiscard]] bool supports_depth24_stencil8() const noexcept override
        {
            return depth24_stencil8_format_.format != VK_FORMAT_UNDEFINED;
        }
        [[nodiscard]] std::shared_ptr<GlesDepth24Attachment> create_depth24(
            std::uint32_t width, std::uint32_t height) override;
        [[nodiscard]] std::shared_ptr<GlesStencil8Attachment> create_stencil8(
            std::uint32_t width, std::uint32_t height) override;
        [[nodiscard]] GlesDepthStencilAttachment create_depth24_stencil8(
            std::uint32_t width, std::uint32_t height) override;
        [[nodiscard]] PresentResult present(
            const std::shared_ptr<HostSurface>& surface) override;
        [[nodiscard]] PresentResult present(
            const std::shared_ptr<HostSurface>& surface,
            std::chrono::nanoseconds nominal_period) override;
        [[nodiscard]] bool supports_panel_draw() const override
        {
            std::lock_guard lock { mutex_ };
            return panel_pass_ != VK_NULL_HANDLE;
        }
        [[nodiscard]] PresentResult present_panel(
            const std::shared_ptr<HostSurface>& surface,
            std::chrono::nanoseconds nominal_period,
            DisplayOrientation orientation, std::uint8_t backlight,
            std::chrono::steady_clock::time_point* submitted_at) override;
        [[nodiscard]] bool native_presentation_available() const override
        {
            std::lock_guard lock { mutex_ };
            return presentation_swapchain_ != VK_NULL_HANDLE;
        }
        [[nodiscard]] bool release_presentation_surface() override;
        [[nodiscard]] bool refresh_presentation_surface() override;

    private:
        bool retire_resources(std::uint64_t owner,
            std::span<const GlesRenderTargetKey> selected);
        bool finish_commands(PerfSubmitReason reason,
            std::optional<GlesRenderTargetKey> target = std::nullopt,
            FenceProbe* probe = nullptr);
        void acknowledge_target_readback(GlesRenderTargetKey target,
            const ReadbackStamp& stamp, bool cache_committed);
        bool synchronize_impl(DisplayFrame& frame, GlesRenderTargetKey target,
            std::optional<HostRectangle>* readback_damage, ReadbackStamp* stamp,
            HostSurface* source, HostSurface::CpuSnapshot* snapshot,
            PerfCpuMapReason reason);
        class Encoder;
        struct Buffer {
            VkDevice device { };
            VkBuffer buffer { };
            VkDeviceMemory memory { };
            VkDeviceSize size { };
            void* mapped { };
            bool coherent { };
            VkDeviceSize allocation_size {}, dirty_end {};

            Buffer() = default;
            Buffer(const Buffer&) = delete;
            Buffer& operator=(const Buffer&) = delete;
            Buffer(Buffer&& other) noexcept;
            Buffer& operator=(Buffer&& other) noexcept;
            ~Buffer();
        };

        struct Image {
            std::shared_ptr<VulkanImageAllocation> allocation_owner;
            VmaAllocator allocator { };
            VmaAllocation allocation { };
            VkDevice device { };
            VkImage image { };
            VkImageView view { };
            VkImageView opaque_view {};
            std::uint64_t incarnation {};
            VkSampler sampler { };
            std::uint32_t width { };
            std::uint32_t height { };
            VkDeviceSize allocation_size { };
            std::uint32_t mip_levels { 1U };
            bool rectangle { };

            Image() = default;
            Image(const Image&) = delete;
            Image& operator=(const Image&) = delete;
            Image(Image&& other) noexcept;
            Image& operator=(Image&& other) noexcept;
            ~Image();

            void reset() noexcept;
        };

        struct DepthStencilFormat {
            VkFormat format { VK_FORMAT_UNDEFINED };
            VkImageUsageFlags usage { };
            VkExtent3D maximum_extent { };
            VkImageAspectFlags aspects { };
        };

        struct DepthStencil final : GlesDepth24Attachment, GlesStencil8Attachment {
            DepthStencil(VulkanGlesRenderer& owner, DepthStencilFormat config, Image storage)
                : renderer { owner }
                , lifetime { owner.shared_from_this() }
                , format { config }
                , image { std::move(storage) }
            {
            }

            bool clear(float depth) override { return renderer.clear_depth24(*this, depth); }
            bool clear_region(float depth, HostRectangle area) override
            {
                const std::lock_guard lock { renderer.mutex_ };
                if (!partial.depth) {
                    auto plane = make_reference_depth24(image.width, image.height);
                    if (!plane || (uniform_depth && !plane->clear(*uniform_depth)))
                        return false;
                    partial.depth = std::move(plane);
                }
                return partial.depth->clear_region(depth, area);
            }
            std::optional<float> read(std::uint32_t x, std::uint32_t y) override
            {
                return renderer.read_depth24(*this, x, y);
            }
            bool clear_stencil(std::uint8_t value, std::uint8_t mask) override
            {
                return renderer.clear_stencil8(*this, value, mask);
            }
            bool clear_stencil_region(std::uint8_t value, std::uint8_t mask, HostRectangle area) override
            {
                const std::lock_guard lock { renderer.mutex_ };
                if (!partial.stencil) {
                    auto plane = make_reference_stencil8(image.width, image.height);
                    if (!plane || (uniform_stencil && !plane->clear_stencil(*uniform_stencil, 0xff)))
                        return false;
                    partial.stencil = std::move(plane);
                }
                return partial.stencil->clear_stencil_region(value, mask, area);
            }
            std::optional<std::uint8_t> read_stencil(std::uint32_t x, std::uint32_t y) override
            {
                return renderer.read_stencil8(*this, x, y);
            }

            VulkanGlesRenderer& renderer;
            std::shared_ptr<GlesRenderer> lifetime;
            const DepthStencilFormat format;
            Image image;
            VkImageLayout layout { VK_IMAGE_LAYOUT_UNDEFINED };
            // These standalone transfer images have only clear/read clients.
            // A partial clear promotes just that plane to per-sample storage
            // until the next complete overwrite. Packed planes stay independent.
            GlesDepthStencilAttachment partial;
            std::optional<float> uniform_depth;
            std::optional<std::uint8_t> uniform_stencil;
        };

        [[nodiscard]] std::shared_ptr<DepthStencil> create_depth_stencil(
            const DepthStencilFormat& format, std::uint32_t width, std::uint32_t height);
        [[nodiscard]] bool clear_depth24(DepthStencil& attachment, float depth);
        [[nodiscard]] bool clear_stencil8(
            DepthStencil& attachment, std::uint8_t value, std::uint8_t mask);
        [[nodiscard]] std::optional<float> read_depth24(
            DepthStencil& attachment, std::uint32_t x, std::uint32_t y);
        [[nodiscard]] std::optional<std::uint8_t> read_stencil8(
            DepthStencil& attachment, std::uint32_t x, std::uint32_t y);
        [[nodiscard]] std::optional<std::uint32_t> read_depth_stencil(
            DepthStencil& attachment, VkImageAspectFlagBits aspect,
            std::uint32_t x, std::uint32_t y);

        struct ReadbackTransfer {
            Buffer download;
            std::shared_ptr<VulkanImageAllocation> source;
            std::shared_ptr<VulkanSubmissionFence> completion;
            VkDeviceSize bytes { };
            VkDeviceSize source_bytes { };
        };

        // Retain one mapped buffer from a transfer whose GPU work and CPU
        // consumer have both finished. Unsubmitted transfers and transfers
        // with a failed fence stay quarantined until renderer shutdown.
        void collect_readbacks()
        {
            std::erase_if(readbacks_, [this](const auto& transfer) {
                if (transfer.use_count() != 1 || !transfer->completion ||
                    transfer->completion->status() != VK_SUCCESS)
                    return false;
                constexpr VkDeviceSize maximum_cached_download = 4U * mebibyte;
                if (transfer->download.size <= maximum_cached_download &&
                    transfer->download.size > readback_download_.size) {
                    readback_download_ = std::move(transfer->download);
                }
                readback_bytes_ -= transfer->bytes;
                readback_source_bytes_ -= transfer->source_bytes;
                return true;
            });
        }

        struct TextureKey {
            std::uint64_t owner { };
            HostSurfaceKey surface { };
            std::uint32_t name { };
            bool uses_surface { };
            bool rectangle { };

            auto operator<=>(const TextureKey&) const = default;
        };

        struct DepthTarget {
            Image image;
            std::uint64_t clear_generation { }, stencil_generation { };
            std::weak_ptr<const void> stencil_identity;
            std::uint64_t last_batch { };
            bool initialized { };
        };

        struct DepthFramebuffer {
            VkDevice device { };
            VkFramebuffer framebuffer { };
            std::shared_ptr<DepthTarget> depth;

            ~DepthFramebuffer()
            {
                if (framebuffer != VK_NULL_HANDLE)
                    vkDestroyFramebuffer(device, framebuffer, nullptr);
            }
        };

        struct Target {
            std::uint64_t last_use_serial {};
            Image image;
            Image render_target_snapshot;
            Image stencil;
            VkFramebuffer framebuffer { };
            VkFramebuffer stencil_framebuffer { };
            std::unique_ptr<DepthFramebuffer> depth_framebuffer;
            VkImageLayout layout { VK_IMAGE_LAYOUT_UNDEFINED };
            VkImageLayout render_target_snapshot_layout {
                VK_IMAGE_LAYOUT_UNDEFINED
            };
            std::uint64_t incarnation { };
            std::uint64_t revision { 1 };
            std::optional<std::uint32_t> solid_color;
            std::uint64_t cpu_generation { };
            PerfSurfaceKind kind { PerfSurfaceKind::GlesRenderTarget };
            bool valid { };
            bool direct_read_since_cache { };
            std::optional<HostRectangle> dirty;

            // Readback may advance the CPU generation past the last upload
            // without changing the GPU image. Use the same test for scheduling
            // and recording, including a published, deferred AHB import.
            [[nodiscard]] bool current_for(HostSurface::Generations versions) const
            {
                return valid && (versions.cpu <= cpu_generation || versions.cpu <= versions.gpu);
            }
        };

        // Target bindings live in a map. Resize and retirement flush the
        // current recording before removing a binding.
        struct TargetSnapshot {
            Target* target { };
            VkImageLayout layout { };
            VkImageLayout render_target_snapshot_layout { };
            std::uint64_t revision { };
            std::uint64_t cpu_generation { };
            PerfSurfaceKind kind { };
            bool valid { };
            bool direct_read_since_cache { };
            std::optional<HostRectangle> dirty { };

            static TargetSnapshot capture(Target& target) noexcept
            {
                return { &target, target.layout,
                    target.render_target_snapshot_layout, target.revision,
                    target.cpu_generation, target.kind, target.valid,
                    target.direct_read_since_cache, target.dirty };
            }

            void restore() const noexcept
            {
                if (!target)
                    return;
                target->layout = layout;
                target->render_target_snapshot_layout =
                    render_target_snapshot_layout;
                target->revision = revision;
                // A discarded write cannot prove any particular color.
                target->solid_color.reset();
                target->cpu_generation = cpu_generation;
                target->kind = kind;
                target->valid = valid;
                target->direct_read_since_cache = direct_read_since_cache;
                target->dirty = dirty;
            }
        };

        void snapshot_guest_target(Target& target)
        {
            if (!command_recording_ || recording_present_)
                return;
            target.last_use_serial = batch_sequence_;
            if (std::ranges::find(guest_snapshots_, &target,
                    &TargetSnapshot::target) == guest_snapshots_.end())
                guest_snapshots_.push_back(TargetSnapshot::capture(target));
        }

        static void advance_revision(Target& target)
        {
            if (target.revision == std::numeric_limits<std::uint64_t>::max())
                throw std::overflow_error("Vulkan target revision exhausted");
            ++target.revision;
            target.solid_color.reset();
        }

        static void record_damage(Target& target, HostRectangle rectangle)
        {
            advance_revision(target);
            add_damage(target.dirty, rectangle);
        }

        struct PooledTarget {
            Target target;
            VkDeviceSize allocation_size { };
            std::uint64_t last_used { };
        };

        struct SurfacePreparation {
            std::uint64_t cpu_generation { };
            std::uint64_t gpu_generation { };
            DisplayFrame cpu_frame;
            std::vector<HostRectangle> cpu_damage;
        };

        struct PreparedTarget {
            HostSurface& surface;
            SurfacePreparation preparation;
        };

        bool draw_batch(DisplayFrame& frame, GlesRenderTargetKey target,
            std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
            const GlesRasterState& state, bool blend_to_premultiplied = false,
            std::optional<PreparedTarget> prepared = std::nullopt);

        struct CachedTexture {
            Image image;
            std::array<std::uint64_t, 32> mip_revisions {};
            std::uint64_t revision { };
            std::uint64_t last_used { };
            std::uint64_t last_upload_batch { };
            std::uint64_t last_use_serial { };
        };

        struct RetiredResources {
            std::uint64_t owner { };
            VkDeviceSize bytes { };
            std::map<GlesRenderTargetKey, Target> targets;
            std::map<TextureKey, CachedTexture> textures;
            std::shared_ptr<VulkanSubmissionFence> completion;
            bool detached { };
        };

        void collect_retired_resources()
        {
            // Pool trimming can evict images. Leave completed retirements
            // alone until the current import is on the queue.
            if (imports_pending())
                return;
            std::erase_if(retired_resources_, [this](const auto& retired) {
                if (!retired->detached ||
                    (retired->completion &&
                        retired->completion->status() != VK_SUCCESS))
                    return false;
                for (auto& [key, target] : retired->targets) {
                    static_cast<void>(key);
                    pool_target(std::move(target));
                }
                return true;
            });
            std::erase_if(depth_targets_, [](const auto& entry) {
                return entry.first.expired() && entry.second.use_count() == 1;
            });
        }

        struct Binding {
            VkSampler sampler {};
            VkImageView view {};
            // Vulkan may recycle a destroyed view's numerical handle.
            std::uint64_t incarnation {};
            bool operator==(const Binding&) const = default;
        };
        using Bindings = std::array<Binding, gles_abi::texture_unit_count + 1>;
        struct CommandSlot {
            std::uint64_t serial {};
            VkCommandBuffer command { };
            std::shared_ptr<VulkanSubmissionFence> fence;
            VkSemaphore image_available { };
            std::vector<std::shared_ptr<VulkanImageAllocation>> depth_stencil_allocations;
            Buffer depth_stencil_readback;
#if defined(__ANDROID__)
            VkSemaphore program_target_ready { };
            bool ready_export_failed {};
            std::optional<ProgramTargetFence> program_release;
            // One temporary SYNC_FD payload per wait. Reuse only after
            // retirement of this slot's submission fence.
            std::vector<VkSemaphore> program_target_written;
            std::vector<VkPipelineStageFlags> program_wait_stages;
            // A single EGL flush can cover several imported images. Keep
            // the wait count separate from the per-image lifetime records.
            std::size_t program_wait_count {};
            struct Import {
                Target* target;
                std::shared_ptr<AndroidAllocation> allocation;
                // A capture can return the released AHB directly to EGL.
                // Its next owner decides which pool (if any) to enter.
                bool handed_back {};
            };
            std::vector<Import> pending_imports;
            bool imports_published {};
#endif
#if defined(__ANDROID__) || defined(__linux__)
            std::vector<std::shared_ptr<void>> program_targets;
#endif
            std::array<VkDescriptorSet, sets_per_slot> descriptors {};
            std::array<Bindings, sets_per_slot> written {};
            std::size_t used_sets {};
            std::array<std::size_t, 8> recent_sets {};
            Buffer staging;
            Buffer vertex;
            Buffer uniform;
            VkDeviceSize staging_bytes_used { };
            VkDeviceSize vertex_bytes_used { };
            unsigned small_staging_batches {}, small_vertex_batches {};
            std::size_t draw_count { };
            bool in_flight { };
        };

        void prepare_depth_transfer(
            CommandSlot& slot, const DepthStencil& attachment, VkImageLayout target);
        CommandSlot& clear_depth_stencil(DepthStencil& attachment,
            VkImageAspectFlagBits aspect, VkClearDepthStencilValue value);
        [[nodiscard]] std::uint32_t find_memory_type(std::uint32_t candidates,
            VkMemoryPropertyFlags required,
            VkMemoryPropertyFlags preferred = 0) const;
        [[nodiscard]] Buffer create_buffer(VkDeviceSize size,
            VkBufferUsageFlags usage, VkMemoryPropertyFlags required,
            VkMemoryPropertyFlags preferred = 0) const;
        void create_color_image_pool();
        [[nodiscard]] Image create_image(std::uint32_t width,
            std::uint32_t height, VkImageUsageFlags usage, bool sampled,
            bool rectangle, VkFormat format = color_format,
            VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT,
            std::uint32_t mip_levels = 1U) const;
        void ensure_buffer(
            Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage) const;
        [[nodiscard]] Target& ensure_target(
            GlesRenderTargetKey key, std::uint32_t width, std::uint32_t height);
        [[nodiscard]] std::optional<Target> take_pooled_target(
            std::uint32_t width, std::uint32_t height);
        void pool_target(Target&& target);
        void trim_target_pool();
        void destroy_target_framebuffers(Target& target) noexcept;
        [[nodiscard]] static VkDeviceSize target_allocation_size(
            const Target& target);
        void ensure_stencil_framebuffer(Target& target);
        DepthFramebuffer& ensure_depth_framebuffer(
            Target& target, const std::shared_ptr<const void>& attachment);
        void clear_depth(VkCommandBuffer command, DepthTarget& target,
            const GlesRasterDepth& depth, bool inverted);
        void upload(Buffer& buffer, const void* data, std::size_t size,
            VkDeviceSize offset = 0,
            PerfSurfaceKind surface = PerfSurfaceKind::Unknown) const;
        void upload_rectangle(Buffer& buffer, VkDeviceSize offset,
            const std::uint32_t* pixels, std::uint32_t pitch, HostRectangle area,
            PerfSurfaceKind surface = PerfSurfaceKind::Unknown) const;
        [[nodiscard]] std::span<const std::byte> mapped_download(
            const Buffer& buffer, std::size_t size, PerfSurfaceKind surface) const;
        void download(const Buffer& buffer, void* destination, std::size_t size,
            PerfSurfaceKind surface = PerfSurfaceKind::Unknown) const;
        void begin_commands();
        void submit_commands(bool wait = true,
            PerfSubmitReason reason = PerfSubmitReason::Other,
            VkSemaphore wait_semaphore = VK_NULL_HANDLE,
            VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT,
            VkSemaphore signal_semaphore = VK_NULL_HANDLE,
            PerfGlesSync sync = PerfGlesSync::Flush);
        bool imports_pending()
        {
#if defined(__ANDROID__)
            return command_recording_ && !command_slot().pending_imports.empty();
#else
            return false;
#endif
        }
        void flush_imports()
        {
            if (imports_pending())
                submit_commands(false, PerfSubmitReason::GlesSync, VK_NULL_HANDLE,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, VK_NULL_HANDLE, PerfGlesSync::TargetImport);
        }
        void wait_for_slot(CommandSlot& slot);
        [[nodiscard]] bool try_wait_for_slot(CommandSlot& slot);
        void wait_for_all_slots();
        [[nodiscard]] CommandSlot& command_slot()
        {
            return command_slots_[recording_present_ ? present_slot_index_
                                                    : command_slot_index_];
        }
        void end_render_pass();
        [[nodiscard]] bool encode_fill(HostSurface& destination,
            HostRectangle rectangle, std::uint32_t argb, HostCompositeMode mode,
            std::uint8_t global_alpha);
        [[nodiscard]] bool encode_copy(HostSurface& source,
            HostSurface& destination, HostRectangle source_rectangle,
            HostRectangle destination_rectangle, HostCompositeMode mode,
            std::uint8_t global_alpha, HostFilter filter, HostRotation rotation,
            std::optional<HostRectangle> clip, const ColorBlit* transfer = nullptr,
            const VkClearValue* panel_clear = nullptr);
        [[nodiscard]] bool encode_fill_triangles(HostSurface& destination,
            std::span<const HostPoint> positions, HostRectangle scissor,
            std::uint32_t argb, HostCompositeMode mode,
            std::uint8_t global_alpha);
        [[nodiscard]] bool encode_copy_triangles(HostSurface& source,
            HostSurface& destination,
            std::span<const HostTexturedVertex> vertices, HostRectangle scissor,
            HostCompositeMode mode, std::uint8_t global_alpha,
            HostFilter filter);
        [[nodiscard]] bool encode_fill_quad(HostSurface& destination,
            std::span<const HostPoint> positions, HostRectangle scissor,
            std::uint32_t argb, HostCompositeMode mode,
            std::uint8_t global_alpha);
        [[nodiscard]] bool encode_copy_quad(HostSurface& source,
            HostSurface& destination,
            std::span<const HostTexturedVertex> vertices,
            HostRectangle source_rectangle, HostRectangle scissor,
            HostCompositeMode mode, std::uint8_t global_alpha,
            HostFilter filter);
        [[nodiscard]] bool draw_host_texture(Target& source,
            Target& destination, HostSurfaceKey destination_key,
            HostSurfaceDescriptor destination_descriptor,
            std::span<const GpuVertex> vertices, HostRectangle viewport,
            HostRectangle scissor, HostCompositeMode mode,
            std::uint8_t global_alpha, VkSampler sampler, bool ordered_quad = false,
            std::optional<HostRectangle> source_clamp = std::nullopt,
            bool panel = false, bool opaque = false, const VkClearValue* panel_clear = nullptr);
        [[nodiscard]] Target& prepare_host_surface(HostSurface& surface,
            const DisplayFrame& cpu_frame, std::uint64_t cpu_generation,
            std::uint64_t gpu_generation,
            std::vector<HostRectangle> cpu_damage,
            TargetSnapshot* snapshot = nullptr);
        [[nodiscard]] SurfacePreparation capture_surface_preparation(
            HostSurface& surface,
            PerfCpuMapReason reason = PerfCpuMapReason::HostUpload);
        [[nodiscard]] bool create_presentation_swapchain();
        [[nodiscard]] bool recreate_presentation_surface();
        void destroy_presentation_swapchain() noexcept;
        [[nodiscard]] PresentResult present_target(
            HostSurface& surface, std::chrono::nanoseconds nominal_period,
            DisplayOrientation orientation, std::uint8_t backlight,
            std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point deadline,
            std::chrono::steady_clock::time_point* submitted_at);
        void create_panel_pass();
        void record_panel_draw(Target& target, std::uint32_t image_index,
            DisplayOrientation orientation, std::uint8_t backlight);
        void record_panel_blit(Target& target, std::uint32_t image_index);
        void checkpoint_pipeline_cache(
            std::unique_lock<std::mutex>* recording = nullptr) noexcept;
        VkResult wait_submitted_work()
        {
            std::lock_guard queue_lock { queue_mutex_ };
            return vkDeviceWaitIdle(device_);
        }
        // Requires the recording lock or exclusive ownership during shutdown.
        VkResult wait_device_idle()
        {
            try {
                flush_imports();
            } catch (...) {
                last_failure_reason_.store(PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
                const auto idle = wait_submitted_work();
                return idle == VK_SUCCESS ? VK_ERROR_UNKNOWN : idle;
            }
            return wait_submitted_work();
        }
        void discard_recording() noexcept;
        void discard_commands() noexcept;
        [[nodiscard]] VkShaderModule create_shader_module(
            std::span<const std::uint32_t> code) const;
        [[nodiscard]] VkPipeline pipeline(const PipelineKey& key);
        [[nodiscard]] std::optional<VkBlendFactor> blend_factor(
            std::uint32_t factor) const;
        void expand_vertices(std::vector<GpuVertex>& result,
            std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
            const GlesRasterState& state, bool ignore_culling) const;
        [[nodiscard]] GpuFixedFunctionState fixed_function_state(
            const GlesRasterState& state) const;
        void prepare_color_attachment(VkCommandBuffer command, Target& target) const;
        void transition_image(VkCommandBuffer command, VkImage image,
            VkImageLayout old_layout, VkImageLayout new_layout,
            VkPipelineStageFlags source_stage,
            VkPipelineStageFlags destination_stage, VkAccessFlags source_access,
            VkAccessFlags destination_access,
            std::uint32_t mip_levels = 1U,
            VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) const;
        void destroy() noexcept;

        VulkanPresentTiming presentation_timing_;
        std::shared_ptr<VulkanDeviceContext> context_ = std::make_shared<VulkanDeviceContext>();
        std::weak_ptr<HostMetalDevice> metal_;
        VkInstance& instance_ { context_->instance };
        bool native_program_target_ { };
#if defined(__ANDROID__)
        struct AndroidImport {
            VulkanGlesRenderer* renderer {};
            std::shared_ptr<HostSurface> surface;
            std::shared_ptr<AndroidAllocation> allocation;
            std::optional<ProgramTargetFence> fence;
            // Local to one synchronous publication. Only the leader owns
            // the fd. No pointer to this batch escapes into a command slot.
            AndroidImport* leader {};
            bool waited {};
            Target* target {};
            bool inverted {}, accepted {};
        };
        // The existing EGL publication callback is synchronous. Collect its
        // fence on this FIFO thread only, never across renderer calls or waits.
        inline static thread_local AndroidImport* collecting_import_ {};
        bool publish_program_target(const std::shared_ptr<HostSurface>& surface,
            std::shared_ptr<AndroidAllocation> allocation, int ready_fd, bool inverted, int covered_fd);
        void submit_program_imports(std::span<AndroidImport> imports, bool defer = false);
        VkResult prepare_program_signal(CommandSlot& slot);
        VkResult export_program_signal(CommandSlot& slot, int& fd);
        int submit_program_release(PerfGlesSync sync, bool cache_only = false);
        unsigned cache_import_releases_ {};
        // ProgramTargetPool counts RGBA8 pixels, not bytes.
        static constexpr std::uint64_t program_pool_pixels = 16U * mebibyte / 4U;
        ProgramTargetPool<AndroidAllocation, program_pool_pixels> program_pool_;
        ProgramTargetPool<AndroidAllocation, 32U * mebibyte / 4U> sample_pool_;
        PFN_vkGetSemaphoreFdKHR get_semaphore_fd_ {};
        PFN_vkImportSemaphoreFdKHR import_semaphore_fd_ {};
#endif
#if defined(__linux__) && !defined(__ANDROID__)
        ProgramTargetPool<VulkanFdProgramAllocation> program_pool_, sample_pool_;
        GlesProgramTarget::DeviceIdentity program_device_ { };
        PFN_vkGetMemoryFdKHR get_memory_fd_ {};
        PFN_vkGetSemaphoreFdKHR get_semaphore_fd_ {};
#endif
        VulkanPresenterConfiguration presenter_;
        VkSurfaceKHR presentation_surface_ { };
        VkSwapchainKHR presentation_swapchain_ { };
        VkFormat presentation_format_ { };
        VkRenderPass panel_pass_ { };
        VkSampler panel_sampler_ { };
        VkSemaphore acquire_semaphore_ { };
        std::vector<VkImageView> panel_views_;
        std::vector<VkFramebuffer> panel_framebuffers_;
        std::size_t observed_pipelines_ { };
        std::size_t checkpointed_pipelines_ { };
        unsigned stable_frames_ { };
        VkFilter presentation_filter_ { VK_FILTER_NEAREST };
        VkExtent2D presentation_extent_ { };
        std::vector<VkImage> presentation_images_;
        std::vector<VkImageLayout> presentation_layouts_;
        std::vector<VkSemaphore> presentation_render_finished_;
        VkPhysicalDevice& physical_device_ { context_->physical };
        bool hardware_accelerated_ { };
        float maximum_sampler_anisotropy_ { 1.0F };
        VkFormat stencil_format_ { VK_FORMAT_UNDEFINED };
        DepthStencilFormat depth24_format_;
        DepthStencilFormat stencil8_format_;
        DepthStencilFormat depth24_stencil8_format_;
        std::vector<std::pair<std::weak_ptr<VulkanImageAllocation>, VkDeviceSize>>
            depth_stencil_allocations_;
        VkFormat depth_format_ { VK_FORMAT_UNDEFINED };
        VkDevice& device_ { context_->device };
        VmaAllocator& image_allocator_ { context_->allocator };
        VmaPool color_image_pool_ { };
        VkQueue& queue_ { context_->queue };
        std::uint32_t& queue_family_ { context_->family };
        VkPhysicalDeviceMemoryProperties memory_properties_ { };
        VkCommandPool command_pool_ { };
        VkRenderPass render_pass_ { };
        VkRenderPass clear_render_pass_ { };
        VkRenderPass stencil_render_pass_ { };
        VkRenderPass depth_render_pass_ { };
        VkDescriptorSetLayout descriptor_layout_ { };
        VkPipelineLayout pipeline_layout_ { };
        VkPipelineCache pipeline_cache_ { };
        VkDescriptorPool descriptor_pool_ { };
        VkSampler host_clamp_sampler_ { }, host_linear_sampler_ {};
        std::map<GlesSamplerState, VkSampler> texture_samplers_;
        [[nodiscard]] VkSampler texture_sampler(const GlesSamplerState& state);
        VkShaderModule vertex_shader_ { };
        VkShaderModule fragment_shader_ { };
        VkShaderModule fetch_shader_ { };
        VkShaderModule copy_shader_ { };
        std::map<PipelineKey, VkPipeline> pipelines_;
        const std::uint64_t renderer_incarnation_ {
            allocate_gles_renderer_owner()
        };
        std::uint64_t next_target_incarnation_ { 1 };
        std::map<GlesRenderTargetKey, Target> targets_;
        std::map<std::weak_ptr<const void>, std::shared_ptr<DepthTarget>,
            std::owner_less<>> depth_targets_;
        std::vector<std::shared_ptr<RetiredResources>> retired_resources_;
        std::vector<std::shared_ptr<ReadbackTransfer>> readbacks_;
        Buffer readback_download_;
        VkDeviceSize readback_bytes_ { };
        VkDeviceSize readback_source_bytes_ { };
        std::multimap<std::pair<std::uint32_t, std::uint32_t>, PooledTarget>
            target_pool_;
        VkDeviceSize target_pool_bytes_ { };
        std::uint64_t target_pool_use_sequence_ { };
        std::shared_ptr<HostSurface> quad_white_surface_;
        std::map<TextureKey, CachedTexture> texture_cache_;
        VkDeviceSize texture_cache_bytes_ { };
        VkDeviceSize texture_cache_budget_bytes_ {
            default_texture_cache_budget
        };
        std::uint64_t texture_use_sequence_ { };
        // All slots submit to one ordered queue. Discarded batches leave
        // harmless gaps in the sequence.
        std::uint64_t batch_sequence_ { 1 }, completed_serial_ {};
        std::vector<std::pair<std::uint64_t, Image>> retired_images_;
        std::vector<std::pair<std::uint64_t, std::unique_ptr<DepthFramebuffer>>> retired_depth_;

        void retire_texture(CachedTexture& texture)
        {
            if (texture.last_use_serial > completed_serial_)
                retired_images_.emplace_back(texture.last_use_serial, std::move(texture.image));
        }

        void complete_slot(CommandSlot& slot)
        {
            slot.in_flight = false;
#if defined(__ANDROID__)
            slot.program_release.reset();
#endif
            // Recycle only after this slot's fence. Reallocate on demand after
            // 32 consecutive low-use submissions, never on an isolated dip.
            if (slot.small_staging_batches >= small_batch_recycle_threshold) {
                slot.staging = {};
                slot.small_staging_batches = 0;
            }
            if (slot.small_vertex_batches >= small_batch_recycle_threshold) {
                slot.vertex = {};
                slot.small_vertex_batches = 0;
            }
            slot.depth_stencil_allocations.clear();
            completed_serial_ = std::max(completed_serial_, slot.serial);
            std::erase_if(retired_depth_, [this](const auto& item) {
                return item.first <= completed_serial_;
            });
            std::erase_if(retired_images_, [this](const auto& item) {
                return item.first <= completed_serial_;
            });
        }
        Image white_image_;
        mutable std::uint64_t image_sequence_ {};
        VkDeviceSize atom_size_ { 1 };
        VkDeviceSize uniform_stride_ { };
        struct BoundState {
            VkPipeline pipeline {};
            VkBuffer vertex {};
            VkViewport viewport {};
            VkRect2D scissor {};
            std::array<float, 2> bias {};
            std::array<float, 4> blend {};
        } bound_;
        VkDescriptorSet descriptor_for(CommandSlot& slot, const Bindings& bindings);
        void initialize_descriptors();
        std::array<CommandSlot, command_ring_size> command_slots_;
        std::size_t command_slot_index_ { };
        std::size_t present_slot_index_ { guest_slot_count };
        bool recording_present_ { };
        std::shared_ptr<VulkanSubmissionFence> last_submission_;
        std::atomic<bool> command_recording_ { false };
        std::vector<TargetSnapshot> guest_snapshots_;
        bool render_pass_open_ { };
        bool isolate_feedback_ { };
        // The pending rectangles only describe the current color pass.
        std::array<VkRect2D, maximum_batch_draws> color_writes_ {};
        std::size_t color_write_count_ {};

        void track_color_write(VkRect2D bounds)
        {
            if (color_write_count_ < color_writes_.size())
                color_writes_[color_write_count_++] = bounds;
        }

        bool overlaps_color_write(VkRect2D bounds) const
        {
            if (color_write_count_ == color_writes_.size())
                return true;
            return std::ranges::any_of(std::span(color_writes_).first(color_write_count_),
                [bounds](const VkRect2D& r) {
                    return bounds.offset.x < std::int64_t(r.offset.x) + r.extent.width &&
                        r.offset.x < std::int64_t(bounds.offset.x) + bounds.extent.width &&
                        bounds.offset.y < std::int64_t(r.offset.y) + r.extent.height &&
                        r.offset.y < std::int64_t(bounds.offset.y) + bounds.extent.height;
                });
        }
        VkFramebuffer render_pass_framebuffer_ { };
        std::optional<GlesRenderTargetKey> render_pass_target_;
        std::string renderer_name_;
        std::filesystem::path pipeline_cache_path_;
        // Lock order: presentation lifetime, recording state, queue.
        // Never reacquire recording state while still holding the queue.
        std::mutex present_mutex_;
        std::mutex& queue_mutex_ { context_->queue_mutex };
        // draw_batch holds mutex_ until upload has copied the vertices.
        std::vector<GpuVertex> vertex_scratch_;
        mutable std::mutex mutex_;
        // Non-zero only while a native presenter owns mutex_ and has committed
        // to submit every command recorded before releasing it. Encoder::submit
        // may then use that guaranteed queue boundary instead of blocking a
        // Guest thread on presentation work.
        std::atomic<std::uint32_t> presentation_submissions_pending_ { };
        std::atomic<PerfFallbackReason> last_failure_reason_ {
            PerfFallbackReason::None
        };
    };

    VulkanGlesRenderer::Buffer::Buffer(Buffer&& other) noexcept
        : device { std::exchange(other.device, VK_NULL_HANDLE) }
        , buffer { std::exchange(other.buffer, VK_NULL_HANDLE) }
        , memory { std::exchange(other.memory, VK_NULL_HANDLE) }
        , size { std::exchange(other.size, 0) }
        , mapped { std::exchange(other.mapped, nullptr) }
        , coherent { std::exchange(other.coherent, false) }
        , allocation_size { other.allocation_size }
        , dirty_end { std::exchange(other.dirty_end, 0) }
    {
    }

    VulkanGlesRenderer::Buffer& VulkanGlesRenderer::Buffer::operator=(
        Buffer&& other) noexcept
    {
        if (this == &other)
            return *this;
        if (mapped != nullptr)
            vkUnmapMemory(device, memory);
        if (buffer != VK_NULL_HANDLE)
            vkDestroyBuffer(device, buffer, nullptr);
        if (memory != VK_NULL_HANDLE)
            vkFreeMemory(device, memory, nullptr);
        device = std::exchange(other.device, VK_NULL_HANDLE);
        buffer = std::exchange(other.buffer, VK_NULL_HANDLE);
        memory = std::exchange(other.memory, VK_NULL_HANDLE);
        size = std::exchange(other.size, 0);
        mapped = std::exchange(other.mapped, nullptr);
        coherent = std::exchange(other.coherent, false);
        allocation_size = other.allocation_size;
        dirty_end = std::exchange(other.dirty_end, 0);
        return *this;
    }

    VulkanGlesRenderer::Buffer::~Buffer()
    {
        if (mapped != nullptr)
            vkUnmapMemory(device, memory);
        if (buffer != VK_NULL_HANDLE)
            vkDestroyBuffer(device, buffer, nullptr);
        if (memory != VK_NULL_HANDLE)
            vkFreeMemory(device, memory, nullptr);
    }

    VulkanGlesRenderer::Image::Image(Image&& other) noexcept
        : allocation_owner { std::move(other.allocation_owner) }
        , allocator { std::exchange(other.allocator, nullptr) }
        , allocation { std::exchange(other.allocation, nullptr) }
        , device { std::exchange(other.device, VK_NULL_HANDLE) }
        , image { std::exchange(other.image, VK_NULL_HANDLE) }
        , view { std::exchange(other.view, VK_NULL_HANDLE) }
        , opaque_view { std::exchange(other.opaque_view, VK_NULL_HANDLE) }
        , incarnation { other.incarnation }
        , sampler { std::exchange(other.sampler, VK_NULL_HANDLE) }
        , width { std::exchange(other.width, 0) }
        , height { std::exchange(other.height, 0) }
        , allocation_size { std::exchange(other.allocation_size, 0) }
        , mip_levels { std::exchange(other.mip_levels, 1U) }
        , rectangle { std::exchange(other.rectangle, false) }
    {
    }

    VulkanGlesRenderer::Image& VulkanGlesRenderer::Image::operator=(
        Image&& other) noexcept
    {
        if (this == &other)
            return *this;
        reset();
        allocation_owner = std::move(other.allocation_owner);
        allocator = std::exchange(other.allocator, nullptr);
        allocation = std::exchange(other.allocation, nullptr);
        device = std::exchange(other.device, VK_NULL_HANDLE);
        image = std::exchange(other.image, VK_NULL_HANDLE);
        view = std::exchange(other.view, VK_NULL_HANDLE);
        opaque_view = std::exchange(other.opaque_view, VK_NULL_HANDLE);
        incarnation = other.incarnation;
        sampler = std::exchange(other.sampler, VK_NULL_HANDLE);
        width = std::exchange(other.width, 0);
        height = std::exchange(other.height, 0);
        allocation_size = std::exchange(other.allocation_size, 0);
        mip_levels = std::exchange(other.mip_levels, 1U);
        rectangle = std::exchange(other.rectangle, false);
        return *this;
    }

    VulkanGlesRenderer::Image::~Image() { reset(); }

    void VulkanGlesRenderer::Image::reset() noexcept
    {
        if (opaque_view)
            vkDestroyImageView(device, std::exchange(opaque_view, VK_NULL_HANDLE), nullptr);
        if (allocation_owner) {
            allocation_owner.reset();
        } else {
            // Partial construction still owns raw handles until the shared
            // allocation owner is successfully installed at create_image end.
            if (sampler != VK_NULL_HANDLE)
                vkDestroySampler(device, sampler, nullptr);
            if (view != VK_NULL_HANDLE)
                vkDestroyImageView(device, view, nullptr);
            if (allocator != nullptr)
                vmaDestroyImage(allocator, image, allocation);
        }
        allocator = nullptr;
        allocation = nullptr;
        device = VK_NULL_HANDLE;
        image = VK_NULL_HANDLE;
        view = VK_NULL_HANDLE;
        sampler = VK_NULL_HANDLE;
    }

    class VulkanGlesRenderer::Encoder final : public ScanoutCommandEncoder {
    public:
        explicit Encoder(VulkanGlesRenderer& renderer)
            : renderer_ { renderer }
        {
        }

        bool can_assist_draw(const HostSurface* source, const HostSurface& destination,
            HostCompositeMode mode, bool ordered_quad) const override
        {
            // Leave allocation, slot waits and busy presentation to the
            // worker. This is a scheduling hint. The encoder rechecks state.
            const auto source_versions = source ? source->generations() : HostSurface::Generations {};
            const auto target_versions = destination.generations();
            std::unique_lock lock { renderer_.mutex_, std::try_to_lock };
            if (!lock)
                return false;
            const auto& slot = renderer_.command_slot();
            if (slot.in_flight && slot.fence->status() != VK_SUCCESS)
                return false;
            const auto target = renderer_.targets_.find(destination.key());
            const auto matches = [](const Target& image, HostSurfaceDescriptor size) {
                return image.image.width == size.width && image.image.height == size.height;
            };
            if (target == renderer_.targets_.end() || !target->second.current_for(target_versions) ||
                !matches(target->second, destination.descriptor()))
                return false;
            // An unblended clear needs neither a pipeline nor vertex storage.
            if (!source)
                return mode == HostCompositeMode::Copy && !ordered_quad;
            const auto size = source->descriptor();
            const auto output = destination.descriptor();
            const bool scanout = output.kind == PerfSurfaceKind::Scanout && !ordered_quad;
            if (scanout) {
                // Queue present runs outside mutex_. Don't volunteer the
                // guest thread for a submit behind a busy native presenter.
                std::unique_lock queue_lock { renderer_.queue_mutex_, std::try_to_lock };
                if (!queue_lock)
                    return false;
            }
            // A full panel copy uses vkCmdCopyImage. There is no shader,
            // vertex arena or draw descriptor to warm on this path.
            const bool transfer = scanout && mode == HostCompositeMode::Copy &&
                size.width == output.width && size.height == output.height;
            // The compositor probes each plane before recording any of them.
            // Budget for the entire bounded group at each probe.
            const auto draws = scanout ? 3U : 1U;
            if (!transfer && (slot.draw_count + draws > maximum_batch_draws ||
                    (slot.in_flight && slot.small_vertex_batches >= small_batch_recycle_threshold) ||
                    slot.vertex_bytes_used + draws * 6 * sizeof(GpuVertex) > slot.vertex.size ||
                    (ordered_quad && !target->second.stencil_framebuffer) ||
                    !renderer_.pipelines_.contains(host_texture_pipeline_key(mode, ordered_quad))))
                return false;
            const auto input = renderer_.targets_.find(source->key());
            if (input != renderer_.targets_.end()) {
                // Resizing a live binding can force a wait for every slot.
                if (!matches(input->second, size))
                    return false;
                if (input->second.current_for(source_versions))
                    return true;
            } else if (!renderer_.target_pool_.contains({ size.width, size.height })) {
                return false;
            }

            if (scanout && !transfer)
                return false;
            // Bound CPU work even if damage expands to the whole image.
            // The existing slot must accommodate the upload without a flush.
            constexpr VkDeviceSize upload_limit = 64U * 1024U;
            const auto pixels = VkDeviceSize { size.width } * size.height;
            const auto start = (slot.staging_bytes_used + staging_alignment - 1U) &
                               ~(staging_alignment - 1U);
            return pixels <= upload_limit / sizeof(std::uint32_t) &&
                   start + pixels * sizeof(std::uint32_t) <= slot.staging.size;
        }

        bool flush_is_clean() const override { return renderer_.flush_is_clean(); }

        bool clear_and_blend_panel(HostSurface& source, HostSurface& destination,
            std::uint32_t background) override
        {
            const auto output = destination.descriptor();
            const HostRectangle full { 0, 0, output.width, output.height };
            const auto clear = argb_clear_value(background);
            if (!renderer_.encode_copy(source, destination, full, full,
                    HostCompositeMode::PremultipliedSourceOver, 255, HostFilter::Nearest,
                    HostRotation::Identity, std::nullopt, nullptr, &clear))
                return false;
            performance_counters().record_host_fill();
            performance_counters().record_host_copy();
            return true;
        }

        bool fill(const std::shared_ptr<HostSurface>& destination,
            HostRectangle rectangle, std::uint32_t argb, HostCompositeMode mode,
            std::uint8_t global_alpha) override
        {
            const auto encoded = destination != nullptr &&
                                 renderer_.encode_fill(*destination, rectangle,
                                     argb, mode, global_alpha);
            if (encoded)
                performance_counters().record_host_fill();
            return encoded;
        }

        bool copy(const std::shared_ptr<HostSurface>& source,
            const std::shared_ptr<HostSurface>& destination,
            HostRectangle source_rectangle, HostRectangle destination_rectangle,
            HostCompositeMode mode, std::uint8_t global_alpha,
            HostFilter filter, HostRotation rotation,
            std::optional<HostRectangle> clip) override
        {
            const auto encoded =
                source != nullptr && destination != nullptr &&
                renderer_.encode_copy(*source, *destination, source_rectangle,
                    destination_rectangle, mode, global_alpha, filter, rotation,
                    clip);
            if (encoded)
                performance_counters().record_host_copy();
            return encoded;
        }

        bool fill_quad(const std::shared_ptr<HostSurface>& destination,
            std::span<const HostPoint> positions, HostRectangle scissor,
            std::uint32_t argb, HostCompositeMode mode,
            std::uint8_t global_alpha) override
        {
            const auto encoded =
                destination != nullptr &&
                renderer_.encode_fill_quad(
                    *destination, positions, scissor, argb, mode, global_alpha);
            if (encoded)
                performance_counters().record_host_fill();
            return encoded;
        }

        bool copy_quad(const std::shared_ptr<HostSurface>& source,
            const std::shared_ptr<HostSurface>& destination,
            std::span<const HostTexturedVertex> vertices,
            HostRectangle source_rectangle, HostRectangle scissor,
            HostCompositeMode mode, std::uint8_t global_alpha,
            HostFilter filter) override
        {
            const auto encoded =
                source != nullptr && destination != nullptr &&
                renderer_.encode_copy_quad(*source, *destination, vertices,
                    source_rectangle, scissor, mode, global_alpha, filter);
            if (encoded)
                performance_counters().record_host_copy();
            return encoded;
        }

        bool fill_triangles(const std::shared_ptr<HostSurface>& destination,
            std::span<const HostPoint> positions, HostRectangle scissor,
            std::uint32_t argb, HostCompositeMode mode,
            std::uint8_t global_alpha) override
        {
            const auto encoded =
                destination != nullptr &&
                renderer_.encode_fill_triangles(
                    *destination, positions, scissor, argb, mode, global_alpha);
            if (encoded)
                performance_counters().record_host_fill();
            return encoded;
        }

        bool copy_triangles(const std::shared_ptr<HostSurface>& source,
            const std::shared_ptr<HostSurface>& destination,
            std::span<const HostTexturedVertex> vertices, HostRectangle scissor,
            HostCompositeMode mode, std::uint8_t global_alpha,
            HostFilter filter) override
        {
            const auto encoded =
                source != nullptr && destination != nullptr &&
                renderer_.encode_copy_triangles(*source, *destination, vertices,
                    scissor, mode, global_alpha, filter);
            if (encoded)
                performance_counters().record_host_copy();
            return encoded;
        }

        bool submit(PerfSubmitReason reason) override
        {
            // Native presentation serializes the same global command stream and
            // always submits it before releasing renderer_.mutex_. If it
            // already owns that lock, waiting here can pin the only Guest CPU
            // for an entire host-present interval even though presentation will
            // satisfy this non-blocking flush itself.
            if (renderer_.presentation_submissions_pending_.load(
                    std::memory_order_acquire) != 0) {
                return true;
            }
            std::lock_guard lock { renderer_.mutex_ };
            try {
                renderer_.submit_commands(false, reason);
                // The presentation shortcut above does not certify that
                // the command stream has already been submitted.
                if (reason == PerfSubmitReason::Compositor)
                    GlesCopyAssist::compositor_submitted(renderer_);
                return true;
            } catch (...) {
                renderer_.last_failure_reason_.store(
                    PerfFallbackReason::BackendFailure,
                    std::memory_order_relaxed);
                renderer_.discard_commands();
                return false;
            }
        }

        bool finish(PerfSubmitReason reason) override
        {
            return renderer_.finish_commands(reason);
        }

        bool try_finish() override
        {
            std::unique_lock lock { renderer_.mutex_, std::try_to_lock };
            if (!lock || renderer_.command_recording_ ||
                !renderer_.retired_resources_.empty())
                return false;
            // The mutex keeps the exact queue boundary stable for this poll.
            const auto& fence = renderer_.last_submission_;
            if (fence && fence->wait(0) != VK_SUCCESS)
                return false;
            renderer_.last_failure_reason_.store(
                PerfFallbackReason::None, std::memory_order_relaxed);
            return true;
        }

    private:
        VulkanGlesRenderer& renderer_;
    };

    VulkanGlesRenderer::VulkanGlesRenderer(std::filesystem::path pipeline_cache,
        const VulkanPresenterConfiguration* presenter,
        GlesDeviceSelection selection)
        : presenter_ { presenter != nullptr ? *presenter
                                            : VulkanPresenterConfiguration { } }
        , pipeline_cache_path_ { std::move(pipeline_cache) }
    {
        try {
            constexpr std::array<std::uint32_t, 1> white { 0xffffffffU };
            quad_white_surface_ = make_host_surface(quad_white_surface_key,
                HostSurfaceDescriptor { 1U, 1U, sizeof(std::uint32_t), 0U,
                    PerfSurfaceKind::Unknown },
                white);
            auto application = make_vulkan_structure<VkApplicationInfo>(
                VK_STRUCTURE_TYPE_APPLICATION_INFO);
            application.pApplicationName = "iLEmu";
            application.applicationVersion = VK_MAKE_VERSION(0, 1, 0);
            application.pEngineName = "iLEmu GLES HLE";
            application.engineVersion = VK_MAKE_VERSION(0, 1, 0);
            application.apiVersion = VK_API_VERSION_1_0;
#if defined(__ANDROID__) || defined(__linux__)
            const auto enumerate_version =
                reinterpret_cast<PFN_vkEnumerateInstanceVersion>(
                    vkGetInstanceProcAddr(
                        nullptr, "vkEnumerateInstanceVersion"));
            if (enumerate_version) {
                std::uint32_t version;
                require_success(
                    enumerate_version(&version), "vkEnumerateInstanceVersion");
                application.apiVersion = std::min(version, VK_API_VERSION_1_1);
            }
#endif

            auto instance_info = make_vulkan_structure<VkInstanceCreateInfo>(
                VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO);
            instance_info.pApplicationInfo = &application;
            std::vector<const char*> instance_extensions;
            instance_extensions.reserve(presenter_.instance_extensions.size());
            for (const auto& extension : presenter_.instance_extensions)
                instance_extensions.push_back(extension.c_str());
            if (presenter_.create_surface)
                presentation_timing_.add_instance_extensions(
                    instance_extensions);
            instance_info.enabledExtensionCount =
                static_cast<std::uint32_t>(instance_extensions.size());
            instance_info.ppEnabledExtensionNames =
                instance_extensions.empty() ? nullptr
                                            : instance_extensions.data();
            require_success(
                vkCreateInstance(&instance_info, nullptr, &instance_),
                "vkCreateInstance");
            if (presenter_.create_surface) {
                presentation_surface_ =
                    reinterpret_cast<VkSurfaceKHR>(presenter_.create_surface(
                        reinterpret_cast<std::uintptr_t>(instance_)));
            }

            std::uint32_t device_count { };
            require_success(
                vkEnumeratePhysicalDevices(instance_, &device_count, nullptr),
                "vkEnumeratePhysicalDevices");
            if (device_count == 0) {
                throw std::runtime_error {
                    "Vulkan exposes no physical devices"
                };
            }
            std::vector<VkPhysicalDevice> devices(device_count);
            require_success(vkEnumeratePhysicalDevices(
                                instance_, &device_count, devices.data()),
                "vkEnumeratePhysicalDevices");

            const auto device_score = [](VkPhysicalDevice device) {
                VkPhysicalDeviceProperties properties { };
                vkGetPhysicalDeviceProperties(device, &properties);
                switch (properties.deviceType) {
                case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU:
                    return 300;
                case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
                    return 200;
                case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU:
                    return 100;
                case VK_PHYSICAL_DEVICE_TYPE_CPU:
                    return 0;
                default:
                    return 50;
                }
            };
            std::stable_sort(devices.begin(), devices.end(),
                [&](VkPhysicalDevice left, VkPhysicalDevice right) {
                    return device_score(left) > device_score(right);
                });
            for (const auto candidate : devices) {
                VkPhysicalDeviceProperties properties { };
                vkGetPhysicalDeviceProperties(candidate, &properties);
                const auto cpu_device =
                    properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_CPU;
                if (selection == GlesDeviceSelection::SoftwareOnly &&
                    !cpu_device) {
                    continue;
                }
                std::uint32_t family_count { };
                vkGetPhysicalDeviceQueueFamilyProperties(
                    candidate, &family_count, nullptr);
                std::vector<VkQueueFamilyProperties> families(family_count);
                vkGetPhysicalDeviceQueueFamilyProperties(
                    candidate, &family_count, families.data());
                for (std::uint32_t family = 0; family < family_count;
                    ++family) {
                    if ((families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT) ==
                        0) {
                        continue;
                    }
                    if (presentation_surface_ != VK_NULL_HANDLE) {
                        VkBool32 present_supported { };
                        if (vkGetPhysicalDeviceSurfaceSupportKHR(candidate,
                                family, presentation_surface_,
                                &present_supported) != VK_SUCCESS ||
                            present_supported == VK_FALSE) {
                            continue;
                        }
                    }
                    if (physical_device_ && !(families[family].queueFlags & VK_QUEUE_COMPUTE_BIT))
                        continue;
                    context_->flags = families[family].queueFlags;
                    physical_device_ = candidate;
                    hardware_accelerated_ = !cpu_device;
                    queue_family_ = family;
                    renderer_name_ = "iLEmu GLES 1.1 Vulkan (" +
                                     std::string { properties.deviceName } +
                                     ")";
                    if (context_->flags & VK_QUEUE_COMPUTE_BIT)
                        break;
                }
                // A compatible higher-priority device is sufficient. Avoid
                // initializing window-system support in unused ICDs.
                if (physical_device_ != VK_NULL_HANDLE)
                    break;
            }
            if (physical_device_ == VK_NULL_HANDLE) {
                throw std::runtime_error {
                    selection == GlesDeviceSelection::SoftwareOnly
                        ? "Vulkan exposes no CPU graphics queue; install a CPU "
                          "Vulkan ICD"
                        : "Vulkan exposes no compatible graphics/presentation "
                          "queue"
                };
            }
            VkFormatProperties color_properties { };
            vkGetPhysicalDeviceFormatProperties(
                physical_device_, color_format, &color_properties);
            if ((color_properties.optimalTilingFeatures &
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0) {
                presentation_filter_ = VK_FILTER_LINEAR;
            }
            for (const auto format :
                { VK_FORMAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT,
                    VK_FORMAT_D32_SFLOAT_S8_UINT }) {
                VkFormatProperties properties { };
                vkGetPhysicalDeviceFormatProperties(
                    physical_device_, format, &properties);
                if ((properties.optimalTilingFeatures &
                        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0) {
                    stencil_format_ = format;
                    break;
                }
            }
            if (stencil_format_ == VK_FORMAT_UNDEFINED) {
                throw std::runtime_error {
                    "Vulkan exposes no stencil attachment format"
                };
            }
            const auto choose_attachment = [this](std::initializer_list<VkFormat> formats) {
                for (const auto format : formats) {
                    VkImageFormatProperties properties { };
                    if (vkGetPhysicalDeviceImageFormatProperties(physical_device_,
                            format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                            depth24_required_usage, 0, &properties) != VK_SUCCESS)
                        continue;
                    VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT;
                    if (format == VK_FORMAT_S8_UINT || format == VK_FORMAT_D24_UNORM_S8_UINT ||
                        format == VK_FORMAT_D32_SFLOAT_S8_UINT)
                        aspects = stencil_aspect(format);
                    auto usage = depth24_required_usage;
                    constexpr auto readable = depth24_required_usage |
                        VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
                    VkImageFormatProperties readable_properties { };
                    if (vkGetPhysicalDeviceImageFormatProperties(physical_device_,
                            format, VK_IMAGE_TYPE_2D, VK_IMAGE_TILING_OPTIMAL,
                            readable, 0, &readable_properties) == VK_SUCCESS) {
                        usage = readable;
                        properties = readable_properties;
                    }
                    return DepthStencilFormat { format, usage, properties.maxExtent, aspects };
                }
                return DepthStencilFormat { };
            };
            depth24_format_ = choose_attachment({ VK_FORMAT_X8_D24_UNORM_PACK32,
                VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT, VK_FORMAT_D32_SFLOAT_S8_UINT });
            depth24_stencil8_format_ =
                choose_attachment({ VK_FORMAT_D24_UNORM_S8_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT });
            stencil8_format_ = choose_attachment({ VK_FORMAT_S8_UINT });
            if (!supports_stencil8())
                stencil8_format_ = depth24_stencil8_format_;
            for (const auto format :
                { VK_FORMAT_D32_SFLOAT_S8_UINT, VK_FORMAT_D24_UNORM_S8_UINT }) {
                VkFormatProperties properties { };
                vkGetPhysicalDeviceFormatProperties(
                    physical_device_, format, &properties);
                if ((properties.optimalTilingFeatures &
                        VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) != 0) {
                    depth_format_ = format;
                    break;
                }
            }
            if (depth_format_ == VK_FORMAT_UNDEFINED) {
                throw std::runtime_error {
                    "Vulkan exposes no depth attachment format"
                };
            }

            VkPhysicalDeviceProperties physical_properties { };
            vkGetPhysicalDeviceProperties(
                physical_device_, &physical_properties);
            // Older Adreno drivers can read the attachment's load value
            // after a same-subpass color write despite a by-region barrier.
            // Keep disjoint feedback draws together, but store and reload
            // the attachment before a fetch overlapping an earlier write.
            isolate_feedback_ = physical_properties.vendorID == 0x5143 &&
                physical_properties.apiVersion < VK_API_VERSION_1_2;
            atom_size_ = physical_properties.limits.nonCoherentAtomSize;
            const auto uniform_alignment = std::max<VkDeviceSize>(
                1, physical_properties.limits.minUniformBufferOffsetAlignment);
            uniform_stride_ =
                (sizeof(GpuFixedFunctionState) + uniform_alignment - 1U) &
                ~(uniform_alignment - 1U);
            vkGetPhysicalDeviceMemoryProperties(
                physical_device_, &memory_properties_);
            VkDeviceSize largest_device_local_heap { };
            for (std::uint32_t heap = 0;
                heap < memory_properties_.memoryHeapCount; ++heap) {
                const auto& properties = memory_properties_.memoryHeaps[heap];
                if ((properties.flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) != 0) {
                    largest_device_local_heap =
                        std::max(largest_device_local_heap, properties.size);
                }
            }
            if (largest_device_local_heap != 0) {
                const auto proportional = std::max<VkDeviceSize>(
                    largest_device_local_heap / 8U, 16U * mebibyte);
                texture_cache_budget_bytes_ = std::max<VkDeviceSize>(
                    1, std::min({ maximum_texture_cache_budget, proportional,
                           largest_device_local_heap / 2U }));
            }
            VkPhysicalDeviceFeatures supported_features { };
            vkGetPhysicalDeviceFeatures(physical_device_, &supported_features);
            auto& enabled_features = context_->features;
            enabled_features.vertexPipelineStoresAndAtomics =
                supported_features.vertexPipelineStoresAndAtomics;
            enabled_features.fragmentStoresAndAtomics =
                supported_features.fragmentStoresAndAtomics;
            enabled_features.robustBufferAccess =
                supported_features.robustBufferAccess;
            enabled_features.depthBiasClamp = supported_features.depthBiasClamp;
            enabled_features.shaderClipDistance =
                supported_features.shaderClipDistance;
            enabled_features.fillModeNonSolid =
                supported_features.fillModeNonSolid;
            enabled_features.samplerAnisotropy =
                supported_features.samplerAnisotropy;
            if (enabled_features.samplerAnisotropy) {
                maximum_sampler_anisotropy_ =
                    physical_properties.limits.maxSamplerAnisotropy;
            }
            constexpr float queue_priority = 1.0F;
            auto queue_info = make_vulkan_structure<VkDeviceQueueCreateInfo>(
                VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO);
            queue_info.queueFamilyIndex = queue_family_;
            queue_info.queueCount = 1;
            queue_info.pQueuePriorities = &queue_priority;
            auto device_info = make_vulkan_structure<VkDeviceCreateInfo>(
                VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO);
            device_info.pEnabledFeatures = &enabled_features;
            device_info.queueCreateInfoCount = 1;
            device_info.pQueueCreateInfos = &queue_info;
            std::vector<const char*> swapchain_extensions;
            if (presentation_surface_ != VK_NULL_HANDLE)
                swapchain_extensions.push_back(VK_KHR_SWAPCHAIN_EXTENSION_NAME);
            presentation_timing_.configure_device(instance_, physical_device_,
                presentation_surface_, swapchain_extensions, device_info);
#if defined(__ANDROID__)
            native_program_target_ = configure_android_program_target(
                physical_device_, application.apiVersion, swapchain_extensions);
#elif defined(__linux__)
            if (const auto device =
                    configure_fd_program_target(physical_device_,
                        application.apiVersion, swapchain_extensions)) {
                native_program_target_ = true;
                program_device_ = *device;
            }
#endif
            if (!swapchain_extensions.empty()) {
                device_info.enabledExtensionCount =
                    static_cast<std::uint32_t>(swapchain_extensions.size());
                device_info.ppEnabledExtensionNames =
                    swapchain_extensions.data();
            }
            require_success(vkCreateDevice(physical_device_, &device_info,
                                nullptr, &device_),
                "vkCreateDevice");
#if defined(__ANDROID__)
            get_semaphore_fd_ = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
                vkGetDeviceProcAddr(device_, "vkGetSemaphoreFdKHR"));
            import_semaphore_fd_ = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(
                vkGetDeviceProcAddr(device_, "vkImportSemaphoreFdKHR"));
            native_program_target_ = native_program_target_ &&
                get_semaphore_fd_ && import_semaphore_fd_;
#elif defined(__linux__)
            get_memory_fd_ = reinterpret_cast<PFN_vkGetMemoryFdKHR>(
                vkGetDeviceProcAddr(device_, "vkGetMemoryFdKHR"));
            get_semaphore_fd_ = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
                vkGetDeviceProcAddr(device_, "vkGetSemaphoreFdKHR"));
            native_program_target_ = native_program_target_ &&
                get_memory_fd_ && get_semaphore_fd_;
#endif
            presentation_timing_.set_device(device_);
            VmaAllocatorCreateInfo allocator_info { };
            allocator_info.physicalDevice = physical_device_;
            allocator_info.device = device_;
            allocator_info.instance = instance_;
            allocator_info.vulkanApiVersion = VK_API_VERSION_1_0;
            allocator_info.preferredLargeHeapBlockSize = color_image_block_bytes;
            require_success(
                vmaCreateAllocator(&allocator_info, &image_allocator_),
                "vmaCreateAllocator");
            create_color_image_pool();
            vkGetDeviceQueue(device_, queue_family_, 0, &queue_);
            auto host_sampler_info = make_vulkan_structure<VkSamplerCreateInfo>(
                VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
            host_sampler_info.magFilter = VK_FILTER_NEAREST;
            host_sampler_info.minFilter = VK_FILTER_NEAREST;
            host_sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            host_sampler_info.addressModeU =
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            host_sampler_info.addressModeV =
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            host_sampler_info.addressModeW =
                VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            host_sampler_info.maxAnisotropy = 1.0F;
            host_sampler_info.minLod = 0.0F;
            host_sampler_info.maxLod = 0.0F;
            require_success(vkCreateSampler(device_, &host_sampler_info,
                                nullptr, &host_clamp_sampler_),
                "vkCreateSampler(host clamp)");
            host_sampler_info.magFilter = host_sampler_info.minFilter = VK_FILTER_LINEAR;
            require_success(vkCreateSampler(device_, &host_sampler_info,
                                nullptr, &host_linear_sampler_), "vkCreateSampler(linear clamp)");
            host_sampler_info.magFilter = presentation_filter_;
            host_sampler_info.minFilter = presentation_filter_;
            require_success(vkCreateSampler(device_, &host_sampler_info,
                                nullptr, &panel_sampler_),
                "vkCreateSampler(panel)");
            if (presentation_surface_ != VK_NULL_HANDLE)
                static_cast<void>(create_presentation_swapchain());

            const auto cache_data = read_pipeline_cache(pipeline_cache_path_);
            auto pipeline_cache_info =
                make_vulkan_structure<VkPipelineCacheCreateInfo>(
                    VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO);
            pipeline_cache_info.initialDataSize = cache_data.size();
            pipeline_cache_info.pInitialData =
                cache_data.empty() ? nullptr : cache_data.data();
            auto cache_result = vkCreatePipelineCache(
                device_, &pipeline_cache_info, nullptr, &pipeline_cache_);
            if (cache_result != VK_SUCCESS && !cache_data.empty()) {
                pipeline_cache_info.initialDataSize = 0;
                pipeline_cache_info.pInitialData = nullptr;
                cache_result = vkCreatePipelineCache(
                    device_, &pipeline_cache_info, nullptr, &pipeline_cache_);
            }
            require_success(cache_result, "vkCreatePipelineCache");

            auto command_pool_info =
                make_vulkan_structure<VkCommandPoolCreateInfo>(
                    VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
            command_pool_info.flags =
                VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
            command_pool_info.queueFamilyIndex = queue_family_;
            require_success(vkCreateCommandPool(device_, &command_pool_info,
                                nullptr, &command_pool_),
                "vkCreateCommandPool");
            auto command_info =
                make_vulkan_structure<VkCommandBufferAllocateInfo>(
                    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
            command_info.commandPool = command_pool_;
            command_info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            command_info.commandBufferCount =
                static_cast<std::uint32_t>(command_ring_size);
            std::array<VkCommandBuffer, command_ring_size> command_buffers { };
            require_success(vkAllocateCommandBuffers(
                                device_, &command_info, command_buffers.data()),
                "vkAllocateCommandBuffers");
            auto semaphore_info = make_vulkan_structure<VkSemaphoreCreateInfo>(
                VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
            for (std::size_t index = 0; index < command_slots_.size();
                ++index) {
                auto& slot = command_slots_[index];
                slot.command = command_buffers[index];
                slot.fence =
                    std::make_shared<VulkanSubmissionFence>(device_);
                require_success(vkCreateSemaphore(device_, &semaphore_info,
                                    nullptr, &slot.image_available),
                    "vkCreateSemaphore(image available)");
            }

            VkAttachmentDescription attachment { };
            attachment.format = color_format;
            attachment.samples = VK_SAMPLE_COUNT_1_BIT;
            attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            attachment.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            attachment.finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            VkAttachmentReference color_reference { 0,
                VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
            VkSubpassDescription subpass { };
            subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
            subpass.colorAttachmentCount = 1;
            subpass.pColorAttachments = &color_reference;
            VkSubpassDependency dependency { };
            dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
            dependency.dstSubpass = 0;
            dependency.srcStageMask =
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dependency.dstStageMask =
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
            dependency.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            auto render_pass_info =
                make_vulkan_structure<VkRenderPassCreateInfo>(
                    VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
            render_pass_info.attachmentCount = 1U;
            render_pass_info.pAttachments = &attachment;
            render_pass_info.subpassCount = 1;
            render_pass_info.pSubpasses = &subpass;
            render_pass_info.dependencyCount = 1;
            render_pass_info.pDependencies = &dependency;
            // Keep the color attachment tile-local across ordinary draws and
            // framebuffer fetches. The pass still begins and ends in the
            // color layout expected by uploads, sampling and presentation.
            const VkAttachmentReference feedback { 0, VK_IMAGE_LAYOUT_GENERAL };
            auto color_pass = subpass;
            color_pass.pColorAttachments = &feedback;
            color_pass.inputAttachmentCount = 1;
            color_pass.pInputAttachments = &feedback;
            auto incoming = dependency;
            incoming.dstStageMask |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            incoming.dstAccessMask |= VK_ACCESS_INPUT_ATTACHMENT_READ_BIT;
            const VkSubpassDependency between_draws { 0, 0,
                VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT };
            const std::array dependencies { incoming, between_draws };
            auto color_info = render_pass_info;
            color_info.pSubpasses = &color_pass;
            color_info.dependencyCount = static_cast<std::uint32_t>(dependencies.size());
            color_info.pDependencies = dependencies.data();
            require_success(vkCreateRenderPass(device_, &color_info,
                                nullptr, &render_pass_),
                "vkCreateRenderPass");
            // Load/store operations don't affect render pass compatibility.
            // Share the framebuffer, pipelines, layouts and feedback dependencies.
            auto clear_attachment = attachment;
            clear_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            color_info.pAttachments = &clear_attachment;
            require_success(vkCreateRenderPass(device_, &color_info,
                                nullptr, &clear_render_pass_),
                "vkCreateRenderPass(clear)");

            std::array<VkAttachmentDescription, 2> stencil_attachments { };
            stencil_attachments[0] = attachment;
            auto& stencil_attachment = stencil_attachments[1];
            stencil_attachment.format = stencil_format_;
            stencil_attachment.samples = VK_SAMPLE_COUNT_1_BIT;
            stencil_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            stencil_attachment.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            stencil_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            stencil_attachment.stencilStoreOp =
                VK_ATTACHMENT_STORE_OP_DONT_CARE;
            stencil_attachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
            stencil_attachment.finalLayout =
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            VkAttachmentReference stencil_reference { 1,
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
            subpass.pDepthStencilAttachment = &stencil_reference;
            dependency.srcStageMask |=
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            dependency.dstStageMask |=
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
            dependency.srcAccessMask |=
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            dependency.dstAccessMask |=
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
            render_pass_info.attachmentCount =
                static_cast<std::uint32_t>(stencil_attachments.size());
            render_pass_info.pAttachments = stencil_attachments.data();
            require_success(vkCreateRenderPass(device_, &render_pass_info,
                                nullptr, &stencil_render_pass_),
                "vkCreateRenderPass(stencil)");

            auto depth_attachments = stencil_attachments;
            auto& depth_attachment = depth_attachments[1];
            depth_attachment.format = depth_format_;
            depth_attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth_attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
            depth_attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth_attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            depth_attachment.initialLayout =
                VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
            dependency.srcStageMask |=
                VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT;
            render_pass_info.pAttachments = depth_attachments.data();
            require_success(vkCreateRenderPass(device_, &render_pass_info,
                                nullptr, &depth_render_pass_),
                "vkCreateRenderPass(depth)");

            std::array<VkDescriptorSetLayoutBinding,
                2 + gles_abi::texture_unit_count>
                bindings { };
            bindings[0].binding = 0;
            bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            bindings[0].descriptorCount = 1;
            bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            for (std::uint32_t binding = 1; binding < bindings.size();
                ++binding) {
                bindings[binding].binding = binding;
                bindings[binding].descriptorType =
                    VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                bindings[binding].descriptorCount = 1;
                bindings[binding].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
            }
            bindings.back().descriptorType = VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
            auto descriptor_layout_info =
                make_vulkan_structure<VkDescriptorSetLayoutCreateInfo>(
                    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
            descriptor_layout_info.bindingCount =
                static_cast<std::uint32_t>(bindings.size());
            descriptor_layout_info.pBindings = bindings.data();
            require_success(
                vkCreateDescriptorSetLayout(device_, &descriptor_layout_info,
                    nullptr, &descriptor_layout_),
                "vkCreateDescriptorSetLayout");
            auto pipeline_layout_info =
                make_vulkan_structure<VkPipelineLayoutCreateInfo>(
                    VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
            constexpr VkPushConstantRange copy_bounds {
                VK_SHADER_STAGE_FRAGMENT_BIT, 0, 4 * sizeof(float)
            };
            pipeline_layout_info.pushConstantRangeCount = 1;
            pipeline_layout_info.pPushConstantRanges = &copy_bounds;
            pipeline_layout_info.setLayoutCount = 1;
            pipeline_layout_info.pSetLayouts = &descriptor_layout_;
            require_success(
                vkCreatePipelineLayout(
                    device_, &pipeline_layout_info, nullptr, &pipeline_layout_),
                "vkCreatePipelineLayout");

            std::array<VkDescriptorPoolSize, 3> pool_sizes { };
            pool_sizes[0] = { VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC,
                static_cast<std::uint32_t>(
                    sets_per_slot * command_ring_size) };
            pool_sizes[1] = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                static_cast<std::uint32_t>(sets_per_slot *
                                           command_ring_size *
                                           gles_abi::texture_unit_count) };
            pool_sizes[2] = { VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT,
                static_cast<std::uint32_t>(sets_per_slot * command_ring_size) };
            auto descriptor_pool_info =
                make_vulkan_structure<VkDescriptorPoolCreateInfo>(
                    VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
            descriptor_pool_info.maxSets = static_cast<std::uint32_t>(
                sets_per_slot * command_ring_size);
            descriptor_pool_info.poolSizeCount =
                static_cast<std::uint32_t>(pool_sizes.size());
            descriptor_pool_info.pPoolSizes = pool_sizes.data();
            require_success(
                vkCreateDescriptorPool(
                    device_, &descriptor_pool_info, nullptr, &descriptor_pool_),
                "vkCreateDescriptorPool");
            auto descriptor_info =
                make_vulkan_structure<VkDescriptorSetAllocateInfo>(
                    VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
            descriptor_info.descriptorPool = descriptor_pool_;
            std::array<VkDescriptorSetLayout,
                sets_per_slot * command_ring_size>
                layouts;
            layouts.fill(descriptor_layout_);
            descriptor_info.descriptorSetCount =
                static_cast<std::uint32_t>(layouts.size());
            descriptor_info.pSetLayouts = layouts.data();
            std::array<VkDescriptorSet, sets_per_slot * command_ring_size>
                descriptors { };
            require_success(vkAllocateDescriptorSets(
                                device_, &descriptor_info, descriptors.data()),
                "vkAllocateDescriptorSets");
            for (std::size_t index = 0; index < command_slots_.size();
                ++index) {
                std::copy_n(
                    descriptors.begin() + static_cast<std::ptrdiff_t>(
                                              index * sets_per_slot),
                    sets_per_slot,
                    command_slots_[index].descriptors.begin());
            }

            initialize_descriptors();
            vertex_shader_ = create_shader_module(vertex_shader_code);
            fragment_shader_ = create_shader_module(fragment_shader_code);
            fetch_shader_ = create_shader_module(fetch_shader_code);
            copy_shader_ = create_shader_module(copy_shader_code);
        } catch (...) {
            destroy();
            throw;
        }
    }

    VulkanGlesRenderer::~VulkanGlesRenderer() { destroy(); }

    bool VulkanGlesRenderer::create_presentation_swapchain()
    {
        if (device_ == VK_NULL_HANDLE ||
            presentation_surface_ == VK_NULL_HANDLE) {
            return false;
        }
        VkSurfaceCapabilitiesKHR capabilities { };
        if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_,
                presentation_surface_, &capabilities) != VK_SUCCESS ||
            (capabilities.supportedUsageFlags &
                VK_IMAGE_USAGE_TRANSFER_DST_BIT) == 0) {
            return false;
        }
        std::uint32_t format_count { };
        if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_,
                presentation_surface_, &format_count, nullptr) != VK_SUCCESS ||
            format_count == 0) {
            return false;
        }
        std::vector<VkSurfaceFormatKHR> formats(format_count);
        if (vkGetPhysicalDeviceSurfaceFormatsKHR(physical_device_,
                presentation_surface_, &format_count,
                formats.data()) != VK_SUCCESS) {
            return false;
        }
        auto selected = formats.front();
        if (const auto preferred = std::find_if(formats.begin(), formats.end(),
                [](const auto& format) {
                    return format.format == color_format &&
                           format.colorSpace ==
                               VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
                });
            preferred != formats.end()) {
            selected = *preferred;
        }

        VkExtent2D extent = capabilities.currentExtent;
        if (extent.width == std::numeric_limits<std::uint32_t>::max()) {
            const auto requested =
                presenter_.drawable_size
                    ? presenter_.drawable_size()
                    : std::pair<std::uint32_t, std::uint32_t> { 1, 1 };
            extent.width = std::clamp(std::max(1U, requested.first),
                capabilities.minImageExtent.width,
                capabilities.maxImageExtent.width);
            extent.height = std::clamp(std::max(1U, requested.second),
                capabilities.minImageExtent.height,
                capabilities.maxImageExtent.height);
        }
#if defined(__ANDROID__)
        // Keep one image available while FIFO presents the previous pair.
        auto image_count = std::max(capabilities.minImageCount, 3U);
#else
        auto image_count = capabilities.minImageCount + 1U;
#endif
        if (capabilities.maxImageCount != 0)
            image_count = std::min(image_count, capabilities.maxImageCount);
        VkCompositeAlphaFlagBitsKHR composite_alpha =
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
        constexpr std::array composite_candidates {
            VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
            VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR,
            VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR
        };
        for (const auto candidate : composite_candidates) {
            if ((capabilities.supportedCompositeAlpha &
                 static_cast<VkCompositeAlphaFlagsKHR>(candidate)) != 0) {
                composite_alpha = candidate;
                break;
            }
        }

        auto info = make_vulkan_structure<VkSwapchainCreateInfoKHR>(
            VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR);
        info.surface = presentation_surface_;
        info.minImageCount = image_count;
        info.imageFormat = selected.format;
        info.imageColorSpace = selected.colorSpace;
        info.imageExtent = extent;
        info.imageArrayLayers = 1;
        info.imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        VkFormatProperties properties { };
        vkGetPhysicalDeviceFormatProperties(physical_device_, selected.format, &properties);
        const bool panel_draw =
            (capabilities.supportedUsageFlags & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) &&
            (properties.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT);
        if (panel_draw)
            info.imageUsage |= VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
        info.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
        info.preTransform = capabilities.currentTransform;
#if defined(__ANDROID__)
        // Both the panel draw and the blit use SurfaceView coordinates. We
        // have not pre-rotated the pixels into the physical display basis.
        if (capabilities.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR)
            info.preTransform = VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR;
#endif
        info.compositeAlpha = composite_alpha;
        // Coalesce live frames in SDL before submission. FIFO preserves
        // lifecycle and panel transitions already accepted by the driver.
        info.presentMode = VK_PRESENT_MODE_FIFO_KHR;
#if !defined(__ANDROID__)
        // Prefer the newest completed frame on desktop compositors. Keep
        // the same bounded acquire deadline and FIFO fallback on query failure.
        std::uint32_t mode_count {};
        if (vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_,
                presentation_surface_, &mode_count, nullptr) == VK_SUCCESS && mode_count) {
            std::vector<VkPresentModeKHR> modes(mode_count);
            if (vkGetPhysicalDeviceSurfacePresentModesKHR(physical_device_,
                    presentation_surface_, &mode_count, modes.data()) == VK_SUCCESS) {
                modes.resize(mode_count);
                if (std::ranges::find(modes, VK_PRESENT_MODE_MAILBOX_KHR) != modes.end())
                    info.presentMode = VK_PRESENT_MODE_MAILBOX_KHR;
            }
        }
#endif
        info.clipped = VK_TRUE;
        info.oldSwapchain = presentation_swapchain_;
        info.flags =
            presentation_timing_.swapchain_flags(presentation_surface_);
        struct PendingSwapchain {
            VkDevice device;
            VkSwapchainKHR handle { };
            std::vector<VkSemaphore> semaphores { };

            ~PendingSwapchain()
            {
                for (const auto semaphore : semaphores)
                    vkDestroySemaphore(device, semaphore, nullptr);
                if (handle)
                    vkDestroySwapchainKHR(device, handle, nullptr);
            }
        } pending { device_ };
        VkSwapchainKHR swapchain { };
        const auto create_result =
            vkCreateSwapchainKHR(device_, &info, nullptr, &swapchain);
        if (create_result == VK_SUCCESS)
            pending.handle = swapchain;
        // Passing oldSwapchain retires it even when creation fails. All
        // replacement callers have already waited for outstanding GPU work.
        destroy_presentation_swapchain();
        if (create_result != VK_SUCCESS)
            return false;

        std::uint32_t swapchain_image_count { };
        if (vkGetSwapchainImagesKHR(device_, swapchain, &swapchain_image_count,
                nullptr) != VK_SUCCESS ||
            swapchain_image_count == 0)
            return false;
        std::vector<VkImage> images(swapchain_image_count);
        if (vkGetSwapchainImagesKHR(device_, swapchain, &swapchain_image_count,
                images.data()) != VK_SUCCESS)
            return false;
        images.resize(swapchain_image_count);
        std::vector<VkImageLayout> layouts(
            swapchain_image_count, VK_IMAGE_LAYOUT_UNDEFINED);
        pending.semaphores.reserve(swapchain_image_count);
        auto semaphore_info = make_vulkan_structure<VkSemaphoreCreateInfo>(
            VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
        for (std::uint32_t i = 0; i < swapchain_image_count; ++i) {
            VkSemaphore semaphore { };
            if (vkCreateSemaphore(device_, &semaphore_info, nullptr,
                    &semaphore) != VK_SUCCESS)
                return false;
            pending.semaphores.push_back(semaphore);
        }
        presentation_swapchain_ = std::exchange(pending.handle, VK_NULL_HANDLE);
        presentation_format_ = selected.format;
        presentation_extent_ = extent;
        presentation_images_ = std::move(images);
        presentation_render_finished_.swap(pending.semaphores);
        presentation_layouts_ = std::move(layouts);
        try {
            presentation_timing_.attach(presentation_swapchain_, info.flags);
            require_success(vkCreateSemaphore(device_, &semaphore_info, nullptr,
                                &acquire_semaphore_), "vkCreateSemaphore(acquire)");
            if (panel_draw)
                create_panel_pass();
        } catch (...) {
            destroy_presentation_swapchain();
            throw;
        }
        if (renderer_name_.find("present-mode=") == std::string::npos) {
            renderer_name_ += info.presentMode == VK_PRESENT_MODE_MAILBOX_KHR
                ? "; present-mode=mailbox" : "; present-mode=fifo";
#if defined(__ANDROID__)
            renderer_name_ += "; swapchain-min=" +
                std::to_string(capabilities.minImageCount) + " max=" +
                std::to_string(capabilities.maxImageCount) + " requested=" +
                std::to_string(image_count) + " actual=" +
                std::to_string(swapchain_image_count);
#endif
        }
        return true;
    }

    bool VulkanGlesRenderer::recreate_presentation_surface()
    {
        if (!presenter_.create_surface || instance_ == VK_NULL_HANDLE ||
            device_ == VK_NULL_HANDLE) {
            return false;
        }
        require_success(wait_device_idle(), "vkDeviceWaitIdle");
        destroy_presentation_swapchain();
        if (presentation_surface_ != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance_, presentation_surface_, nullptr);
            presentation_surface_ = VK_NULL_HANDLE;
        }
        presentation_surface_ =
            reinterpret_cast<VkSurfaceKHR>(presenter_.create_surface(
                reinterpret_cast<std::uintptr_t>(instance_)));
        return presentation_surface_ != VK_NULL_HANDLE &&
               create_presentation_swapchain();
    }

    void VulkanGlesRenderer::checkpoint_pipeline_cache(
        std::unique_lock<std::mutex>* recording) noexcept
    {
        // Pipelines are append-only until destruction. Remember the snapshot
        // count, since guest recording may compile more during the write.
        const auto count = pipelines_.size();
        if (count == checkpointed_pipelines_ || !pipeline_cache_ ||
            pipeline_cache_path_.empty())
            return;
        bool saved = false;
        try {
            std::size_t size { };
            if (vkGetPipelineCacheData(device_, pipeline_cache_, &size,
                    nullptr) != VK_SUCCESS ||
                size == 0 || size > maximum_pipeline_cache_bytes)
                return;
            std::vector<std::byte> data(size);
            if (vkGetPipelineCacheData(device_, pipeline_cache_, &size,
                    data.data()) != VK_SUCCESS)
                return;
            data.resize(size);
            // present_mutex_ serializes warmup checkpoints through rename.
            if (recording)
                recording->unlock();
            saved = write_pipeline_cache(pipeline_cache_path_, data);
        } catch (...) {
            // Persistence is optional, including on low-memory teardown.
        }
        if (recording && !recording->owns_lock())
            recording->lock();
        if (saved)
            checkpointed_pipelines_ = count;
    }

    void VulkanGlesRenderer::create_panel_pass()
    {
        VkAttachmentDescription color { };
        color.format = presentation_format_;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        color.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        VkAttachmentReference ref { 0,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL };
        VkSubpassDescription subpass { };
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1;
        subpass.pColorAttachments = &ref;
        VkSubpassDependency dependency { };
        dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
        dependency.dstSubpass = 0;
        dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                   VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        auto pass = make_vulkan_structure<VkRenderPassCreateInfo>(
            VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        pass.attachmentCount = 1;
        pass.pAttachments = &color;
        pass.subpassCount = 1;
        pass.pSubpasses = &subpass;
        pass.dependencyCount = 1;
        pass.pDependencies = &dependency;
        require_success(
            vkCreateRenderPass(device_, &pass, nullptr, &panel_pass_),
            "vkCreateRenderPass(panel)");
        panel_views_.resize(presentation_images_.size());
        panel_framebuffers_.resize(presentation_images_.size());
        for (std::size_t i = 0; i < presentation_images_.size(); ++i) {
            auto view = make_vulkan_structure<VkImageViewCreateInfo>(
                VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
            view.image = presentation_images_[i];
            view.viewType = VK_IMAGE_VIEW_TYPE_2D;
            view.format = presentation_format_;
            view.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            require_success(
                vkCreateImageView(device_, &view, nullptr, &panel_views_[i]),
                "vkCreateImageView(panel)");
            auto fb = make_vulkan_structure<VkFramebufferCreateInfo>(
                VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
            fb.renderPass = panel_pass_;
            fb.attachmentCount = 1;
            fb.pAttachments = &panel_views_[i];
            fb.width = presentation_extent_.width;
            fb.height = presentation_extent_.height;
            fb.layers = 1;
            require_success(vkCreateFramebuffer(
                                device_, &fb, nullptr, &panel_framebuffers_[i]),
                "vkCreateFramebuffer(panel)");
        }
    }

    void VulkanGlesRenderer::destroy_presentation_swapchain() noexcept
    {
        presentation_timing_.detach();
        for (auto fb : panel_framebuffers_)
            vkDestroyFramebuffer(device_, fb, nullptr);
        panel_framebuffers_.clear();
        for (auto view : panel_views_)
            vkDestroyImageView(device_, view, nullptr);
        panel_views_.clear();
        if (panel_pass_)
            vkDestroyRenderPass(device_, panel_pass_, nullptr);
        panel_pass_ = VK_NULL_HANDLE;
        if (acquire_semaphore_)
            vkDestroySemaphore(device_, acquire_semaphore_, nullptr);
        acquire_semaphore_ = VK_NULL_HANDLE;
        if (device_ != VK_NULL_HANDLE) {
            for (const auto semaphore : presentation_render_finished_) {
                if (semaphore != VK_NULL_HANDLE)
                    vkDestroySemaphore(device_, semaphore, nullptr);
            }
        }
        presentation_render_finished_.clear();
        presentation_images_.clear();
        presentation_layouts_.clear();
        presentation_extent_ = { };
        presentation_format_ = VK_FORMAT_UNDEFINED;
        if (device_ != VK_NULL_HANDLE &&
            presentation_swapchain_ != VK_NULL_HANDLE) {
            vkDestroySwapchainKHR(device_, presentation_swapchain_, nullptr);
        }
        presentation_swapchain_ = VK_NULL_HANDLE;
    }

    void VulkanGlesRenderer::destroy() noexcept
    {
        std::lock_guard lifetime { context_->surface_mutex };
        context_->surfaces = nullptr;
        if (device_ != VK_NULL_HANDLE) {
            wait_device_idle();
            retired_depth_.clear();
            readbacks_.clear();
            readback_download_ = { };
            readback_bytes_ = 0;
            readback_source_bytes_ = 0;
            for (auto& owner : retired_resources_)
                for (auto& [key, target] : owner->targets) {
                    static_cast<void>(key);
                    destroy_target_framebuffers(target);
                }
            retired_resources_.clear();
            // Construction failure and final destruction have exclusive
            // ownership without holding the recording mutex.
            checkpoint_pipeline_cache();
            destroy_presentation_swapchain();
            for (auto& [key, target] : targets_) {
                static_cast<void>(key);
                destroy_target_framebuffers(target);
            }
            targets_.clear();
            for (auto& [dimensions, pooled] : target_pool_) {
                static_cast<void>(dimensions);
                destroy_target_framebuffers(pooled.target);
            }
            target_pool_.clear();
            target_pool_bytes_ = 0;
            depth_targets_.clear();
            white_image_.reset();
            retired_images_.clear();
            texture_cache_.clear();
            texture_cache_bytes_ = 0;
            for (auto& slot : command_slots_)
                slot.depth_stencil_allocations.clear();
            if (color_image_pool_ != nullptr) {
                vmaDestroyPool(image_allocator_, color_image_pool_);
                color_image_pool_ = nullptr;
            }
            for (auto& slot : command_slots_) {
                slot.staging = { };
                slot.depth_stencil_readback = { };
#if defined(__ANDROID__) || defined(__linux__)
                slot.program_targets.clear();
#endif
                slot.vertex = { };
                slot.uniform = { };
                slot.in_flight = false;
            }
            render_pass_target_.reset();
            for (const auto& [key, value] : pipelines_) {
                static_cast<void>(key);
                vkDestroyPipeline(device_, value, nullptr);
            }
            pipelines_.clear();
            for (const auto& [state, sampler] : texture_samplers_) {
                static_cast<void>(state);
                vkDestroySampler(device_, sampler, nullptr);
            }
            texture_samplers_.clear();
            if (copy_shader_ != VK_NULL_HANDLE)
                vkDestroyShaderModule(device_, copy_shader_, nullptr);
            if (fetch_shader_ != VK_NULL_HANDLE)
                vkDestroyShaderModule(device_, fetch_shader_, nullptr);
            if (fragment_shader_ != VK_NULL_HANDLE) {
                vkDestroyShaderModule(device_, fragment_shader_, nullptr);
            }
            if (vertex_shader_ != VK_NULL_HANDLE) {
                vkDestroyShaderModule(device_, vertex_shader_, nullptr);
            }
            if (descriptor_pool_ != VK_NULL_HANDLE) {
                vkDestroyDescriptorPool(device_, descriptor_pool_, nullptr);
            }
            if (panel_sampler_ != VK_NULL_HANDLE)
                vkDestroySampler(device_, panel_sampler_, nullptr);
            if (host_linear_sampler_)
                vkDestroySampler(device_, std::exchange(host_linear_sampler_, VK_NULL_HANDLE), nullptr);
            if (host_clamp_sampler_ != VK_NULL_HANDLE) {
                vkDestroySampler(device_, host_clamp_sampler_, nullptr);
                host_clamp_sampler_ = VK_NULL_HANDLE;
            }
            if (pipeline_layout_ != VK_NULL_HANDLE) {
                vkDestroyPipelineLayout(device_, pipeline_layout_, nullptr);
            }
            if (descriptor_layout_ != VK_NULL_HANDLE) {
                vkDestroyDescriptorSetLayout(
                    device_, descriptor_layout_, nullptr);
            }
            if (render_pass_ != VK_NULL_HANDLE) {
                vkDestroyRenderPass(device_, render_pass_, nullptr);
            }
            if (clear_render_pass_ != VK_NULL_HANDLE) {
                vkDestroyRenderPass(device_, clear_render_pass_, nullptr);
            }
            if (stencil_render_pass_ != VK_NULL_HANDLE) {
                vkDestroyRenderPass(device_, stencil_render_pass_, nullptr);
            }
            if (depth_render_pass_ != VK_NULL_HANDLE) {
                vkDestroyRenderPass(device_, depth_render_pass_, nullptr);
            }
            if (pipeline_cache_ != VK_NULL_HANDLE) {
                vkDestroyPipelineCache(device_, pipeline_cache_, nullptr);
                pipeline_cache_ = VK_NULL_HANDLE;
            }
            for (auto& slot : command_slots_) {
#if defined(__ANDROID__)
                if (slot.program_target_ready != VK_NULL_HANDLE)
                    vkDestroySemaphore(
                        device_, slot.program_target_ready, nullptr);
                for (auto semaphore : slot.program_target_written)
                    vkDestroySemaphore(device_, semaphore, nullptr);
#endif
                if (slot.image_available != VK_NULL_HANDLE) {
                    vkDestroySemaphore(device_, slot.image_available, nullptr);
                    slot.image_available = VK_NULL_HANDLE;
                }
                slot.fence.reset();
            }
            last_submission_.reset();
            if (command_pool_ != VK_NULL_HANDLE) {
                vkDestroyCommandPool(device_, command_pool_, nullptr);
            }
#if defined(__ANDROID__)
            get_semaphore_fd_ = nullptr;
            import_semaphore_fd_ = nullptr;
            forget_android_program_target_device(device_);
#endif
#if defined(__ANDROID__) || defined(__linux__)
            program_pool_ = {};
            sample_pool_ = {};
#endif
        }
        if (instance_ && presentation_surface_) {
            vkDestroySurfaceKHR(instance_, presentation_surface_, nullptr);
            presentation_surface_ = VK_NULL_HANDLE;
        }
        // Metal resources may still retain the device and allocator.
    }

    std::uint32_t VulkanGlesRenderer::find_memory_type(std::uint32_t candidates,
        VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) const
    {
        std::optional<std::uint32_t> fallback;
        for (std::uint32_t index = 0;
            index < memory_properties_.memoryTypeCount; ++index) {
            if ((candidates & (1U << index)) == 0)
                continue;
            const auto flags =
                memory_properties_.memoryTypes[index].propertyFlags;
            if ((flags & required) != required)
                continue;
            if ((flags & preferred) == preferred)
                return index;
            if (!fallback)
                fallback = index;
        }
        if (fallback)
            return *fallback;
        throw std::runtime_error { "Vulkan has no compatible memory type" };
    }

    VulkanGlesRenderer::Buffer VulkanGlesRenderer::create_buffer(
        VkDeviceSize size, VkBufferUsageFlags usage,
        VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred) const
    {
        Buffer result;
        result.device = device_;
        result.size = size;
        auto buffer_info = make_vulkan_structure<VkBufferCreateInfo>(
            VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
        buffer_info.size = size;
        buffer_info.usage = usage;
        buffer_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        require_success(
            vkCreateBuffer(device_, &buffer_info, nullptr, &result.buffer),
            "vkCreateBuffer");
        VkMemoryRequirements requirements { };
        vkGetBufferMemoryRequirements(device_, result.buffer, &requirements);
        const auto memory_type =
            find_memory_type(requirements.memoryTypeBits, required, preferred);
        result.coherent =
            (memory_properties_.memoryTypes[memory_type].propertyFlags &
                VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
        auto allocation = make_vulkan_structure<VkMemoryAllocateInfo>(
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO);
        result.allocation_size = requirements.size;
        allocation.allocationSize = requirements.size;
        allocation.memoryTypeIndex = memory_type;
        require_success(
            vkAllocateMemory(device_, &allocation, nullptr, &result.memory),
            "vkAllocateMemory(buffer)");
        require_success(
            vkBindBufferMemory(device_, result.buffer, result.memory, 0),
            "vkBindBufferMemory");
        require_success(vkMapMemory(device_, result.memory, 0, VK_WHOLE_SIZE, 0,
                            &result.mapped),
            "vkMapMemory(buffer)");
        return result;
    }

    void VulkanGlesRenderer::create_color_image_pool()
    {
        auto image_info = make_vulkan_structure<VkImageCreateInfo>(
            VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        image_info.imageType = VK_IMAGE_TYPE_2D;
        image_info.format = color_format;
        image_info.extent = { 1U, 1U, 1U };
        image_info.mipLevels = 1U;
        image_info.arrayLayers = 1U;
        image_info.samples = VK_SAMPLE_COUNT_1_BIT;
        image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
        image_info.usage =
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VmaAllocationCreateInfo allocation_info { };
        allocation_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        allocation_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        std::uint32_t memory_type { };
        if (vmaFindMemoryTypeIndexForImageInfo(image_allocator_, &image_info,
                &allocation_info, &memory_type) != VK_SUCCESS) {
            return;
        }

        VmaPoolCreateInfo pool_info { };
        pool_info.memoryTypeIndex = memory_type;
        pool_info.blockSize = color_image_block_bytes;
        pool_info.minBlockCount = minimum_color_blocks;
        static_cast<void>(
            vmaCreatePool(image_allocator_, &pool_info, &color_image_pool_));
    }

    VulkanGlesRenderer::Image VulkanGlesRenderer::create_image(
        std::uint32_t width, std::uint32_t height, VkImageUsageFlags usage,
        bool sampled, bool rectangle, VkFormat format,
        VkImageAspectFlags aspect, std::uint32_t mip_levels) const
    {
        Image result;
        result.allocator = image_allocator_;
        result.device = device_;
        result.width = width;
        result.height = height;
        result.rectangle = rectangle;
        result.mip_levels = mip_levels;
        auto image_info = make_vulkan_structure<VkImageCreateInfo>(
            VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
        image_info.imageType = VK_IMAGE_TYPE_2D;
        image_info.format = format;
        // Shared BGRA targets may also be viewed as sRGB by Metal.
        if (format == color_format && (usage & VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT))
            image_info.flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        image_info.extent = { width, height, 1 };
        image_info.mipLevels = mip_levels;
        image_info.arrayLayers = 1;
        image_info.samples = VK_SAMPLE_COUNT_1_BIT;
        image_info.tiling = VK_IMAGE_TILING_OPTIMAL;
        image_info.usage = usage;
        image_info.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        image_info.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        VmaAllocationCreateInfo allocation_info { };
        allocation_info.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        allocation_info.requiredFlags = VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;
        if (format == color_format)
            allocation_info.pool = color_image_pool_;
        VmaAllocationInfo allocated { };
        auto status = vmaCreateImage(image_allocator_, &image_info, &allocation_info,
            &result.image, &result.allocation, &allocated);
        // Fixed-size VMA pools cannot service images larger than one block.
        if (status == VK_ERROR_OUT_OF_DEVICE_MEMORY && allocation_info.pool) {
            allocation_info.pool = nullptr;
            status = vmaCreateImage(image_allocator_, &image_info, &allocation_info,
                &result.image, &result.allocation, &allocated);
        }
        require_success(status, "vmaCreateImage");
        result.allocation_size = allocated.size;

        auto view_info = make_vulkan_structure<VkImageViewCreateInfo>(
            VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
        view_info.image = result.image;
        view_info.viewType = VK_IMAGE_VIEW_TYPE_2D;
        view_info.format = format;
        view_info.components = { VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY, VK_COMPONENT_SWIZZLE_IDENTITY,
            VK_COMPONENT_SWIZZLE_IDENTITY };
        view_info.subresourceRange.aspectMask = aspect;
        view_info.subresourceRange.levelCount = mip_levels;
        view_info.subresourceRange.layerCount = 1;
        require_success(
            vkCreateImageView(device_, &view_info, nullptr, &result.view),
            "vkCreateImageView");

        if (sampled) {
            auto sampler_info = make_vulkan_structure<VkSamplerCreateInfo>(
                VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
            sampler_info.magFilter = VK_FILTER_NEAREST;
            sampler_info.minFilter = VK_FILTER_NEAREST;
            sampler_info.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
            sampler_info.addressModeU =
                rectangle ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                          : VK_SAMPLER_ADDRESS_MODE_REPEAT;
            sampler_info.addressModeV = sampler_info.addressModeU;
            sampler_info.addressModeW = sampler_info.addressModeU;
            sampler_info.maxAnisotropy = 1.0F;
            sampler_info.minLod = 0.0F;
            sampler_info.maxLod = 0.0F;
            require_success(vkCreateSampler(device_, &sampler_info, nullptr,
                                &result.sampler),
                "vkCreateSampler");
        }
        result.incarnation = ++image_sequence_;
        result.allocation_owner = std::make_shared<VulkanImageAllocation>(
            result.allocator, result.allocation, result.device, result.image,
            result.view, result.sampler);
        return result;
    }

    VkSampler VulkanGlesRenderer::texture_sampler(const GlesSamplerState& state)
    {
        if (const auto found = texture_samplers_.find(state);
            found != texture_samplers_.end())
            return found->second;
        const auto wrap = [](std::uint32_t mode) {
            if (mode == gles_abi::clamp_to_edge)
                return VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
            if (mode == gles_abi::mirrored_repeat)
                return VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
            return VK_SAMPLER_ADDRESS_MODE_REPEAT;
        };
        auto info = make_vulkan_structure<VkSamplerCreateInfo>(
            VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        info.minFilter = GlesSamplerState::linear_filter(state.min_filter)
                             ? VK_FILTER_LINEAR
                             : VK_FILTER_NEAREST;
        info.magFilter = GlesSamplerState::linear_filter(state.mag_filter)
                             ? VK_FILTER_LINEAR
                             : VK_FILTER_NEAREST;
        info.mipmapMode =
            state.min_filter == gles_abi::nearest_mipmap_linear ||
                    state.min_filter == gles_abi::linear_mipmap_linear
                ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        info.mipLodBias = state.lod_bias;
        info.addressModeU = wrap(state.wrap_s);
        info.addressModeV = wrap(state.wrap_t);
        info.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        info.maxAnisotropy =
            std::min(state.max_anisotropy, maximum_sampler_anisotropy_);
        info.anisotropyEnable = info.maxAnisotropy > 1.0F;
        // The image view limits access to the uploaded guest mip levels.
        info.maxLod = state.min_filter >= gles_abi::nearest_mipmap_nearest &&
                              state.min_filter <= gles_abi::linear_mipmap_linear
                          ? VK_LOD_CLAMP_NONE
                          : 0.0F;
        VkSampler sampler { };
        require_success(vkCreateSampler(device_, &info, nullptr, &sampler),
            "vkCreateSampler(texture)");
        texture_samplers_.emplace(state, sampler);
        return sampler;
    }

    void VulkanGlesRenderer::ensure_buffer(
        Buffer& buffer, VkDeviceSize size, VkBufferUsageFlags usage) const
    {
        if (buffer.buffer != VK_NULL_HANDLE && buffer.size >= size)
            return;
        const auto capacity = std::bit_ceil(std::max<VkDeviceSize>(size, 4096));
        // Transfer destinations are read by the CPU. Coherent but uncached
        // mappings are suitable for uploads, but make bulk readback costly.
        // Keep the existing flush/invalidate path for noncoherent memory.
        const auto preferred = (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT) != 0
            ? VK_MEMORY_PROPERTY_HOST_CACHED_BIT
            : VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        buffer =
            create_buffer(capacity, usage, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                preferred);
    }

    VulkanGlesRenderer::Target& VulkanGlesRenderer::ensure_target(
        GlesRenderTargetKey key, std::uint32_t width, std::uint32_t height)
    {
        auto found = targets_.find(key);
        if (found != targets_.end() &&
            found->second.image.image != VK_NULL_HANDLE &&
            found->second.image.width == width &&
            found->second.image.height == height) {
            return found->second;
        }
        // Recorded draws may still reference the old image and framebuffer.
        if (found != targets_.end() &&
            found->second.image.image != VK_NULL_HANDLE) {
            if (command_recording_)
                submit_commands(false, PerfSubmitReason::ResourceLifetime);
            if (found->second.last_use_serial <= completed_serial_) {
                auto node = targets_.extract(found);
                pool_target(std::move(node.mapped()));
            } else {
                // Retain the exact submission fence even if its slot rotates.
                auto retired = std::make_shared<RetiredResources>();
                retired->completion = last_submission_;
                for (const auto& slot : command_slots_)
                    if (slot.in_flight && slot.serial == found->second.last_use_serial)
                        retired->completion = slot.fence;
                retired->bytes = target_allocation_size(found->second);
                retired_resources_.push_back(retired);
                retired->targets.insert(targets_.extract(found));
                retired->detached = true;
            }
        } else if (found != targets_.end()) {
            targets_.erase(found);
        }

        // This is a binding incarnation, including reuse of a physical image.
        // Check before creating a framebuffer so exhaustion cannot leak it.
        if (next_target_incarnation_ ==
            std::numeric_limits<std::uint64_t>::max())
            throw std::overflow_error("Vulkan target incarnation exhausted");
        const auto incarnation = next_target_incarnation_++;
        collect_retired_resources();
        if (auto pooled = take_pooled_target(width, height)) {
            pooled->incarnation = incarnation;
            pooled->last_use_serial = 0;
            pooled->revision = 1;
            pooled->solid_color.reset();
            pooled->cpu_generation = 0;
            pooled->kind = PerfSurfaceKind::GlesRenderTarget;
            pooled->valid = false;
            pooled->direct_read_since_cache = false;
            pooled->dirty.reset();
            const auto [reused, inserted] =
                targets_.emplace(key, std::move(*pooled));
            static_cast<void>(inserted);
            return reused->second;
        }

        Target target;
        target.incarnation = incarnation;
        target.image = create_image(width, height,
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
                VK_IMAGE_USAGE_SAMPLED_BIT,
            true, false);
        auto framebuffer_info = make_vulkan_structure<VkFramebufferCreateInfo>(
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        framebuffer_info.renderPass = render_pass_;
        framebuffer_info.attachmentCount = 1U;
        framebuffer_info.pAttachments = &target.image.view;
        framebuffer_info.width = width;
        framebuffer_info.height = height;
        framebuffer_info.layers = 1;
        require_success(vkCreateFramebuffer(device_, &framebuffer_info, nullptr,
                            &target.framebuffer),
            "vkCreateFramebuffer");
        target.valid = false;
        target.dirty.reset();
        target.cpu_generation = 0;
        target.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        auto [created, inserted] = targets_.emplace(key, std::move(target));
        static_cast<void>(inserted);
        return created->second;
    }

    std::optional<VulkanGlesRenderer::Target>
    VulkanGlesRenderer::take_pooled_target(
        std::uint32_t width, std::uint32_t height)
    {
        const auto range = target_pool_.equal_range({ width, height });
        if (range.first == range.second)
            return std::nullopt;
        auto selected = range.first;
        for (auto candidate = std::next(range.first); candidate != range.second;
            ++candidate) {
            if (candidate->second.last_used > selected->second.last_used)
                selected = candidate;
        }
        Target result = std::move(selected->second.target);
        target_pool_bytes_ -=
            std::min(target_pool_bytes_, selected->second.allocation_size);
        target_pool_.erase(selected);
        return result;
    }

    void VulkanGlesRenderer::pool_target(Target&& target)
    {
        if (target.image.image == VK_NULL_HANDLE)
            return;
        target.depth_framebuffer.reset();
        target.cpu_generation = 0;
        target.valid = false;
        target.dirty.reset();
        const auto allocation_size = target_allocation_size(target);
        if (allocation_size > render_target_pool_budget) {
            destroy_target_framebuffers(target);
            return;
        }
        const auto dimensions =
            std::pair { target.image.width, target.image.height };
        // Allocate the pool node before transferring native handles. Failure
        // merely disables reuse; it must not leak a framebuffer or corrupt the
        // byte counter after an otherwise completed resource retirement.
        decltype(target_pool_)::iterator pooled;
        try {
            pooled = target_pool_.emplace(dimensions, PooledTarget { });
        } catch (...) {
            destroy_target_framebuffers(target);
            return;
        }
        const auto framebuffer = std::exchange(target.framebuffer, VK_NULL_HANDLE);
        const auto stencil_framebuffer =
            std::exchange(target.stencil_framebuffer, VK_NULL_HANDLE);
        pooled->second.target = std::move(target);
        pooled->second.target.framebuffer = framebuffer;
        pooled->second.target.stencil_framebuffer = stencil_framebuffer;
        pooled->second.allocation_size = allocation_size;
        pooled->second.last_used = ++target_pool_use_sequence_;
        target_pool_bytes_ += allocation_size;
        trim_target_pool();
    }

    void VulkanGlesRenderer::trim_target_pool()
    {
        while (target_pool_bytes_ > render_target_pool_budget ||
               target_pool_.size() > maximum_render_target_pool_entries) {
            const auto oldest = std::ranges::min_element(target_pool_, { },
                [](const auto& entry) { return entry.second.last_used; });
            if (oldest == target_pool_.end())
                break;
            target_pool_bytes_ -=
                std::min(target_pool_bytes_, oldest->second.allocation_size);
            destroy_target_framebuffers(oldest->second.target);
            target_pool_.erase(oldest);
        }
    }

    void VulkanGlesRenderer::destroy_target_framebuffers(
        Target& target) noexcept
    {
        target.depth_framebuffer.reset();
        if (target.framebuffer != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(device_, target.framebuffer, nullptr);
            target.framebuffer = VK_NULL_HANDLE;
        }
        if (target.stencil_framebuffer != VK_NULL_HANDLE) {
            vkDestroyFramebuffer(device_, target.stencil_framebuffer, nullptr);
            target.stencil_framebuffer = VK_NULL_HANDLE;
        }
    }

    VkDeviceSize VulkanGlesRenderer::target_allocation_size(
        const Target& target)
    {
        constexpr auto maximum = std::numeric_limits<VkDeviceSize>::max();
        if (target.image.allocation_size >
            maximum - target.stencil.allocation_size) {
            return maximum;
        }
        const auto render_images =
            target.image.allocation_size >
                    maximum - target.render_target_snapshot.allocation_size
                ? maximum
                : target.image.allocation_size +
                      target.render_target_snapshot.allocation_size;
        const auto images =
            render_images > maximum - target.stencil.allocation_size
                ? maximum
                : render_images + target.stencil.allocation_size;
        return images;
    }

    std::uint64_t VulkanGlesRenderer::resource_bytes() const noexcept
    {
        std::lock_guard lock { mutex_ };
        std::uint64_t total { };
        const auto add = [&total](VkDeviceSize bytes) {
            const auto value = static_cast<std::uint64_t>(bytes);
            total = value > std::numeric_limits<std::uint64_t>::max() - total
                        ? std::numeric_limits<std::uint64_t>::max()
                        : total + value;
        };
        add(texture_cache_bytes_);
        add(target_pool_bytes_);
        for (const auto& [allocation, bytes] : depth_stencil_allocations_) {
            if (!allocation.expired())
                add(bytes);
        }
        for (const auto& [key, target] : targets_) {
            static_cast<void>(key);
            add(target_allocation_size(target));
        }
        for (const auto& [attachment, depth] : depth_targets_) {
            static_cast<void>(attachment);
            add(depth->image.allocation_size);
        }
        for (const auto& owner : retired_resources_)
            add(owner->bytes);
        add(readback_download_.size);
        for (auto transfer = readbacks_.begin(); transfer != readbacks_.end();
            ++transfer) {
            add((*transfer)->download.size);
            const auto& source = (*transfer)->source;
            const auto active = std::ranges::any_of(targets_,
                [&source](const auto& entry) {
                    return entry.second.image.allocation_owner == source;
                });
            const auto pooled = std::ranges::any_of(target_pool_,
                [&source](const auto& entry) {
                    return entry.second.target.image.allocation_owner == source;
                });
            const auto retiring = std::ranges::any_of(retired_resources_,
                [&source](const auto& owner) {
                    return std::ranges::any_of(owner->targets,
                        [&source](const auto& entry) {
                            return entry.second.image.allocation_owner == source;
                        });
                });
            const auto counted = std::any_of(readbacks_.begin(), transfer,
                [&source](const auto& prior) { return prior->source == source; });
            if (!active && !pooled && !retiring && !counted)
                add((*transfer)->source_bytes);
        }
        for (const auto& slot : command_slots_) {
            add(slot.staging.size);
            add(slot.vertex.size);
            add(slot.uniform.size);
        }
        return total;
    }

    void VulkanGlesRenderer::ensure_stencil_framebuffer(Target& target)
    {
        if (target.stencil_framebuffer != VK_NULL_HANDLE)
            return;
        target.stencil = create_image(target.image.width, target.image.height,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, false, false,
            stencil_format_, stencil_aspect(stencil_format_));
        const std::array attachments { target.image.view, target.stencil.view };
        auto framebuffer_info = make_vulkan_structure<VkFramebufferCreateInfo>(
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        framebuffer_info.renderPass = stencil_render_pass_;
        framebuffer_info.attachmentCount =
            static_cast<std::uint32_t>(attachments.size());
        framebuffer_info.pAttachments = attachments.data();
        framebuffer_info.width = target.image.width;
        framebuffer_info.height = target.image.height;
        framebuffer_info.layers = 1U;
        require_success(vkCreateFramebuffer(device_, &framebuffer_info, nullptr,
                            &target.stencil_framebuffer),
            "vkCreateFramebuffer(stencil)");
    }

    VulkanGlesRenderer::DepthFramebuffer&
    VulkanGlesRenderer::ensure_depth_framebuffer(
        Target& target, const std::shared_ptr<const void>& attachment)
    {
        auto depth = depth_targets_.find(attachment);
        if (depth == depth_targets_.end()) {
            auto storage = std::make_shared<DepthTarget>();
            storage->image =
                create_image(target.image.width, target.image.height,
                    VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, false, false,
                    depth_format_, stencil_aspect(depth_format_));
            depth = depth_targets_.emplace(attachment, std::move(storage)).first;
        }
        if (target.depth_framebuffer &&
            target.depth_framebuffer->depth == depth->second) {
            return *target.depth_framebuffer;
        }

        // The framebuffer owns its depth attachment. Keep both until the
        // last recording referencing the color target has completed.
        if (target.depth_framebuffer && target.last_use_serial > completed_serial_)
            retired_depth_.emplace_back(target.last_use_serial, std::move(target.depth_framebuffer));
        auto framebuffer = std::make_unique<DepthFramebuffer>();
        framebuffer->device = device_;
        framebuffer->depth = depth->second;
        const std::array attachments {
            target.image.view, framebuffer->depth->image.view
        };
        auto info = make_vulkan_structure<VkFramebufferCreateInfo>(
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        info.renderPass = depth_render_pass_;
        info.attachmentCount = static_cast<std::uint32_t>(attachments.size());
        info.pAttachments = attachments.data();
        info.width = target.image.width;
        info.height = target.image.height;
        info.layers = 1U;
        require_success(vkCreateFramebuffer(
                            device_, &info, nullptr, &framebuffer->framebuffer),
            "vkCreateFramebuffer(depth)");
        target.depth_framebuffer = std::move(framebuffer);
        return *target.depth_framebuffer;
    }

    void VulkanGlesRenderer::clear_depth(VkCommandBuffer command,
        DepthTarget& target, const GlesRasterDepth& depth, bool inverted)
    {
        const auto width = static_cast<std::int64_t>(target.image.width);
        const auto height = static_cast<std::int64_t>(target.image.height);
        const auto clear = [&](float value, const VkRect2D& rectangle) {
            VkClearAttachment attachment { };
            attachment.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            attachment.clearValue.depthStencil.depth = value;
            const VkClearRect region { rectangle, 0, 1 };
            vkCmdClearAttachments(command, 1, &attachment, 1, &region);
        };
        const VkRect2D extent { { 0, 0 },
            { target.image.width, target.image.height } };
        if (!target.initialized) {
            clear(1.0F, extent);
            target.initialized = true;
        }
        if (!depth.clears)
            return;
        for (const auto& entry : *depth.clears) {
            if (entry.generation <= target.clear_generation)
                continue;
            target.clear_generation = entry.generation;
            if (!entry.scissor) {
                clear(entry.value, extent);
                continue;
            }
            const auto& box = *entry.scissor;
            const auto left = std::clamp<std::int64_t>(box[0], 0, width);
            const auto bottom = std::clamp<std::int64_t>(box[1], 0, height);
            const auto right = std::clamp<std::int64_t>(
                static_cast<std::int64_t>(box[0]) + box[2], 0, width);
            const auto top = std::clamp<std::int64_t>(
                static_cast<std::int64_t>(box[1]) + box[3], 0, height);
            if (right <= left || top <= bottom)
                continue;
            clear(entry.value,
                { { static_cast<std::int32_t>(left),
                      static_cast<std::int32_t>(
                          inverted ? bottom : height - top) },
                    { static_cast<std::uint32_t>(right - left),
                        static_cast<std::uint32_t>(top - bottom) } });
        }
    }

    void VulkanGlesRenderer::upload(Buffer& buffer, const void* data,
        std::size_t size, VkDeviceSize offset, PerfSurfaceKind surface) const
    {
        if (offset > buffer.size || size > buffer.size - offset) {
            throw std::runtime_error {
                "Vulkan buffer upload exceeds allocation"
            };
        }
        std::memcpy(
            static_cast<std::byte*>(buffer.mapped) + offset, data, size);
        performance_counters().record_upload(size, surface);
        if (!buffer.coherent)
            buffer.dirty_end = std::max(buffer.dirty_end, offset + size);
    }

    void VulkanGlesRenderer::upload_rectangle(Buffer& buffer, VkDeviceSize offset,
        const std::uint32_t* pixels, std::uint32_t pitch, HostRectangle area,
        PerfSurfaceKind surface) const
    {
        const auto* source = pixels + static_cast<std::size_t>(area.y) * pitch +
                             static_cast<std::size_t>(area.x);
        const auto row_bytes = area.width * sizeof(*source);
        const auto bytes = row_bytes * area.height;
        if (area.width == pitch || area.height == 1)
            return upload(buffer, source, bytes, offset, surface);
        if (offset > buffer.size || bytes > buffer.size - offset)
            throw std::runtime_error { "Vulkan rectangle upload exceeds allocation" };
        auto* destination = static_cast<std::byte*>(buffer.mapped) + offset;
        for (std::size_t row = 0; row < area.height; ++row)
            std::memcpy(destination + row * row_bytes, source + row * pitch, row_bytes);
        performance_counters().record_upload(bytes, surface);
        if (!buffer.coherent)
            buffer.dirty_end = std::max(buffer.dirty_end, offset + bytes);
    }

    std::span<const std::byte> VulkanGlesRenderer::mapped_download(
        const Buffer& buffer, std::size_t size, PerfSurfaceKind surface) const
    {
        if (size > buffer.size) {
            throw std::runtime_error {
                "Vulkan buffer download exceeds allocation"
            };
        }
        if (!buffer.coherent) {
            auto range = make_vulkan_structure<VkMappedMemoryRange>(
                VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE);
            range.memory = buffer.memory;
            range.offset = 0;
            range.size = VK_WHOLE_SIZE;
            require_success(vkInvalidateMappedMemoryRanges(device_, 1, &range),
                "vkInvalidateMappedMemoryRanges");
        }
        performance_counters().record_readback(size, surface);
        return { static_cast<const std::byte*>(buffer.mapped), size };
    }

    void VulkanGlesRenderer::download(const Buffer& buffer, void* destination,
        std::size_t size, PerfSurfaceKind surface) const
    {
        const auto bytes = mapped_download(buffer, size, surface);
        std::memcpy(destination, bytes.data(), bytes.size());
    }

    void VulkanGlesRenderer::initialize_descriptors()
    {
        white_image_ = create_image(1, 1, VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_TRANSFER_DST_BIT, true, false);
        begin_commands();
        const auto command = command_slot().command;
        transition_image(command, white_image_.image, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        constexpr VkClearColorValue white { { 1.F, 1.F, 1.F, 1.F } };
        constexpr VkImageSubresourceRange range { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        vkCmdClearColorImage(command, white_image_.image,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &range);
        transition_image(command, white_image_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT);
        submit_commands();
        const VkDescriptorImageInfo image { white_image_.sampler, white_image_.view,
            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
        for (auto& slot : command_slots_) {
            ensure_buffer(slot.uniform, uniform_stride_ * maximum_batch_draws,
                VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
            const VkDescriptorBufferInfo uniform { slot.uniform.buffer, 0, sizeof(GpuFixedFunctionState) };
            for (std::size_t j = 0; j < sets_per_slot; ++j) {
                std::array<VkWriteDescriptorSet, 5> writes {};
                for (std::uint32_t b = 0; b < writes.size(); ++b) {
                    auto& write = writes[b];
                    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                    write.dstSet = slot.descriptors[j];
                    write.dstBinding = b;
                    write.descriptorCount = 1;
                    if (!b) {
                        write.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
                        write.pBufferInfo = &uniform;
                    } else {
                        write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                        write.pImageInfo = &image;
                        slot.written[j][b - 1] = { image.sampler, image.imageView, white_image_.incarnation };
                    }
                }
                vkUpdateDescriptorSets(device_, writes.size(), writes.data(), 0, nullptr);
            }
        }
    }

    VkDescriptorSet VulkanGlesRenderer::descriptor_for(CommandSlot& slot, const Bindings& bindings)
    {
        // Never update a set referenced by an earlier draw in this recording.
        if (bindings == slot.written[0])
            return slot.descriptors[0];
        auto& recent = slot.recent_sets;
        const auto end = bindings.end() - (bindings.back().view ? 0 : 1);
        for (std::size_t i = 0; i < std::min(slot.used_sets, recent.size()); ++i) {
            const auto hit = recent[i];
            if (std::equal(bindings.begin(), end, slot.written[hit].begin())) {
                std::rotate(recent.begin(), recent.begin() + i, recent.begin() + i + 1);
                return slot.descriptors[hit];
            }
        }
        const auto index = ++slot.used_sets;
        std::move_backward(recent.begin(), recent.end() - 1, recent.end());
        recent.front() = index;
        auto& previous = slot.written[index];
        std::array<VkDescriptorImageInfo, 5> images {};
        std::array<VkWriteDescriptorSet, 5> writes {};
        std::uint32_t count = 0;
        for (std::uint32_t b = 0; b < bindings.size(); ++b) {
            const auto& binding = bindings[b];
            if (!binding.view || previous[b] == binding)
                continue;
            const bool input = b == gles_abi::texture_unit_count;
            images[b] = { binding.sampler, binding.view, input ? VK_IMAGE_LAYOUT_GENERAL
                : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL };
            auto& write = writes[count++];
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = slot.descriptors[index];
            write.dstBinding = b + 1;
            write.descriptorCount = 1;
            write.descriptorType = input ? VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT
                                         : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &images[b];
            previous[b] = binding;
        }
        if (count)
            vkUpdateDescriptorSets(device_, count, writes.data(), 0, nullptr);
        return slot.descriptors[index];
    }

    void VulkanGlesRenderer::begin_commands()
    {
        collect_readbacks();
        if (command_recording_)
            return;
        collect_retired_resources();
        auto& slot = command_slot();
        wait_for_slot(slot);
#if defined(__ANDROID__)
        // Device-idle recovery can retire a slot without complete_slot().
        slot.program_release.reset();
        // A failed SYNC_FD export leaves the semaphore signaled. It cannot
        // be signaled again, or destroyed before the submission retires.
        if (slot.ready_export_failed) {
            vkDestroySemaphore(device_, slot.program_target_ready, nullptr);
            slot.program_target_ready = VK_NULL_HANDLE;
            slot.ready_export_failed = false;
        }
#endif
        require_success(
            vkResetCommandBuffer(slot.command, 0), "vkResetCommandBuffer");
        slot.depth_stencil_allocations.clear();
        auto begin = make_vulkan_structure<VkCommandBufferBeginInfo>(
            VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
        begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        require_success(
            vkBeginCommandBuffer(slot.command, &begin), "vkBeginCommandBuffer");
        command_recording_.store(true, std::memory_order_release);
        bound_ = {};
        render_pass_open_ = false;
        color_write_count_ = 0;
    }

    void VulkanGlesRenderer::wait_for_slot(CommandSlot& slot)
    {
        if (!slot.in_flight)
            return;
        // Recycling only requires completion. A CPU download still waits
        // on its retained submission independently for host visibility.
        const auto status = slot.fence->status();
        if (status == VK_NOT_READY) {
            const GlesWorkTrace trace { "Vulkan command slot wait" };
            require_success(slot.fence->wait(fence_timeout_nanoseconds), "vkWaitForFences");
        } else
            require_success(status, "vkGetFenceStatus");
        complete_slot(slot);
#if defined(__ANDROID__) || defined(__linux__)
        slot.program_targets.clear();
#endif
        collect_retired_resources();
    }

    bool VulkanGlesRenderer::try_wait_for_slot(CommandSlot& slot)
    {
        if (!slot.in_flight)
            return true;
        const auto wait_result = slot.fence->status();
        if (wait_result == VK_NOT_READY)
            return false;
        require_success(wait_result, "vkGetFenceStatus");
        complete_slot(slot);
#if defined(__ANDROID__) || defined(__linux__)
        slot.program_targets.clear();
#endif
        collect_retired_resources();
        return true;
    }

    void VulkanGlesRenderer::wait_for_all_slots()
    {
        for (auto& slot : command_slots_)
            wait_for_slot(slot);
    }

    void VulkanGlesRenderer::end_render_pass()
    {
        if (!render_pass_open_)
            return;
        vkCmdEndRenderPass(command_slot().command);
        bound_ = {};
        render_pass_open_ = false;
        color_write_count_ = 0;
        render_pass_target_.reset();
        render_pass_framebuffer_ = VK_NULL_HANDLE;
    }

    void VulkanGlesRenderer::submit_commands(bool wait, PerfSubmitReason reason,
        VkSemaphore wait_semaphore, VkPipelineStageFlags wait_stage,
        VkSemaphore signal_semaphore, PerfGlesSync sync)
    {
        if (!command_recording_) {
            if (reason == PerfSubmitReason::GlesSync)
                performance_counters().record_gles_sync(PerfGlesSync::CleanElided);
            if (wait)
                wait_for_all_slots();
            return;
        }
        auto& submitted = command_slot();
#if defined(__ANDROID__)
        // A deferred IOSurface import normally rides a compositor submit.
        // Once an early reacquire has needed a separate queue signal, cover
        // nearby releases with their existing submit instead. Don't charge
        // steady-state animations that never need an early handback.
        const bool cache_release = !wait && signal_semaphore == VK_NULL_HANDLE &&
            cache_import_releases_ && !submitted.pending_imports.empty() &&
            prepare_program_signal(submitted) == VK_SUCCESS;
        if (cache_release)
            signal_semaphore = submitted.program_target_ready;
#endif
        try {
            end_render_pass();
            require_success(
                vkEndCommandBuffer(submitted.command), "vkEndCommandBuffer");
            VulkanSubmissionFence::prepare_for_submit(submitted.fence, device_);
            auto submit =
                make_vulkan_structure<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            if (wait_semaphore != VK_NULL_HANDLE) {
                submit.waitSemaphoreCount = 1;
                submit.pWaitSemaphores = &wait_semaphore;
                submit.pWaitDstStageMask = &wait_stage;
            }
#if defined(__ANDROID__)
            if (!submitted.pending_imports.empty()) {
                // Swapchain acquire waits use a separate presenter slot.
                // Never replace a caller's wait or wait on a payload twice.
                const auto imports = submitted.program_wait_count;
                if (submit.waitSemaphoreCount || !imports || imports > submitted.pending_imports.size() ||
                    imports > UINT32_MAX ||
                    imports > submitted.program_target_written.size() ||
                    imports > submitted.program_wait_stages.size())
                    throw std::logic_error("invalid Vulkan import waits");
                submit.waitSemaphoreCount = static_cast<std::uint32_t>(imports);
                submit.pWaitSemaphores = submitted.program_target_written.data();
                submit.pWaitDstStageMask = submitted.program_wait_stages.data();
            }
#endif
            submit.commandBufferCount = 1;
            submit.pCommandBuffers = &submitted.command;
            if (signal_semaphore != VK_NULL_HANDLE) {
                submit.signalSemaphoreCount = 1;
                submit.pSignalSemaphores = &signal_semaphore;
            }
            std::array<VkMappedMemoryRange, 3> ranges {};
            std::uint32_t count = 0;
            for (auto* buffer : { &submitted.vertex, &submitted.uniform, &submitted.staging }) {
                if (!buffer->dirty_end)
                    continue;
                auto& range = ranges[count++];
                range.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE;
                range.memory = buffer->memory;
                range.size = std::min(buffer->allocation_size,
                    (buffer->dirty_end + atom_size_ - 1) & ~(atom_size_ - 1));
            }
            if (count)
                require_success(vkFlushMappedMemoryRanges(device_, count, ranges.data()),
                    "vkFlushMappedMemoryRanges");
            {
                std::lock_guard queue_lock { queue_mutex_ };
                require_success(
                    vkQueueSubmit(queue_, 1, &submit, submitted.fence->handle()),
                    "vkQueueSubmit");
            }
        } catch (...) {
            // PresentationRecording owns rollback for the reserved slot.
            if (!recording_present_)
                discard_recording();
            throw;
        }
#if defined(__ANDROID__)
        if (cache_release) {
            --cache_import_releases_;
            int fd = -1;
            if (export_program_signal(submitted, fd) == VK_SUCCESS)
                submitted.program_release.emplace(fd);
        }
        // Keep the semaphores and AHB allocations in the in-flight slot.
        // Pool admission (and any resulting eviction) follows queue acceptance.
        for (const auto& imported : submitted.pending_imports) {
            if (imported.handed_back)
                continue;
            const auto width = imported.target->image.width;
            const auto height = imported.target->image.height;
            // Both pools support exact handback. Use the larger existing
            // budget when three screen images cannot fit in the smaller one.
            if (imported.target->kind == PerfSurfaceKind::CoreSurface &&
                std::uint64_t { width } * height > program_pool_pixels / 3U)
                sample_pool_.retain(imported.allocation, width, height);
            else
                program_pool_.retain(imported.allocation, width, height);
        }
        submitted.pending_imports.clear();
        submitted.program_wait_count = 0;
        submitted.imports_published = false;
#endif
        guest_snapshots_.clear();
        command_recording_.store(false, std::memory_order_release);
        submitted.serial = batch_sequence_;
        submitted.in_flight = true;
        last_submission_ = submitted.fence;
        submitted.vertex.dirty_end = submitted.uniform.dirty_end = submitted.staging.dirty_end = 0;
        submitted.used_sets = 0;
        submitted.draw_count = 0;
        const auto count_small_batch = [](unsigned& count, const Buffer& arena,
                                           VkDeviceSize used, VkDeviceSize minimum) {
            count = arena.size > 4U * mebibyte && used <= minimum && used <= arena.size / 4
                ? count + 1U : 0U;
        };
        count_small_batch(submitted.small_staging_batches, submitted.staging,
            submitted.staging_bytes_used, minimum_staging_arena_bytes);
        count_small_batch(submitted.small_vertex_batches, submitted.vertex,
            submitted.vertex_bytes_used, minimum_vertex_arena_bytes);
        submitted.staging_bytes_used = 0;
        submitted.vertex_bytes_used = 0;
        if (++batch_sequence_ == 0)
            batch_sequence_ = 1;
        if (recording_present_) {
            recording_present_ = false;
            if (++present_slot_index_ == command_slots_.size())
                present_slot_index_ = guest_slot_count;
        } else {
            command_slot_index_ = (command_slot_index_ + 1U) % guest_slot_count;
        }
        performance_counters().record_submit(reason);
        if (reason == PerfSubmitReason::GlesSync)
            performance_counters().record_gles_sync(sync);
        if (wait)
            wait_for_slot(submitted);
    }

    void VulkanGlesRenderer::discard_commands() noexcept
    {
        // Failure recovery must never submit a partially encoded command.
        // Wait only for accepted work, then invalidate deferred publications.
        static_cast<void>(wait_submitted_work());
        for (auto& slot : command_slots_) {
            if (slot.in_flight) {
                static_cast<void>(slot.fence->wait(fence_timeout_nanoseconds));
                slot.in_flight = false;
            }
        }
        discard_recording();
    }

    void VulkanGlesRenderer::discard_recording() noexcept
    {
        for (const auto& snapshot : guest_snapshots_)
            snapshot.restore();
        guest_snapshots_.clear();
        auto& slot = command_slot();
        for (auto& [key, texture] : texture_cache_) {
            static_cast<void>(key);
            if (texture.last_upload_batch == batch_sequence_)
                texture.revision = 0;
        }
        for (auto& [attachment, depth] : depth_targets_) {
            static_cast<void>(attachment);
            if (depth->last_batch == batch_sequence_) {
                depth->initialized = false;
                depth->clear_generation = 0;
            }
        }
        if (command_recording_) {
            static_cast<void>(vkResetCommandBuffer(slot.command, 0));
#if defined(__ANDROID__)
            if (!slot.pending_imports.empty()) {
                // A deferred generation may already be visible. Never
                // substitute its pre-import pixels after a failed submit.
                if (slot.imports_published)
                    for (const auto& imported : slot.pending_imports)
                        imported.target->valid = false;
                slot.pending_imports.clear();
                slot.program_wait_count = 0;
                slot.imports_published = false;
                for (auto semaphore : slot.program_target_written)
                    vkDestroySemaphore(device_, semaphore, nullptr);
                slot.program_target_written.clear();
            }
#endif
#if defined(__ANDROID__) || defined(__linux__)
            slot.program_targets.clear();
#endif
            command_recording_.store(false, std::memory_order_release);
        }
        recording_present_ = false;
        render_pass_open_ = false;
        color_write_count_ = 0;
        render_pass_target_.reset();
        render_pass_framebuffer_ = VK_NULL_HANDLE;
        slot.vertex.dirty_end = slot.uniform.dirty_end = slot.staging.dirty_end = 0;
        slot.used_sets = 0;
        slot.draw_count = 0;
        slot.staging_bytes_used = 0;
        slot.vertex_bytes_used = 0;
        if (++batch_sequence_ == 0)
            batch_sequence_ = 1;
    }

    VkShaderModule VulkanGlesRenderer::create_shader_module(
        std::span<const std::uint32_t> code) const
    {
        auto info = make_vulkan_structure<VkShaderModuleCreateInfo>(
            VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
        info.codeSize = code.size_bytes();
        info.pCode = code.data();
        VkShaderModule module { };
        require_success(vkCreateShaderModule(device_, &info, nullptr, &module),
            "vkCreateShaderModule");
        return module;
    }

    std::optional<VkBlendFactor> VulkanGlesRenderer::blend_factor(
        std::uint32_t factor) const
    {
        switch (factor) {
        case gles_abi::zero:
            return VK_BLEND_FACTOR_ZERO;
        case gles_abi::one:
            return VK_BLEND_FACTOR_ONE;
        case gles_abi::source_color:
            return VK_BLEND_FACTOR_SRC_COLOR;
        case gles_abi::one_minus_source_color:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
        case gles_abi::source_alpha:
            return VK_BLEND_FACTOR_SRC_ALPHA;
        case gles_abi::one_minus_source_alpha:
            return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        case gles_abi::destination_alpha:
            return VK_BLEND_FACTOR_DST_ALPHA;
        case gles_abi::one_minus_destination_alpha:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
        case gles_abi::destination_color:
            return VK_BLEND_FACTOR_DST_COLOR;
        case gles_abi::one_minus_destination_color:
            return VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR;
        case gles_abi::source_alpha_saturate:
            return VK_BLEND_FACTOR_SRC_ALPHA_SATURATE;
        case 0x8001U:
            return VK_BLEND_FACTOR_CONSTANT_COLOR;
        case 0x8002U:
            return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case constant_alpha_blend_factor:
            return VK_BLEND_FACTOR_CONSTANT_ALPHA;
        case one_minus_constant_alpha_blend_factor:
            return VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        default:
            return std::nullopt;
        }
    }

    VkPipeline VulkanGlesRenderer::pipeline(const PipelineKey& key)
    {
        if (const auto found = pipelines_.find(key);
            found != pipelines_.end()) {
            return found->second;
        }
        const auto source = blend_factor(key.blend_source);
        const auto destination = blend_factor(key.blend_destination);
        const auto alpha_source =
            key.blend_alpha ? blend_factor((*key.blend_alpha)[0]) : source;
        const auto alpha_destination =
            key.blend_alpha ? blend_factor((*key.blend_alpha)[1]) : destination;
        if (key.blend_enabled &&
            (!source || !destination || !alpha_source || !alpha_destination)) {
            return VK_NULL_HANDLE;
        }

        std::array<VkPipelineShaderStageCreateInfo, 2> stages { };
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertex_shader_;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = key.host_copy ? copy_shader_
                         : key.input_attachment ? fetch_shader_ : fragment_shader_;
        stages[1].pName = "main";
        constexpr VkSpecializationMapEntry entry {
            0, 0, sizeof(std::uint32_t)
        };
        const VkSpecializationInfo specialization {
            1, &entry, sizeof(key.simple_units), &key.simple_units
        };
        if (key.simple_units)
            stages[1].pSpecializationInfo = &specialization;

        VkVertexInputBindingDescription binding { };
        binding.binding = 0;
        binding.stride = sizeof(GpuVertex);
        binding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
        std::array<VkVertexInputAttributeDescription,
            2 + 2 * gles_abi::texture_unit_count>
            attributes { };
        attributes[0] = { 0, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
            static_cast<std::uint32_t>(offsetof(GpuVertex, position)) };
        attributes[1] = { 1, 0, VK_FORMAT_R32G32B32A32_SFLOAT,
            static_cast<std::uint32_t>(offsetof(GpuVertex, color)) };
        for (std::uint32_t unit = 0; unit < gles_abi::texture_unit_count;
            ++unit) {
            attributes[2 + unit] = { 2 + unit, 0, VK_FORMAT_R32G32_SFLOAT,
                static_cast<std::uint32_t>(
                    offsetof(GpuVertex, texture0) +
                    unit * sizeof(std::array<float, 2>)) };
            attributes[2 + gles_abi::texture_unit_count + unit] = {
                static_cast<std::uint32_t>(
                    2U + gles_abi::texture_unit_count + unit),
                0, VK_FORMAT_R32G32_SFLOAT,
                static_cast<std::uint32_t>(
                    offsetof(GpuVertex, projected_texture0) +
                    unit * sizeof(std::array<float, 2>))
            };
        }
        auto vertex_input =
            make_vulkan_structure<VkPipelineVertexInputStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        vertex_input.vertexBindingDescriptionCount = 1;
        vertex_input.pVertexBindingDescriptions = &binding;
        vertex_input.vertexAttributeDescriptionCount =
            static_cast<std::uint32_t>(attributes.size());
        vertex_input.pVertexAttributeDescriptions = attributes.data();
        auto assembly =
            make_vulkan_structure<VkPipelineInputAssemblyStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        auto viewport =
            make_vulkan_structure<VkPipelineViewportStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        viewport.viewportCount = 1;
        viewport.scissorCount = 1;
        auto rasterization =
            make_vulkan_structure<VkPipelineRasterizationStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        rasterization.polygonMode = VK_POLYGON_MODE_FILL;
        rasterization.cullMode = VK_CULL_MODE_NONE;
        rasterization.frontFace = key.clockwise
                                      ? VK_FRONT_FACE_CLOCKWISE
                                      : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rasterization.lineWidth = 1.0F;
        rasterization.depthBiasEnable = key.depth_bias;
        auto multisample =
            make_vulkan_structure<VkPipelineMultisampleStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        auto depth_stencil =
            make_vulkan_structure<VkPipelineDepthStencilStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        if (key.depth_function != 0) {
            // GLES GL_NEVER through GL_ALWAYS have the same order as VkCompareOp.
            depth_stencil.depthTestEnable = VK_TRUE;
            depth_stencil.depthWriteEnable = key.depth_write;
            depth_stencil.depthCompareOp =
                static_cast<VkCompareOp>(key.depth_function - 0x0200U);
        }
        if (key.ordered_quad) {
            depth_stencil.stencilTestEnable = VK_TRUE;
            VkStencilOpState stencil { };
            stencil.failOp = VK_STENCIL_OP_KEEP;
            stencil.passOp = VK_STENCIL_OP_REPLACE;
            stencil.depthFailOp = VK_STENCIL_OP_KEEP;
            stencil.compareOp = VK_COMPARE_OP_NOT_EQUAL;
            stencil.compareMask = 0xffU;
            stencil.writeMask = 0xffU;
            depth_stencil.front = stencil;
            depth_stencil.back = stencil;
        } else if (key.guest_stencil) {
            const auto face = [](StencilFace value) {
                return VkStencilOpState { stencil_op(value.fail),
                    stencil_op(value.zpass), stencil_op(value.zfail),
                    static_cast<VkCompareOp>(value.function - gles_abi::never),
                    0U, 0U, 0U };
            };
            depth_stencil.stencilTestEnable = VK_TRUE;
            depth_stencil.front = face(key.front);
            depth_stencil.back = face(key.back);
        }

        VkPipelineColorBlendAttachmentState blend { };
        blend.blendEnable = key.blend_enabled ? VK_TRUE : VK_FALSE;
        blend.srcColorBlendFactor =
            key.blend_enabled ? *source : VK_BLEND_FACTOR_ONE;
        blend.dstColorBlendFactor =
            key.blend_enabled ? *destination : VK_BLEND_FACTOR_ZERO;
        blend.colorBlendOp = key.color_blend_op;
        blend.srcAlphaBlendFactor =
            key.straight_source_over ? VK_BLEND_FACTOR_ONE
                                     : alpha_blend_factor(alpha_source.value_or(
                                           VK_BLEND_FACTOR_ONE));
        blend.dstAlphaBlendFactor = alpha_blend_factor(
            alpha_destination.value_or(VK_BLEND_FACTOR_ZERO));
        blend.alphaBlendOp = key.alpha_blend_op;
        blend.colorWriteMask = 0;
        if ((key.color_mask & 0x01U) != 0) {
            blend.colorWriteMask |= VK_COLOR_COMPONENT_R_BIT;
        }
        if ((key.color_mask & 0x02U) != 0) {
            blend.colorWriteMask |= VK_COLOR_COMPONENT_G_BIT;
        }
        if ((key.color_mask & 0x04U) != 0) {
            blend.colorWriteMask |= VK_COLOR_COMPONENT_B_BIT;
        }
        if ((key.color_mask & 0x08U) != 0) {
            blend.colorWriteMask |= VK_COLOR_COMPONENT_A_BIT;
        }
        auto blend_state =
            make_vulkan_structure<VkPipelineColorBlendStateCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        blend_state.attachmentCount = 1;
        blend_state.pAttachments = &blend;
        constexpr std::array dynamic_states { VK_DYNAMIC_STATE_VIEWPORT,
            VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
            VK_DYNAMIC_STATE_DEPTH_BIAS, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
            VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK,
            VK_DYNAMIC_STATE_STENCIL_WRITE_MASK };
        auto dynamic = make_vulkan_structure<VkPipelineDynamicStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        dynamic.dynamicStateCount =
            static_cast<std::uint32_t>(dynamic_states.size()) -
            (key.guest_stencil     ? 0U
                : key.ordered_quad ? 2U
                                   : 3U);
        dynamic.pDynamicStates = dynamic_states.data();

        auto info = make_vulkan_structure<VkGraphicsPipelineCreateInfo>(
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        info.stageCount = static_cast<std::uint32_t>(stages.size());
        info.pStages = stages.data();
        info.pVertexInputState = &vertex_input;
        info.pInputAssemblyState = &assembly;
        info.pViewportState = &viewport;
        info.pRasterizationState = &rasterization;
        info.pMultisampleState = &multisample;
        info.pDepthStencilState = &depth_stencil;
        info.pColorBlendState = &blend_state;
        info.pDynamicState = &dynamic;
        info.layout = pipeline_layout_;
        info.renderPass = key.panel_format != VK_FORMAT_UNDEFINED
                              ? panel_pass_ : render_pass_;
        if (key.ordered_quad)
            info.renderPass = stencil_render_pass_;
        if (key.depth_function != 0 || key.guest_stencil)
            info.renderPass = depth_render_pass_;
        info.subpass = 0;
        VkPipeline created { };
        require_success(vkCreateGraphicsPipelines(device_, pipeline_cache_, 1,
                            &info, nullptr, &created),
            "vkCreateGraphicsPipelines");
        pipelines_.emplace(key, created);
        return created;
    }

    void VulkanGlesRenderer::expand_vertices(std::vector<GpuVertex>& result,
        std::span<const GlesRasterVertex> vertices, std::uint32_t mode,
        const GlesRasterState& state, bool ignore_culling) const
    {
        const auto emit = [&](std::size_t a, std::size_t b, std::size_t c) {
            const std::array indices { a, b, c };
            const auto& p = vertices[a].position;
            const auto& q = vertices[b].position;
            const auto& r = vertices[c].position;
            const auto minor = [&](std::size_t i, std::size_t j) {
                return static_cast<double>(q[i]) * r[j] -
                       static_cast<double>(q[j]) * r[i];
            };
            // Clip-space winding uses the determinant of (x,y,w). Dividing
            // first reverses the winding if one vertex is behind the eye.
            // Clipping preserves the determinant's sign on the visible part.
            const auto area = p[0] * minor(1, 3) - p[1] * minor(0, 3) +
                              p[3] * minor(0, 1);
            if (!std::isfinite(area) || area == 0.0)
                return;
            const auto front_facing =
                state.front_face == gles_abi::counter_clockwise ? area > 0.0
                                                                : area < 0.0;
            if (!ignore_culling && state.cull_enabled &&
                (state.cull_mode == gles_abi::front_and_back ||
                    (state.cull_mode == gles_abi::front && front_facing) ||
                    (state.cull_mode == gles_abi::back && !front_facing))) {
                return;
            }
            for (const auto index : indices) {
                const auto& vertex = vertices[index];
                auto position = vertex.position;
                if (state.render_target_inverted_vertical)
                    position[1] = -position[1];
                result.push_back(GpuVertex { position, vertex.color,
                    vertex.texture[0], vertex.texture[1], vertex.texture[2],
                    vertex.texture[3], vertex.projected_texture[0],
                    vertex.projected_texture[1], vertex.projected_texture[2],
                    vertex.projected_texture[3] });
            }
        };
        if (mode == gles_abi::triangles) {
            for (std::size_t index = 0; index + 2U < vertices.size();
                index += 3U) {
                emit(index, index + 1U, index + 2U);
            }
        } else if (mode == gles_abi::triangle_strip) {
            for (std::size_t index = 0; index + 2U < vertices.size(); ++index) {
                if ((index & 1U) == 0) {
                    emit(index, index + 1U, index + 2U);
                } else {
                    emit(index + 1U, index, index + 2U);
                }
            }
        } else if (mode == gles_abi::triangle_fan) {
            for (std::size_t index = 1; index + 1U < vertices.size(); ++index) {
                emit(0, index, index + 1U);
            }
        }
    }

    GpuFixedFunctionState VulkanGlesRenderer::fixed_function_state(
        const GlesRasterState& state) const
    {
        GpuFixedFunctionState result;
        for (std::size_t index = 0; index < state.texture_units.size();
            ++index) {
            const auto& source = state.texture_units[index];
            auto& destination = result.units[index];
            const auto& environment = source.environment;
            destination.mode_combine_enabled = { static_cast<std::int32_t>(
                                                     environment.mode),
                static_cast<std::int32_t>(environment.combine_rgb),
                static_cast<std::int32_t>(environment.combine_alpha),
                source.enabled ? (source.framebuffer_fetch ? 3
                                     : source.projected    ? 2
                                                           : 1)
                               : 0 };
            destination.color = environment.color;
            for (std::size_t argument = 0; argument < 3; ++argument) {
                destination.rgb_sources[argument] = static_cast<std::int32_t>(
                    environment.rgb_sources[argument]);
                destination.alpha_sources_base_format[argument] =
                    static_cast<std::int32_t>(
                        environment.alpha_sources[argument]);
                destination.rgb_operands[argument] = static_cast<std::int32_t>(
                    environment.rgb_operands[argument]);
                destination.alpha_operands[argument] =
                    static_cast<std::int32_t>(
                        environment.alpha_operands[argument]);
            }
            destination.alpha_sources_base_format[3] =
                static_cast<std::int32_t>(source.base_format);
            destination.scales_rectangle = { environment.rgb_scale,
                environment.alpha_scale, source.rectangle ? 1.0F : 0.0F, 0.0F };
        }
        // A fetched destination and the shader's composite are already in
        // render-target representation; do not premultiply that result twice.
        const auto framebuffer_fetch =
            std::ranges::any_of(state.texture_units, [](const auto& unit) {
                return unit.enabled && unit.framebuffer_fetch;
            });
        result.target_flags[0] = state.render_target_premultiplied &&
                                        !state.blend_enabled && !framebuffer_fetch
                                    ? 1
                                    : 0;
        result.target_flags[1] =
            static_cast<std::int32_t>(state.fragment_operation);
        result.target_flags[2] =
            static_cast<std::int32_t>(state.fragment_operation_texture_unit);
        result.filter_flags = { static_cast<std::int32_t>(
                                    state.filter.operation),
            static_cast<std::int32_t>(state.filter.texture_unit),
            static_cast<std::int32_t>(state.filter.tap_count), 0 };
        result.filter_taps = state.filter.taps;
        result.filter_color_columns = state.filter.color_columns;
        result.alpha_function = static_cast<std::int32_t>(
            state.alpha_test.function);
        result.alpha_reference = static_cast<std::int32_t>(
            std::lround(state.alpha_test.reference * 255.0F));
        return result;
    }

    void VulkanGlesRenderer::prepare_color_attachment(
        VkCommandBuffer command, Target& target) const
    {
        // A render target can be sampled by a copy, read back or uploaded
        // before any of the fill, copy and GLES paths use it for drawing.
        VkPipelineStageFlags stage = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
        VkAccessFlags access { };
        switch (target.layout) {
        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
            return;
        case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL:
            stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            access = VK_ACCESS_TRANSFER_WRITE_BIT;
            break;
        case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL:
            stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            access = VK_ACCESS_TRANSFER_READ_BIT;
            break;
        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
            stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
            access = VK_ACCESS_SHADER_READ_BIT;
            break;
        default:
            break;
        }
        transition_image(command, target.image.image, target.layout,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, stage,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, access,
            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }

    void VulkanGlesRenderer::transition_image(VkCommandBuffer command,
        VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
        VkPipelineStageFlags source_stage,
        VkPipelineStageFlags destination_stage, VkAccessFlags source_access,
        VkAccessFlags destination_access, std::uint32_t mip_levels,
        VkImageAspectFlags aspect) const
    {
        auto barrier = make_vulkan_structure<VkImageMemoryBarrier>(
            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
        barrier.srcAccessMask = source_access;
        barrier.dstAccessMask = destination_access;
        barrier.oldLayout = old_layout;
        barrier.newLayout = new_layout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = aspect;
        barrier.subresourceRange.levelCount = mip_levels;
        barrier.subresourceRange.layerCount = 1;
        vkCmdPipelineBarrier(command, source_stage, destination_stage, 0, 0,
            nullptr, 0, nullptr, 1, &barrier);
    }

    std::shared_ptr<GlesDepth24Attachment> VulkanGlesRenderer::create_depth24(
        std::uint32_t width, std::uint32_t height)
    {
        return create_depth_stencil(depth24_format_, width, height);
    }

    std::shared_ptr<GlesStencil8Attachment> VulkanGlesRenderer::create_stencil8(
        std::uint32_t width, std::uint32_t height)
    {
        return create_depth_stencil(stencil8_format_, width, height);
    }

    GlesDepthStencilAttachment VulkanGlesRenderer::create_depth24_stencil8(
        std::uint32_t width, std::uint32_t height)
    {
        const auto attachment = create_depth_stencil(depth24_stencil8_format_, width, height);
        return { attachment, attachment };
    }

    std::shared_ptr<VulkanGlesRenderer::DepthStencil> VulkanGlesRenderer::create_depth_stencil(
        const DepthStencilFormat& format, std::uint32_t width, std::uint32_t height)
    {
        if (format.format == VK_FORMAT_UNDEFINED || width == 0 || height == 0 ||
            width > format.maximum_extent.width || height > format.maximum_extent.height)
            return {};
        const std::lock_guard lock { mutex_ };
        try {
            auto attachment = std::make_shared<DepthStencil>(*this, format,
                create_image(width, height, format.usage, false, false,
                    format.format, format.aspects));
            std::erase_if(depth_stencil_allocations_, [](const auto& entry) {
                return entry.first.expired();
            });
            depth_stencil_allocations_.emplace_back(
                attachment->image.allocation_owner, attachment->image.allocation_size);
            return attachment;
        } catch (const std::exception&) {
            return {};
        }
    }

    void VulkanGlesRenderer::prepare_depth_transfer(
        CommandSlot& slot, const DepthStencil& attachment, VkImageLayout target)
    {
        // Keep the image alive if a submitted operation does not complete
        // before the caller returns and destroys the renderbuffer.
        slot.depth_stencil_allocations.push_back(attachment.image.allocation_owner);
        const bool initialized = attachment.layout != VK_IMAGE_LAYOUT_UNDEFINED;
        const VkAccessFlags previous = attachment.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
            ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
        const VkAccessFlags next = target == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
            ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT;
        transition_image(slot.command, attachment.image.image, attachment.layout, target,
            initialized ? VK_PIPELINE_STAGE_TRANSFER_BIT : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, initialized ? previous : VkAccessFlags { },
            next, 1, attachment.format.aspects);
    }

    VulkanGlesRenderer::CommandSlot& VulkanGlesRenderer::clear_depth_stencil(
        DepthStencil& attachment,
        VkImageAspectFlagBits aspect, VkClearDepthStencilValue value)
    {
        begin_commands();
        end_render_pass();
        auto& slot = command_slot();
        constexpr auto target_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        prepare_depth_transfer(slot, attachment, target_layout);
        const VkImageSubresourceRange range { aspect, 0, 1, 0, 1 };
        vkCmdClearDepthStencilImage(slot.command, attachment.image.image, target_layout,
            &value, 1, &range);
        submit_commands(false);
        attachment.layout = target_layout;
        return slot;
    }

    bool VulkanGlesRenderer::clear_depth24(DepthStencil& attachment, float depth)
    {
        const auto sample = GlesDepth24Attachment::quantize(depth);
        if (!sample)
            return false;
        const std::lock_guard lock { mutex_ };
        try {
            // The largest binary32 spacing below 1 is smaller than a D24
            // step. Rounding each normalized D24 code to binary32 therefore
            // preserves distinct codes in a D32_SFLOAT backing. Any future
            // draw path using this backing must quantize fragment depth before
            // both the depth comparison and the write.
            auto& slot = clear_depth_stencil(attachment, VK_IMAGE_ASPECT_DEPTH_BIT,
                { GlesDepth24Attachment::normalized(*sample), 0 });
            wait_for_slot(slot);
            attachment.uniform_depth = GlesDepth24Attachment::normalized(*sample);
            attachment.partial.depth.reset();
            return true;
        } catch (const std::exception&) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return false;
        }
    }

    bool VulkanGlesRenderer::clear_stencil8(
        DepthStencil& attachment, std::uint8_t value, std::uint8_t mask)
    {
        if (!mask)
            return true;
        const std::lock_guard lock { mutex_ };
        try {
            if (attachment.partial.stencil && mask != 0xff)
                return attachment.partial.stencil->clear_stencil(value, mask);
            const auto uniform = static_cast<std::uint8_t>(
                (attachment.uniform_stencil.value_or(0) & ~mask) | (value & mask));
            auto& slot = clear_depth_stencil(attachment, VK_IMAGE_ASPECT_STENCIL_BIT,
                { 0.0F, uniform });
            wait_for_slot(slot);
            attachment.uniform_stencil = uniform;
            attachment.partial.stencil.reset();
            return true;
        } catch (const std::exception&) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return false;
        }
    }

    std::optional<float> VulkanGlesRenderer::read_depth24(
        DepthStencil& attachment, std::uint32_t x, std::uint32_t y)
    {
        const std::lock_guard lock { mutex_ };
        if (attachment.partial.depth)
            return attachment.partial.depth->read(x, y);
        if (!attachment.uniform_depth)
            return std::nullopt;
        const auto word = read_depth_stencil(attachment, VK_IMAGE_ASPECT_DEPTH_BIT, x, y);
        if (!word)
            return std::nullopt;
        if (attachment.format.format == VK_FORMAT_D32_SFLOAT ||
            attachment.format.format == VK_FORMAT_D32_SFLOAT_S8_UINT)
            return std::bit_cast<float>(*word);
        // Vulkan copies packed D24 or the depth plane of D24S8 as X8_D24.
        return GlesDepth24Attachment::normalized(*word & GlesDepth24Attachment::maximum_sample);
    }

    std::optional<std::uint8_t> VulkanGlesRenderer::read_stencil8(
        DepthStencil& attachment, std::uint32_t x, std::uint32_t y)
    {
        const std::lock_guard lock { mutex_ };
        if (attachment.partial.stencil)
            return attachment.partial.stencil->read_stencil(x, y);
        if (!attachment.uniform_stencil)
            return std::nullopt;
        const auto word = read_depth_stencil(attachment, VK_IMAGE_ASPECT_STENCIL_BIT, x, y);
        if (!word)
            return std::nullopt;
        return static_cast<std::uint8_t>(*word);
    }

    std::optional<std::uint32_t> VulkanGlesRenderer::read_depth_stencil(
        DepthStencil& attachment, VkImageAspectFlagBits aspect,
        std::uint32_t x, std::uint32_t y)
    {
        if (!(attachment.format.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
            x >= attachment.image.width || y >= attachment.image.height)
            return std::nullopt;
        try {
            begin_commands();
            end_render_pass();
            auto& slot = command_slot();
            if (!slot.depth_stencil_readback.buffer)
                slot.depth_stencil_readback = create_buffer(sizeof(std::uint32_t),
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            constexpr auto target_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            prepare_depth_transfer(slot, attachment, target_layout);
            VkBufferImageCopy copy { };
            copy.imageSubresource = { aspect, 0, 0, 1 };
            copy.imageOffset = { static_cast<std::int32_t>(x), static_cast<std::int32_t>(y), 0 };
            copy.imageExtent = { 1, 1, 1 };
            vkCmdCopyImageToBuffer(slot.command, attachment.image.image, target_layout,
                slot.depth_stencil_readback.buffer, 1, &copy);
            auto barrier = make_vulkan_structure<VkBufferMemoryBarrier>(
                VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
            barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            barrier.buffer = slot.depth_stencil_readback.buffer;
            barrier.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(slot.command, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_PIPELINE_STAGE_HOST_BIT, 0, 0, nullptr, 1, &barrier, 0, nullptr);
            submit_commands(false, PerfSubmitReason::CpuReadback);
            attachment.layout = target_layout;
            wait_for_slot(slot);
            if (aspect == VK_IMAGE_ASPECT_STENCIL_BIT) {
                std::uint8_t value;
                download(slot.depth_stencil_readback, &value, sizeof(value), PerfSurfaceKind::GlesRenderTarget);
                return value;
            }
            std::uint32_t word;
            download(slot.depth_stencil_readback, &word, sizeof(word), PerfSurfaceKind::GlesRenderTarget);
            return word;
        } catch (const std::exception&) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return std::nullopt;
        }
    }

    bool VulkanGlesRenderer::synchronize(DisplayFrame& frame,
        GlesRenderTargetKey target,
        std::optional<HostRectangle>* readback_damage, ReadbackStamp* stamp)
    {
        return synchronize_impl(frame, target, readback_damage, stamp,
            nullptr, nullptr, PerfCpuMapReason::GpuReadback);
    }

    bool VulkanGlesRenderer::capture_readback(HostSurface& surface,
        HostSurface::CpuSnapshot& snapshot, ReadbackStamp& stamp,
        PerfCpuMapReason reason, std::optional<HostRectangle>* readback_damage)
    {
        if (!surface.work_succeeded(gles_executing_work_sequence()))
            return false;
#if defined(__ANDROID__)
        // The prepared texture fallback can run inside a shared EGL draw.
        // A newer CPU image needs no native acknowledgement. In particular,
        // don't submit unrelated deferred imports in synchronize_impl().
        if (reason == PerfCpuMapReason::SoftwareFallback && !surface.generations().gpu_newer()) {
            const auto mapping = surface.map_cpu(false, reason);
            if (mapping.generation() > mapping.gpu_generation() && !mapping.needs_full_readback()) {
                const auto& frame = mapping.frame();
                snapshot.cpu_generation = mapping.generation();
                snapshot.gpu_generation = mapping.gpu_generation();
                snapshot.needs_full_readback = false;
                snapshot.frame = { frame.width, frame.height, frame.sequence, frame.pixels };
                stamp = {};
                if (readback_damage)
                    readback_damage->reset();
                last_failure_reason_.store(PerfFallbackReason::None, std::memory_order_relaxed);
                return true;
            }
        }
#endif
        return synchronize_impl(snapshot.frame, surface.key(), readback_damage,
            &stamp, &surface, &snapshot, reason);
    }

    bool VulkanGlesRenderer::synchronize_impl(DisplayFrame& frame,
        GlesRenderTargetKey target,
        std::optional<HostRectangle>* readback_damage, ReadbackStamp* stamp,
        HostSurface* source, HostSurface::CpuSnapshot* snapshot,
        PerfCpuMapReason reason)
    {
        if (stamp)
            *stamp = { };
        if (readback_damage != nullptr)
            readback_damage->reset();
        std::unique_lock lock { mutex_ };
        collect_readbacks();
        try {
            flush_imports();
        } catch (...) {
            last_failure_reason_.store(PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return false;
        }
        last_failure_reason_.store(
            PerfFallbackReason::None, std::memory_order_relaxed);
        const auto found = targets_.find(target);

        // Match the native dirty baseline to the CPU pixels atomically with
        // respect to other native readback acknowledgements. The established
        // order is renderer -> short surface lock; neither spans a GPU wait.
        std::optional<HostSurface::CpuMapping> mapping;
        if (source) {
            mapping.emplace(source->map_cpu(false, reason));
            snapshot->cpu_generation = mapping->generation();
            snapshot->gpu_generation = mapping->gpu_generation();
            snapshot->needs_full_readback = mapping->needs_full_readback();
            if (snapshot->needs_full_readback &&
                (found == targets_.end() || !found->second.valid))
                return false;
        }

        std::optional<HostRectangle> native_damage;
        bool full_replacement = false;
        // A completed CPU write supersedes the older native image, even if
        // that image still has unacknowledged damage awaiting a later upload.
        const bool cpu_newer =
            snapshot && snapshot->cpu_generation > snapshot->gpu_generation;
        if (!cpu_newer && found != targets_.end() && found->second.valid) {
            const auto& surface = found->second;
            const bool require_full = snapshot &&
                (surface.direct_read_since_cache || snapshot->needs_full_readback);
            const bool stale_cpu_cache = snapshot &&
                snapshot->cpu_generation < snapshot->gpu_generation;
            if (surface.dirty || stale_cpu_cache || require_full) {
                // A direct-frame read can clear damage without refreshing
                // the matching HostSurface cache. Rebuild that cache in full.
                const HostRectangle full_damage {
                    0, 0, surface.image.width, surface.image.height
                };
                native_damage = require_full
                    ? full_damage : surface.dirty.value_or(full_damage);
                full_replacement = *native_damage == full_damage;
            }
        }

        if (mapping) {
            const auto& baseline = std::as_const(*mapping).frame();
            const auto pixel_count = baseline.pixels.size();
            frame = { baseline.width, baseline.height, baseline.sequence, { } };
            if (!full_replacement)
                frame.pixels = baseline.pixels;
            mapping.reset();
            if (full_replacement)
                frame.pixels.resize(pixel_count);
        }
        if (!native_damage)
            return true;

        auto& surface = found->second;
        if (frame.width != surface.image.width ||
            frame.height != surface.image.height ||
            frame.pixels.size() !=
                static_cast<std::size_t>(frame.width) * frame.height) {
            last_failure_reason_.store(
                PerfFallbackReason::InvalidTarget, std::memory_order_relaxed);
            return false;
        }

        const ReadbackStamp captured {
            renderer_incarnation_, surface.incarnation, surface.revision
        };
        std::shared_ptr<ReadbackTransfer> transfer;
        try {
            const auto& damage = *native_damage;
            if (readback_damage != nullptr)
                *readback_damage = damage;
            const auto damage_pixels =
                static_cast<std::size_t>(damage.width) * damage.height;
            const auto damage_bytes = static_cast<VkDeviceSize>(damage_pixels) *
                                      sizeof(std::uint32_t);
            constexpr VkDeviceSize readback_budget = 64U * mebibyte;
            constexpr VkDeviceSize source_budget = 128U * mebibyte;
            constexpr std::size_t maximum_readbacks = 64;
            const auto capacity = std::max<VkDeviceSize>(damage_bytes, 4096U);
            const auto source_bytes = surface.image.allocation_size;
            if (readbacks_.size() >= maximum_readbacks ||
                capacity > readback_budget ||
                readback_bytes_ > readback_budget - capacity ||
                source_bytes > source_budget ||
                readback_source_bytes_ > source_budget - source_bytes) {
                last_failure_reason_.store(PerfFallbackReason::BackendFailure,
                    std::memory_order_relaxed);
                return false;
            }
            transfer = std::make_shared<ReadbackTransfer>();
            const auto remaining_bytes = readback_budget - readback_bytes_;
            if (readback_download_.size >= capacity &&
                readback_download_.size <= remaining_bytes) {
                transfer->download = std::move(readback_download_);
            } else {
                readback_download_ = { };
                transfer->download = create_buffer(capacity,
                    VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                    VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,
                    VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
            }
            transfer->source = surface.image.allocation_owner;
            transfer->bytes = transfer->download.size;
            transfer->source_bytes = source_bytes;
            // Register ownership before recording any GPU use. Cancellation or
            // a failed wait cannot free a GPU-visible buffer/image prematurely.
            readbacks_.push_back(transfer);
            readback_bytes_ += transfer->bytes;
            readback_source_bytes_ += source_bytes;
            begin_commands();
            snapshot_guest_target(surface);
            end_render_pass();
            auto& commands = command_slot();
            if (surface.layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                VkPipelineStageFlags source_stage =
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                VkAccessFlags source_access { };
                if (surface.layout ==
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                    source_stage =
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                    source_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                } else if (surface.layout ==
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL ||
                           surface.layout ==
                               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                    source_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                    source_access =
                        surface.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                            ? VK_ACCESS_TRANSFER_WRITE_BIT
                            : VK_ACCESS_TRANSFER_READ_BIT;
                } else if (surface.layout ==
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    source_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                    source_access = VK_ACCESS_SHADER_READ_BIT;
                }
                transition_image(commands.command, surface.image.image,
                    surface.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    source_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, source_access,
                    VK_ACCESS_TRANSFER_READ_BIT);
            }
            VkBufferImageCopy copy { };
            copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            copy.imageSubresource.layerCount = 1;
            copy.imageOffset = { damage.x, damage.y, 0 };
            copy.imageExtent = { damage.width, damage.height, 1 };
            vkCmdCopyImageToBuffer(commands.command, surface.image.image,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, transfer->download.buffer,
                1, &copy);
            auto host_barrier = make_vulkan_structure<VkBufferMemoryBarrier>(
                VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER);
            host_barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            host_barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            host_barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            host_barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            host_barrier.buffer = transfer->download.buffer;
            host_barrier.size = VK_WHOLE_SIZE;
            vkCmdPipelineBarrier(commands.command,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                0, nullptr, 1, &host_barrier, 0, nullptr);
            surface.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            const auto kind = surface.kind;
            submit_commands(false, PerfSubmitReason::CpuReadback);
            transfer->completion = last_submission_;
            lock.unlock();
            require_success(transfer->completion->wait(fence_timeout_nanoseconds),
                "vkWaitForFences(readback)");
            if (damage.x == 0 && damage.width == frame.width) {
                // Full rows have the same packed layout in the download
                // buffer and CPU frame; no intermediate pixel copy is needed.
                download(transfer->download,
                    frame.pixels.data() +
                        static_cast<std::size_t>(damage.y) * frame.width,
                    static_cast<std::size_t>(damage_bytes), kind);
            } else {
                const auto bytes = mapped_download(transfer->download,
                    static_cast<std::size_t>(damage_bytes), kind);
                const auto row_bytes =
                    static_cast<std::size_t>(damage.width) * sizeof(std::uint32_t);
                for (std::uint32_t row = 0; row < damage.height; ++row) {
                    const auto destination = static_cast<std::size_t>(
                        static_cast<std::uint32_t>(damage.y) + row) *
                        frame.width + static_cast<std::uint32_t>(damage.x);
                    std::memcpy(frame.pixels.data() + destination,
                        bytes.data() + static_cast<std::size_t>(row) * row_bytes,
                        row_bytes);
                }
            }
            if (stamp)
                *stamp = captured;
            else
                acknowledge_target_readback(target, captured, false);
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            // After submission, the transfer registry owns actual resources
            // until the exact fence signals. Do not wait on the renderer lock,
            // reset later commands, or touch a Target that may now be reused.
            if (!lock.owns_lock())
                return false;
            discard_commands();
            for (auto& [key, texture] : texture_cache_) {
                static_cast<void>(key);
                texture.revision = 0;
            }
            return false;
        }
    }

    void VulkanGlesRenderer::acknowledge_readback(
        GlesRenderTargetKey target, const ReadbackStamp& stamp)
    {
        acknowledge_target_readback(target, stamp, true);
    }

    void VulkanGlesRenderer::acknowledge_target_readback(
        GlesRenderTargetKey target, const ReadbackStamp& stamp,
        bool cache_committed)
    {
        if (stamp.renderer != renderer_incarnation_)
            return;
        // This is advisory cache/dirty bookkeeping, including core result
        // consumption. Do not wait behind legacy driver work holding this
        // mutex across a GPU slot wait; retaining dirty is safe and retryable.
        std::unique_lock lock { mutex_, std::try_to_lock };
        if (!lock.owns_lock())
            return;
        const auto found = targets_.find(target);
        if (found != targets_.end() &&
            found->second.incarnation == stamp.target &&
            found->second.revision == stamp.revision) {
            found->second.dirty.reset();
            found->second.direct_read_since_cache = !cache_committed;
            // A completed readback can be acknowledged while a later batch
            // only changes this image's layout. Keep that acknowledgement.
            for (auto& snapshot : guest_snapshots_) {
                if (snapshot.target == &found->second &&
                    snapshot.revision == stamp.revision) {
                    snapshot.dirty.reset();
                    snapshot.direct_read_since_cache = !cache_committed;
                    break;
                }
            }
        }
    }

    bool VulkanGlesRenderer::flush(GlesRenderTargetKey target)
    {
        // Linearize an idle flush at the recording flag. Writers set it before
        // recording commands and clear it only after submission or discard.
        // Leave failure bookkeeping on the serialized path.
        if (flush_is_clean()) {
            performance_counters().record_gles_sync(PerfGlesSync::CleanElided);
            return true;
        }
        std::lock_guard lock { mutex_ };
        last_failure_reason_.store(
            PerfFallbackReason::None, std::memory_order_relaxed);
        if (!targets_.contains(target) && !imports_pending())
            return true;
        try {
            submit_commands(false, PerfSubmitReason::GlesSync);
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            discard_commands();
            return false;
        }
    }

    bool VulkanGlesRenderer::finish(GlesRenderTargetKey target)
    {
        return finish_commands(PerfSubmitReason::GlesSync, target);
    }

    bool VulkanGlesRenderer::insert_fence(
        GlesRenderTargetKey, FenceProbe& probe)
    {
        // A deleted framebuffer does not cancel work already on the queue.
        return finish_commands(PerfSubmitReason::GlesSync, std::nullopt, &probe);
    }

    bool VulkanGlesRenderer::finish_commands(PerfSubmitReason reason,
        std::optional<GlesRenderTargetKey> target, FenceProbe* probe)
    {
        std::unique_lock lock { mutex_ };
        last_failure_reason_.store(
            PerfFallbackReason::None, std::memory_order_relaxed);
        if (target && !targets_.contains(*target) && !imports_pending())
            return true;
        try {
            submit_commands(false, reason, VK_NULL_HANDLE, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_NULL_HANDLE, PerfGlesSync::Finish);
            // All submissions use one serialized queue. Its last fence covers
            // commands earlier in submission order, not an arbitrary observed
            // completion maximum. The shared owner prevents slot reuse from
            // resetting this exact boundary while the worker waits unlocked.
            const auto completion = last_submission_;
            lock.unlock();
            if (probe) {
                *probe = [completion](bool wait) {
                    return !completion ||
                           (wait ? completion->wait(fence_timeout_nanoseconds)
                                 : completion->status()) == VK_SUCCESS;
                };
                return true;
            }
            if (completion)
                require_success(completion->wait(fence_timeout_nanoseconds),
                    "vkWaitForFences");
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            // Accepted submissions still own their slot/resources. A failed
            // outside-lock wait must not reset newer commands or stall core
            // callers by reacquiring the mutex for device-idle recovery.
            if (!lock.owns_lock())
                return false;
            discard_commands();
            return false;
        }
    }

    void VulkanGlesRenderer::invalidate(GlesRenderTargetKey target)
    {
        std::lock_guard lock { mutex_ };
        const auto found = targets_.find(target);
        if (found == targets_.end())
            return;
        if (command_recording_)
            submit_commands(false, PerfSubmitReason::ResourceLifetime);
        // Invalidation retires no allocation or command-slot storage. The next
        // CPU upload uses the tracked image layout and queue-ordered barriers;
        // it need not wait for unrelated submissions before marking this cache
        // invalid. Slot reuse and actual resource retirement wait separately.
        found->second.valid = false;
        found->second.dirty.reset();
    }

    bool VulkanGlesRenderer::release(
        std::span<const GlesRenderTargetKey> targets)
    {
        return retire_resources(0, targets);
    }

    bool VulkanGlesRenderer::release_owner(std::uint64_t owner)
    {
        return owner == 0 || retire_resources(owner, { });
    }

    bool VulkanGlesRenderer::retire_resources(std::uint64_t owner,
        std::span<const GlesRenderTargetKey> selected)
    {
        const PerformanceLatencyScope latency {
            PerfLatencyKind::GlesTargetRelease
        };
        std::lock_guard lock { mutex_ };
        try {
            flush_imports();
        } catch (...) {
            last_failure_reason_.store(PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return false;
        }
        collect_retired_resources();
        if (owner != 0 && std::ranges::any_of(retired_resources_,
                [owner](const auto& entry) {
                    return !entry->detached && (entry->owner == owner ||
                           std::ranges::any_of(entry->targets,
                               [owner](const auto& target) {
                                   return target.first.owner == owner;
                               }));
                }))
            return false;
        const auto owns = [owner](const auto& entry) {
            return entry.first.owner == owner;
        };
        const auto has_target = owner != 0
                                    ? std::ranges::any_of(targets_, owns)
                                    : std::ranges::any_of(selected,
                                          [this](const auto key) {
                                              return targets_.contains(key);
                                          });
        if (!has_target &&
            (owner == 0 || !std::ranges::any_of(texture_cache_, owns)))
            return true;
        if (retired_resources_.size() >= GlesRendererOwner::maximum_namespaces)
            return false;

        std::shared_ptr<RetiredResources> retired;
        try {
            retired = std::make_shared<RetiredResources>();
            retired->owner = owner;
            // Retain native objects through the exact queue submission before
            // detaching their names. Partial failures remain quarantined.
            retired_resources_.push_back(retired);
            submit_commands(false, PerfSubmitReason::ResourceLifetime);
            retired->completion = last_submission_;
            const auto add_bytes = [&retired](VkDeviceSize bytes) {
                constexpr auto maximum =
                    std::numeric_limits<VkDeviceSize>::max();
                retired->bytes = bytes > maximum - retired->bytes
                                     ? maximum
                                     : retired->bytes + bytes;
            };
            const auto detach_target = [&](auto entry) {
                add_bytes(target_allocation_size(entry->second));
                retired->targets.insert(targets_.extract(entry));
            };
            if (owner != 0) {
                for (auto entry = targets_.begin(); entry != targets_.end();) {
                    if (entry->first.owner == owner)
                        detach_target(entry++);
                    else
                        ++entry;
                }
                for (auto entry = texture_cache_.begin();
                    entry != texture_cache_.end();) {
                    if (entry->first.owner != owner) {
                        ++entry;
                        continue;
                    }
                    const auto bytes = entry->second.image.allocation_size;
                    add_bytes(bytes);
                    texture_cache_bytes_ -= std::min(texture_cache_bytes_, bytes);
                    retired->textures.insert(texture_cache_.extract(entry++));
                }
            } else {
                for (const auto key : selected) {
                    const auto entry = targets_.find(key);
                    if (entry != targets_.end())
                        detach_target(entry);
                }
            }
            // Queue order protects all earlier uses. Reclaim only after the
            // retained fence signals, without holding up subsequent host work.
            retired->detached = true;
            collect_retired_resources();
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            // The installed record or original maps retain resources on every
            // failure. Do not reset later commands, wait idle under the mutex,
            // recycle names, or release the caller's quarantine credit.
            return false;
        }
    }

    void VulkanGlesRenderer::record_panel_draw(Target& target,
        std::uint32_t image_index, DisplayOrientation orientation,
        std::uint8_t backlight)
    {
        DisplayGeometry geometry { target.image.width, target.image.height };
        if (is_landscape(orientation))
            std::swap(geometry.width, geometry.height);
        const auto fit = fit_display_viewport(geometry,
            { presentation_extent_.width, presentation_extent_.height });
        const HostRectangle viewport { fit.x, fit.y, fit.width, fit.height };
        // Same corner mapping as encode_copy, with the host vertex
        // shader's Y inversion. Clear the entire attachment to opaque
        // black and blend only inside the fitted viewport.
        using UV = std::array<float, 2>;
        std::array<UV, 4> uv { UV { 0, 0 }, UV { 1, 0 }, UV { 0, 1 },
            UV { 1, 1 } };
        switch (orientation) {
        case DisplayOrientation::Portrait:
            break;
        case DisplayOrientation::LandscapeLeft:
            uv = { uv[2], uv[0], uv[3], uv[1] };
            break;
        case DisplayOrientation::LandscapeRight:
            uv = { uv[1], uv[3], uv[0], uv[2] };
            break;
        case DisplayOrientation::PortraitUpsideDown:
            uv = { uv[3], uv[2], uv[1], uv[0] };
            break;
        }
        constexpr std::array<float, 4> white { 1, 1, 1, 1 };
        const std::array<GpuVertex, 6> vertices { GpuVertex { { -1, 1, 0, 1 },
                                                      white, uv[0] },
            GpuVertex { { 1, 1, 0, 1 }, white, uv[1] },
            GpuVertex { { -1, -1, 0, 1 }, white, uv[2] },
            GpuVertex { { -1, -1, 0, 1 }, white, uv[2] },
            GpuVertex { { 1, 1, 0, 1 }, white, uv[1] },
            GpuVertex { { 1, -1, 0, 1 }, white, uv[3] } };
        Target output;
        output.framebuffer = panel_framebuffers_[image_index];
        if (!draw_host_texture(target, output, { },
                { presentation_extent_.width, presentation_extent_.height },
                vertices, viewport, viewport,
                backlight == 255 ? HostCompositeMode::Copy
                                 : HostCompositeMode::ConstantAlphaCrossfade,
                backlight, panel_sampler_, false, std::nullopt, true))
            throw std::runtime_error { "Panel draw failed" };
        end_render_pass();
    }

    void VulkanGlesRenderer::record_panel_blit(
        Target& target, std::uint32_t image_index)
    {
        begin_commands();
        end_render_pass();
        auto& commands = command_slot();
        if (target.layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
            VkPipelineStageFlags source_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkAccessFlags source_access =
                target.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
                    ? VK_ACCESS_TRANSFER_WRITE_BIT
                    : VK_ACCESS_TRANSFER_READ_BIT;
            if (target.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                source_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                source_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            } else if (target.layout ==
                       VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                source_stage = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                source_access = VK_ACCESS_SHADER_READ_BIT;
            }
            transition_image(commands.command, target.image.image,
                target.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                source_stage, VK_PIPELINE_STAGE_TRANSFER_BIT, source_access,
                VK_ACCESS_TRANSFER_READ_BIT);
            target.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        const auto previous_layout = presentation_layouts_[image_index];
        transition_image(commands.command, presentation_images_[image_index],
            previous_layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            previous_layout == VK_IMAGE_LAYOUT_UNDEFINED
                ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT
                : VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
        const auto viewport =
            fit_display_viewport({ target.image.width, target.image.height },
                { presentation_extent_.width, presentation_extent_.height });
        if (viewport.x != 0 || viewport.y != 0 ||
            viewport.width != presentation_extent_.width ||
            viewport.height != presentation_extent_.height) {
            const VkClearColorValue black { { 0.0F, 0.0F, 0.0F, 1.0F } };
            const VkImageSubresourceRange full_color {
                VK_IMAGE_ASPECT_COLOR_BIT, 0U, 1U, 0U, 1U
            };
            vkCmdClearColorImage(commands.command,
                presentation_images_[image_index],
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &black, 1U, &full_color);
            // Order the overlapping clear and blit on transfer-only surfaces.
            transition_image(commands.command, presentation_images_[image_index],
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
        }
        VkImageBlit blit { };
        blit.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.srcSubresource.layerCount = 1;
        blit.srcOffsets[1] = { static_cast<std::int32_t>(target.image.width),
            static_cast<std::int32_t>(target.image.height), 1 };
        blit.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        blit.dstSubresource.layerCount = 1;
        blit.dstOffsets[0] = { viewport.x, viewport.y, 0 };
        blit.dstOffsets[1] = { viewport.x +
                                   static_cast<std::int32_t>(viewport.width),
            viewport.y + static_cast<std::int32_t>(viewport.height), 1 };
        vkCmdBlitImage(commands.command, target.image.image,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            presentation_images_[image_index],
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
            presentation_filter_);
        transition_image(commands.command, presentation_images_[image_index],
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            0);
    }

    HostGraphicsDevice::PresentResult VulkanGlesRenderer::present_target(
        HostSurface& surface, std::chrono::nanoseconds nominal_period,
        DisplayOrientation orientation, std::uint8_t backlight,
        std::unique_lock<std::mutex>& lock, std::chrono::steady_clock::time_point deadline,
        std::chrono::steady_clock::time_point* submitted_at)
    {
        // A failed guest flush has already discarded its recording. No
        // swapchain image or presentation slot needs recovery yet.
        try {
            submit_commands(false, PerfSubmitReason::Presentation);
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return PresentResult::Failed;
        }
        if (presentation_swapchain_ == VK_NULL_HANDLE ||
            presentation_images_.empty()) {
            last_failure_reason_.store(PerfFallbackReason::VulkanUnavailable,
                std::memory_order_relaxed);
            return PresentResult::Failed;
        }
        if (!panel_pass_ &&
            (orientation != DisplayOrientation::Portrait || backlight != 255))
            return PresentResult::Failed;

        // present_mutex_ pins both this slot and the swapchain through
        // acquisition and capture. Guest submissions rotate only guest slots.
        // Finish all bounded slot waits before acquiring an image.
        using namespace std::chrono;
        const auto remaining = [&] {
            return duration_cast<nanoseconds>(deadline - steady_clock::now()).count();
        };
        auto& reserved = command_slots_[present_slot_index_];
        if (!try_wait_for_slot(reserved)) {
            auto fence = reserved.fence;
            lock.unlock();
            const auto budget = remaining();
            const auto status = budget > 0 ? fence->wait(static_cast<std::uint64_t>(budget)) : VK_TIMEOUT;
            lock.lock();
            if (status == VK_TIMEOUT)
                return PresentResult::Skipped;
            require_success(status, "vkWaitForFences(present)");
            if (!try_wait_for_slot(reserved))
                return PresentResult::Skipped;
        }
        std::uint32_t image_index { };
        VkResult acquired;
        {
            const PerformanceLatencyScope latency { PerfLatencyKind::Acquire };
            const auto budget = std::max<std::int64_t>(remaining(), 0);
            lock.unlock();
            acquired = vkAcquireNextImageKHR(device_, presentation_swapchain_,
                static_cast<std::uint64_t>(budget), acquire_semaphore_, VK_NULL_HANDLE,
                &image_index);
            lock.lock();
        }
        const auto recover_for_retry = [&](VkResult reason) {
            bool rebuilt;
            if (reason == VK_ERROR_SURFACE_LOST_KHR) {
                rebuilt = recreate_presentation_surface();
            } else {
                require_success(wait_device_idle(), "vkDeviceWaitIdle");
                rebuilt = create_presentation_swapchain();
            }
            if (rebuilt)
                return PresentResult::Skipped;
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return PresentResult::Failed;
        };
        if (acquired == VK_ERROR_SURFACE_LOST_KHR ||
            acquired == VK_ERROR_OUT_OF_DATE_KHR)
            return recover_for_retry(acquired);
        if (acquired == VK_TIMEOUT || acquired == VK_NOT_READY)
            return PresentResult::Skipped;
        if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return PresentResult::Failed;
        }
        if (image_index >= presentation_images_.size())
            throw std::runtime_error { "Invalid swapchain image index" };

        // Acquire before copying the CPU shadow so timeouts cost no upload.
        lock.unlock();
        auto preparation = capture_surface_preparation(
            surface, PerfCpuMapReason::NativePresent);
        lock.lock();
        // Flush any guest batch started while unlocked. A fresh presenter
        // slot fits the entire upload and single panel draw without rotating.
        submit_commands(false, PerfSubmitReason::Presentation);
        bool valid;
        {
            // This scope owns the reserved slot only until submit succeeds.
            // It must unwind before mutex_ can be released to guest recording.
            struct PresentationRecording {
                VulkanGlesRenderer& renderer;
                CommandSlot& slot;
                TargetSnapshot snapshot { };

                ~PresentationRecording()
                {
                    if (!renderer.recording_present_)
                        return;
                    snapshot.restore();
                    static_cast<void>(vkResetCommandBuffer(slot.command, 0));
                    slot.vertex.dirty_end = slot.uniform.dirty_end = slot.staging.dirty_end = 0;
                    slot.used_sets = 0;
                    slot.draw_count = 0;
                    slot.staging_bytes_used = 0;
                    slot.vertex_bytes_used = 0;
                    renderer.command_recording_.store(false, std::memory_order_release);
                    renderer.recording_present_ = false;
                    renderer.render_pass_open_ = false;
                    renderer.render_pass_target_.reset();
                    renderer.render_pass_framebuffer_ = VK_NULL_HANDLE;
                }
            } recording { *this, reserved };
            recording_present_ = true;
            auto& target = prepare_host_surface(surface, preparation.cpu_frame,
                preparation.cpu_generation, preparation.gpu_generation,
                std::move(preparation.cpu_damage), &recording.snapshot);
            valid = target.valid;
            if (!valid) {
                // Consume the acquire signal before swapchain teardown.
                begin_commands();
                submit_commands(false, PerfSubmitReason::Presentation,
                    acquire_semaphore_, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            } else {
                // Encoder::submit may rely on this flush only during recording,
                // never across an unlocked acquire or queue present.
                presentation_submissions_pending_.store(
                    1, std::memory_order_release);
                struct PendingSubmission {
                    std::atomic<std::uint32_t>& count;
                    ~PendingSubmission()
                    {
                        count.store(0, std::memory_order_release);
                    }
                } pending { presentation_submissions_pending_ };
                end_render_pass();
                target.last_use_serial = batch_sequence_;
                if (panel_pass_)
                    record_panel_draw(target, image_index, orientation, backlight);
                else
                    record_panel_blit(target, image_index);
                // Reuse the acquire semaphore only after this slot retires.
                submit_commands(false, PerfSubmitReason::Presentation,
                    acquire_semaphore_,
                    panel_pass_ ? VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT
                                : VK_PIPELINE_STAGE_TRANSFER_BIT,
                    presentation_render_finished_[image_index]);
                presentation_layouts_[image_index] =
                    VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
                std::swap(reserved.image_available, acquire_semaphore_);
            }
        }
        if (!valid) {
            lock.unlock();
            const auto idle = wait_submitted_work();
            lock.lock();
            require_success(idle, "vkDeviceWaitIdle");
            destroy_presentation_swapchain();
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return PresentResult::Failed;
        }
        const auto render_finished = presentation_render_finished_[image_index];
        lock.unlock();
        surface.mark_gpu_synchronized(preparation.cpu_generation);
        auto present = make_vulkan_structure<VkPresentInfoKHR>(
            VK_STRUCTURE_TYPE_PRESENT_INFO_KHR);
        present.waitSemaphoreCount = 1;
        present.pWaitSemaphores = &render_finished;
        present.swapchainCount = 1;
        present.pSwapchains = &presentation_swapchain_;
        present.pImageIndices = &image_index;
        VkResult result { };
        {
            const PerformanceLatencyScope latency {
                PerfLatencyKind::QueuePresent
            };
            result = presentation_timing_.present(
                queue_, present, nominal_period, queue_mutex_, submitted_at);
        }
        lock.lock();
        if (observed_pipelines_ != pipelines_.size()) {
            observed_pipelines_ = pipelines_.size();
            stable_frames_ = 0;
        } else if (stable_frames_ < 60 && ++stable_frames_ == 60) {
            checkpoint_pipeline_cache(&lock);
        }
        // No frame was accepted. Return ownership to the bounded presenter
        // retry loop, including when consecutive surfaces are lost.
        if (result == VK_ERROR_SURFACE_LOST_KHR ||
            result == VK_ERROR_OUT_OF_DATE_KHR)
            return recover_for_retry(result);
        if (result == VK_SUBOPTIMAL_KHR ||
            (result == VK_SUCCESS && acquired == VK_SUBOPTIMAL_KHR)) {
#if defined(__ANDROID__)
            // Android can report SUBOPTIMAL on every frame when the compositor
            // handles rotation. Rebuilding an identical swapchain would stall
            // the GPU without changing the transform.
            VkSurfaceCapabilitiesKHR caps { };
            if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical_device_,
                    presentation_surface_, &caps) == VK_SUCCESS &&
                (caps.supportedTransforms & VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR) &&
                caps.currentTransform != VK_SURFACE_TRANSFORM_IDENTITY_BIT_KHR &&
                caps.currentExtent.width == presentation_extent_.width &&
                caps.currentExtent.height == presentation_extent_.height)
                return PresentResult::Queued;
#endif
            require_success(wait_device_idle(), "vkDeviceWaitIdle");
            const auto recreated = create_presentation_swapchain();
            if (!recreated) {
                last_failure_reason_.store(PerfFallbackReason::BackendFailure,
                    std::memory_order_relaxed);
            }
            // VK_SUBOPTIMAL_KHR still accepted this frame. Report that outcome
            // even if preparing the next swapchain fails.
            return PresentResult::Queued;
        }
        if (result != VK_SUCCESS) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return PresentResult::Failed;
        }
        return PresentResult::Queued;
    }

    VulkanGlesRenderer::Target& VulkanGlesRenderer::prepare_host_surface(
        HostSurface& surface, const DisplayFrame& cpu_frame,
        std::uint64_t cpu_generation, std::uint64_t gpu_generation,
        std::vector<HostRectangle> cpu_damage, TargetSnapshot* snapshot)
    {
        const auto descriptor = surface.descriptor();
        auto& target =
            ensure_target(surface.key(), descriptor.width, descriptor.height);
        if (snapshot)
            *snapshot = TargetSnapshot::capture(target);
        // A stale CPU shadow must never overwrite a newer native image.
        if (cpu_generation < gpu_generation || target.current_for({ cpu_generation, gpu_generation }) ||
            cpu_frame.width != descriptor.width ||
            cpu_frame.height != descriptor.height ||
            cpu_frame.pixels.size() !=
                static_cast<std::size_t>(descriptor.width) *
                    descriptor.height) {
            if (target.kind != descriptor.kind) {
                snapshot_guest_target(target);
                target.kind = descriptor.kind;
            }
            return target;
        }
        const auto full_rectangle =
            HostRectangle { 0, 0, descriptor.width, descriptor.height };
        std::vector<HostRectangle> upload_rectangles { full_rectangle };
        if (target.valid && target.cpu_generation != 0) {
            const auto valid_rectangle = [&descriptor](
                                             HostRectangle rectangle) {
                return rectangle.x >= 0 && rectangle.y >= 0 &&
                       rectangle.width != 0 && rectangle.height != 0 &&
                       rectangle.width <= descriptor.width &&
                       rectangle.height <= descriptor.height &&
                       static_cast<std::uint32_t>(rectangle.x) <=
                           descriptor.width - rectangle.width &&
                       static_cast<std::uint32_t>(rectangle.y) <=
                           descriptor.height - rectangle.height;
            };
            if (!cpu_damage.empty() &&
                std::ranges::all_of(cpu_damage, valid_rectangle)) {
                upload_rectangles = std::move(cpu_damage);
            }
        }
        const auto full_upload = upload_rectangles.size() == 1 &&
                                 upload_rectangles.front() == full_rectangle;
#if defined(__ANDROID__)
        // Blank layers and full CPU clears need no staging arena or slot
        // rotation. Record the clear in the caller's existing command batch.
        if (full_upload && cpu_frame.pixels.size() >= 4096) {
            if (const auto color = uniform_argb(cpu_frame.pixels)) {
                begin_commands();
                snapshot_guest_target(target);
                end_render_pass();
                auto command = command_slot().command;
                transition_image(command, target.image.image, target.layout,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT);
                clear_transfer_image(command, target.image.image, *color);
                target.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
                advance_revision(target);
                target.solid_color = color;
                target.kind = descriptor.kind;
                target.cpu_generation = cpu_generation;
                target.valid = true;
                target.dirty.reset();
                target.direct_read_since_cache = false;
                return target;
            }
        }
#endif
        std::size_t upload_pixel_count { };
        for (const auto rectangle : upload_rectangles) {
            const auto rectangle_pixels =
                static_cast<std::size_t>(rectangle.width) * rectangle.height;
            if (rectangle_pixels >
                std::numeric_limits<std::size_t>::max() - upload_pixel_count) {
                return target;
            }
            upload_pixel_count += rectangle_pixels;
        }
        if (upload_pixel_count > std::numeric_limits<std::size_t>::max() / sizeof(std::uint32_t))
            return target;
        const auto byte_count = static_cast<VkDeviceSize>(upload_pixel_count) *
                                sizeof(std::uint32_t);
        const GlesWorkTrace trace { descriptor.kind == PerfSurfaceKind::CoreSurface
            ? (full_upload ? "Vulkan IOSurface upload" : "Vulkan IOSurface patch")
            : (full_upload ? "Vulkan target upload" : "Vulkan target patch") };
        const auto align_staging = [](VkDeviceSize value) {
            return (value + staging_alignment - 1U) & ~(staging_alignment - 1U);
        };
        auto required_end =
            align_staging(command_slot().staging_bytes_used) + byte_count;
        if (command_recording_ &&
            command_slot().staging.buffer != VK_NULL_HANDLE &&
            required_end > command_slot().staging.size) {
            submit_commands(false, PerfSubmitReason::StagingCapacity);
            required_end = byte_count;
        }
        wait_for_slot(command_slot());
        auto& commands = command_slot();
        ensure_buffer(commands.staging,
            std::max(required_end, minimum_staging_arena_bytes),
            VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
        const auto staging_offset = align_staging(commands.staging_bytes_used);
        auto write_offset = staging_offset;
        for (const auto rectangle : upload_rectangles) {
            upload_rectangle(commands.staging, write_offset, cpu_frame.pixels.data(),
                descriptor.width, rectangle, descriptor.kind);
            write_offset += VkDeviceSize { rectangle.width } * rectangle.height * sizeof(std::uint32_t);
        }
        commands.staging_bytes_used = write_offset;

        begin_commands();
        snapshot_guest_target(target);
        target.kind = descriptor.kind;
        end_render_pass();
        // CPU replacement can follow an invalidation without a host fence
        // wait. Include earlier sampling as well as transfer/attachment use,
        // across submissions on this queue, before overwriting this image.
        transition_image(commands.command, target.image.image, target.layout,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
        std::vector<VkBufferImageCopy> copies;
        copies.reserve(upload_rectangles.size());
        VkDeviceSize copy_offset = staging_offset;
        for (const auto rectangle : upload_rectangles) {
            VkBufferImageCopy copy { };
            copy.bufferOffset = copy_offset;
            copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            copy.imageSubresource.layerCount = 1;
            copy.imageOffset = { rectangle.x, rectangle.y, 0 };
            copy.imageExtent = { rectangle.width, rectangle.height, 1 };
            copies.push_back(copy);
            copy_offset += static_cast<VkDeviceSize>(rectangle.width) *
                           rectangle.height * sizeof(std::uint32_t);
        }
        vkCmdCopyBufferToImage(commands.command, commands.staging.buffer,
            target.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            static_cast<std::uint32_t>(copies.size()), copies.data());
        target.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        advance_revision(target);
        target.cpu_generation = cpu_generation;
        target.valid = true;
        // A partial CPU upload preserves newer GPU pixels outside the uploaded
        // rectangle. Keep their conservative damage so a later CPU map can
        // still refresh the shadow; a full upload makes the CPU frame
        // authoritative.
        if (full_upload) {
            target.dirty.reset();
            target.direct_read_since_cache = false;
        }
        return target;
    }

    VulkanGlesRenderer::SurfacePreparation
    VulkanGlesRenderer::capture_surface_preparation(
        HostSurface& surface, PerfCpuMapReason reason)
    {
        SurfacePreparation preparation;
        const auto versions = surface.generations();
        preparation.cpu_generation = versions.cpu;
        preparation.gpu_generation = versions.gpu;
        // A stale CPU shadow cannot supply an upload, even on a target miss.
        if (preparation.cpu_generation < preparation.gpu_generation)
            return preparation;

        const auto descriptor = surface.descriptor();
        {
            std::lock_guard lock { mutex_ };
            const auto target = targets_.find(surface.key());
            if (target != targets_.end() && target->second.current_for(versions) &&
                target->second.image.width == descriptor.width &&
                target->second.image.height == descriptor.height) {
                return preparation;
            }
        }

        {
            const auto mapping = surface.map_cpu(false, reason);
            preparation.cpu_frame = mapping.frame();
        }
        if (preparation.cpu_generation > preparation.gpu_generation)
            preparation.cpu_damage = surface.cpu_damage_rectangles();
        return preparation;
    }

#if defined(__ANDROID__)
    std::shared_ptr<GlesProgramTarget>
    VulkanGlesRenderer::capture_program_target(
        std::shared_ptr<HostSurface> surface, bool inverted_vertical,
        ProgramTargetLoad load)
    {
        ProgramCapture item { std::move(surface), {} };
        capture_android_targets(std::span { &item, 1 }, inverted_vertical, load);
        return std::move(item.image);
    }

    void VulkanGlesRenderer::capture_program_samples(std::span<ProgramCapture> batch)
    {
        capture_android_targets(batch, true, ProgramTargetLoad::Sample);
    }

    std::shared_ptr<GlesProgramTarget> VulkanGlesRenderer::capture_destination(
        const std::shared_ptr<HostSurface>& surface, bool inverted,
        ProgramTargetLoad load, DisplayFrame& baseline,
        std::shared_ptr<GlesProgramScratch>* scratch)
    {
        ProgramCapture item { surface, {} };
        capture_android_targets({ &item, 1 }, inverted, load, &baseline, scratch);
        return std::move(item.image);
    }

    void VulkanGlesRenderer::capture_android_targets(std::span<ProgramCapture> batch,
        bool inverted_vertical, ProgramTargetLoad load, DisplayFrame* baseline,
        std::shared_ptr<GlesProgramScratch>* scratch)
    {
        if (batch.empty())
            return;
        constexpr auto limit = gles_abi::programmable_texture_unit_count;
        if (batch.size() > limit || (batch.size() > 1 && load != ProgramTargetLoad::Sample))
            throw std::invalid_argument("invalid shader capture batch");
        FrameWorkTimer timer { frame_work.capture_ns };
        const bool allow_clear = load != ProgramTargetLoad::Sample;
        const GlesWorkTrace trace { !allow_clear ? "GLES sample batch" :
            load == ProgramTargetLoad::Overwrite ? "GLES destination overwrite" : "GLES destination preserve" };
        // A writable batch is a singleton. Do not map, upload or transition
        // canonical pixels that EGL will replace. Publication is the commit.
        const bool fresh = load == ProgramTargetLoad::Preserve && batch.front().surface->initial_zero_fill();
        bool overwrite = load == ProgramTargetLoad::Overwrite || fresh;
        std::uint32_t initial_color = 0;
        // Destinations and one-texture draws only need one frame and damage
        // vector. Construct the remaining storage only for a sample batch.
        SurfacePreparation first_preparation;
        std::optional<std::array<SurfacePreparation, limit - 1>> other_preparations;
        if (batch.size() > 1)
            other_preparations.emplace();
        std::array<std::shared_ptr<AndroidAllocation>, limit> allocations;
        bool cpu_input = false;
        bool probe_synchronized = false;
        // Freeze a complete CPU baseline without holding the Vulkan mutex.
        // An EGL upload never acknowledges damage on the canonical image.
        const auto snapshot_cpu = [](HostSurface& surface, SurfacePreparation& preparation,
                                      std::uint64_t gpu) {
            const GlesWorkTrace upload { "AHB CPU preserve snapshot" };
            const auto mapping = surface.map_cpu(false, PerfCpuMapReason::HostUpload);
            if (mapping.generation() < mapping.gpu_generation() ||
                mapping.gpu_generation() != gpu || mapping.needs_full_readback())
                return false;
            preparation.cpu_generation = mapping.generation();
            preparation.gpu_generation = mapping.gpu_generation();
            preparation.cpu_frame = mapping.frame();
            return true;
        };
        if (!overwrite) {
            for (std::size_t i = 0; i < batch.size(); ++i) {
                auto& surface = *batch[i].surface;
                auto& preparation = i ? (*other_preparations)[i - 1] : first_preparation;
                const auto versions = surface.generations();
                if (!allow_clear || versions.gpu_newer()) {
                    // A CPU writer can win after a sample miss was batched.
                    // Leave its slot empty for the prepared CPU texture path.
                    preparation.cpu_generation = versions.cpu;
                    preparation.gpu_generation = versions.gpu;
                    continue;
                }
                bool direct = baseline != nullptr;
                if (direct && versions.gpu) {
                    // A partial CPU patch can coexist with unacknowledged
                    // native damage outside it. Preserve the merged image.
                    std::lock_guard lock { mutex_ };
                    const auto target = targets_.find(surface.key());
                    if (target != targets_.end() && target->second.valid) {
                        if (target->second.dirty || target->second.direct_read_since_cache)
                            direct = false;
                        else if (versions.cpu == versions.gpu) {
                            // Readback alone does not invalidate a published
                            // AHB. Try the exact lease before copying pixels.
                            preparation.cpu_generation = versions.cpu;
                            preparation.gpu_generation = versions.gpu;
                            probe_synchronized = true;
                            continue;
                        }
                    }
                }
                cpu_input = direct && snapshot_cpu(surface, preparation, versions.gpu);
                if (!cpu_input)
                    preparation = capture_surface_preparation(surface);
            }
        }

        if (allow_clear && !overwrite && !first_preparation.gpu_generation) {
            // A newly allocated IOSurface may already have a CPU clear.
            // Only trust a complete, uniform first image. Later CPU damage
            // can be partial and must preserve the canonical GPU pixels.
            const auto size = batch.front().surface->descriptor();
            const auto& pixels = first_preparation.cpu_frame.pixels;
            if (const auto color = uniform_argb(pixels);
                color && pixels.size() == std::uint64_t { size.width } * size.height) {
                initial_color = *color;
                overwrite = true;
                cpu_input = false;
            }
        }
        std::array<bool, limit> needs_fence {};
        std::array<bool, limit> flip_rows {};
        std::array<std::optional<ProgramTargetFence>, limit> releases;
        std::size_t export_count = 0;
        bool copied = false;
        std::unique_lock lock { mutex_ };
        // GPU-only captures can follow an import in the same recording.
        // A CPU merge may rotate the staging slot before capture.
        if (allow_clear && !overwrite && !cpu_input && !first_preparation.cpu_frame.pixels.empty())
            flush_imports();
        for (std::size_t i = 0; i < batch.size(); ++i) {
            auto& surface = batch[i].surface;
            const auto descriptor = surface->descriptor();
            auto& preparation = i ? (*other_preparations)[i - 1] : first_preparation;
            if (!allow_clear && preparation.cpu_generation >= preparation.gpu_generation) {
                batch[i].image.reset();
                continue;
            }
            ++frame_work.captures;
            // A discarded scratch FBO may never be observed by Vulkan.
            // Allocate its canonical image only if EGL actually publishes.
            auto* canonical = overwrite || cpu_input || probe_synchronized ? nullptr :
                &prepare_host_surface(*surface, preparation.cpu_frame,
                      preparation.cpu_generation, preparation.gpu_generation,
                      std::move(preparation.cpu_damage));
            if (canonical && !canonical->valid)
                throw std::runtime_error("shader input has no current native image");
            // If a readback supplied a CPU fallback, try the unchanged
            // published image first. Never allocate a Vulkan target just
            // to service a CPU upload.
            const bool synchronized = preparation.gpu_generation &&
                preparation.cpu_generation == preparation.gpu_generation;
            if (synchronized && (cpu_input || (probe_synchronized &&
                    surface->pixel_generation() == preparation.gpu_generation))) {
                const auto prior = targets_.find(surface->key());
                if (prior != targets_.end() && prior->second.valid &&
                    prior->second.image.width == descriptor.width && prior->second.image.height == descriptor.height)
                    canonical = &prior->second;
            }
            // Both pools may feed EGL samplers. A null fence means never
            // bound. Each bind installs an unsignaled sentinel until retired.
            const char* miss = "AHB no exclusive snapshot";
            const auto available = [](const AndroidAllocation& item, bool read_only,
                                       const std::shared_ptr<HostSurface>& prior, const char** reason = nullptr) {
                if (item.image->sampled_fence && !item.image->sample_retired()) {
                    if (reason)
                        *reason = "AHB sampler busy";
                    return false;
                }
                // A scanout lease or another HostSurface reader protects the
                // pixels from writes. Only an exact, immutable hit can share
                // them. Recycling storage for a new sample is itself a write.
                if (read_only)
                    return true;
                if (prior) {
                    const auto reader = prior->reader();
                    // A fused destination may itself be the recorded reader.
                    if (prior->presentation_leased()) {
                        if (reason)
                            *reason = "AHB presentation lease";
                        return false;
                    }
                    if (reader && !reader->ready() && reader->sequence() != gles_executing_work_sequence()) {
                        if (reason)
                            *reason = "AHB reader busy";
                        return false;
                    }
                }
                return true;
            };
            const auto ready = [&](const AndroidAllocation& item, bool protect_current) {
                if (item.image.use_count() != 1)
                    return false;
                const auto prior = item.published.lock();
                if (!available(item, false, prior))
                    return false;
                // A dimension-only hit for B must not consume A's baseline
                // between turns of a scanout ring. Keep current snapshots in
                // the bounded LRU, even when the requester is a sampler.
                if (!prior || prior == surface || (!protect_current &&
                        (prior->descriptor().kind != PerfSurfaceKind::CoreSurface ||
                            !prior->scanout_presentation_sequence())))
                    return true;
                const auto found = targets_.find(prior->key());
                return found == targets_.end() || !found->second.valid ||
                    found->second.incarnation != item.incarnation || found->second.revision != item.revision ||
                    prior->pixel_generation() != item.gpu;
            };
            const auto reuse = [&] {
                // Prefer dead or superseded storage from either pool over
                // consuming another live offscreen pass's exact snapshot.
                for (const bool protect : { true, false }) {
                    const auto take = [&](auto& pool) {
                        return pool.take(descriptor.width, descriptor.height,
                            [&](const auto& item) { return ready(item, protect); });
                    };
                    auto item = allow_clear ? take(program_pool_) : take(sample_pool_);
                    if (!item)
                        item = allow_clear ? take(sample_pool_) : take(program_pool_);
                    if (item)
                        return item;
                }
                return std::shared_ptr<AndroidAllocation> {};
            };
            // A completed CPU readback advances only the shadow to the
            // existing GPU generation. It does not change the Vulkan image
            // or the AHB. Any CPU write advances beyond that generation.
            const bool preserve = canonical && (synchronized ||
                preparation.gpu_generation > preparation.cpu_generation);
            const auto matches = [&](const AndroidAllocation& item) {
                if (item.published.lock() != surface)
                    return false;
                if (item.incarnation != canonical->incarnation)
                    miss = "AHB target replaced";
                else if (item.revision != canonical->revision)
                    miss = "AHB Vulkan revision changed";
                else if (item.cpu != preparation.cpu_generation &&
                    !(synchronized && item.cpu < item.gpu))
                    miss = "AHB CPU generation changed";
                else if (item.gpu != preparation.gpu_generation)
                    miss = "AHB GPU generation changed";
                else if (allow_clear && item.inverted != inverted_vertical)
                    miss = "AHB row order changed";
                else
                    return available(item, !allow_clear, surface, &miss);
                return false;
            };
            // Both pools can contain exact snapshots. take() still requires
            // sole ownership of the EGL lease. A second EGL context
            // must never replace the first context's outstanding read fence.
            const auto take_current = [&] {
                auto item = program_pool_.take(descriptor.width, descriptor.height, matches);
                return item ? item : sample_pool_.take(descriptor.width, descriptor.height, matches);
            };
            std::shared_ptr<AndroidAllocation> allocation;
            if (preserve && imports_pending()) {
                // This allocation has not entered a pool or a sample cache.
                // Submit its EGL wait, Vulkan blit and FOREIGN release once,
                // then give EGL a fresh wait on that release. The slot keeps
                // the storage alive, but never loans it to a second consumer.
                for (auto& pending : command_slot().pending_imports) {
                    if (!pending.handed_back && pending.target == canonical && pending.allocation.use_count() == 1 &&
                        matches(*pending.allocation)) {
                        pending.handed_back = true;
                        allocation = pending.allocation;
                        break;
                    }
                }
            }
            if (scratch && *scratch) {
                if (!canonical && !probe_synchronized && scratch->use_count() == 1)
                    allocation = std::static_pointer_cast<AndroidAllocation>((*scratch)->reusable_storage(*this));
                // A hit reuses the receipt as well as the allocation. A miss
                // must never associate the old receipt with a different AHB.
                if (canonical || probe_synchronized || !allocation)
                    scratch->reset();
            }
            if (!allocation && preserve)
                allocation = take_current();
            if (probe_synchronized && !allocation && (!canonical || !canonical->solid_color)) {
                // Only a single writable destination can take this branch.
                // No Vulkan object has been borrowed on a miss. Re-resolve
                // storage after dropping the lock if the shadow was released.
                canonical = nullptr;
                lock.unlock();
                cpu_input = snapshot_cpu(*surface, preparation, preparation.gpu_generation);
                if (!cpu_input)
                    preparation = capture_surface_preparation(*surface);
                lock.lock();
                if (!cpu_input) {
                    if (!preparation.cpu_frame.pixels.empty())
                        flush_imports();
                    canonical = &prepare_host_surface(*surface, preparation.cpu_frame,
                        preparation.cpu_generation, preparation.gpu_generation,
                        std::move(preparation.cpu_damage));
                    if (!canonical->valid)
                        throw std::runtime_error("shader input has no current native image");
                }
            }
            const bool current = preserve && allocation;
            if (!allocation)
                allocation = reuse();
            if (!allocation) {
                // Slot retirement can free generic storage, but cannot
                // change the outer lease count checked by take_current().
                bool released = false;
                for (auto& slot : command_slots_)
                    if (slot.in_flight && !slot.program_targets.empty() && try_wait_for_slot(slot))
                        released = true;
                if (released)
                    allocation = reuse();
            }
            if (allocation) {
                if (!current || allow_clear)
                    allocation->published.reset();
                allocation->image->sampled_fence.reset();
                if (allow_clear) {
                    ++frame_work.reused;
                    performance_counters().record_gles_sync(PerfGlesSync::TargetReused);
                } else
                    ++frame_work.sample_pool_hits;
            } else {
                const GlesWorkTrace allocate { "Vulkan AHB allocation" };
                allocation = std::make_shared<AndroidAllocation>(
                    physical_device_, device_, descriptor.width, descriptor.height);
            }
            // The receipt is eligible only after a successful, unpublished
            // discard. An exact acquisition also qualifies once exclusively
            // owned. Any outstanding Vulkan slot still pins the inner image.
            if (scratch && !*scratch && (!canonical || current)) {
                auto receipt = std::make_shared<AndroidScratch>();
                receipt->owner = shared_from_this();
                receipt->allocation = allocation;
                *scratch = std::move(receipt);
            }
            if (current) {
                const GlesWorkTrace hit { "AHB exact snapshot" };
                flip_rows[i] = allocation->inverted != inverted_vertical;
                // An in-flight slot pins the physical image independently.
                // Poll without waiting. If it is still busy, signal after
                // its release on the same queue, never blit the pixels back.
                const auto release = allocation->release_serial;
                if (release > completed_serial_ && release != batch_sequence_) {
                    for (auto& slot : command_slots_) {
                        if (slot.in_flight && slot.serial == release) {
                            if (!try_wait_for_slot(slot) && slot.program_release) {
                                // The slot can rotate while preparing another
                                // sampler. Take our own fd before continuing.
                                const int fd = slot.program_release->get();
                                const int copy = fd < 0 ? -1 : dup(fd);
                                if (fd < 0 || copy >= 0)
                                    releases[i].emplace(copy);
                            }
                            break;
                        }
                    }
                }
                if (release > completed_serial_ && !releases[i]) {
                    if (release != batch_sequence_)
                        cache_import_releases_ = 16;
                    begin_commands();
                    needs_fence[i] = true;
                    ++export_count;
                }
                allocation->image->initial_color.reset();
                allocations[i] = std::move(allocation);
                continue;
            }
            if (cpu_input) {
                baseline->pixels = std::move(preparation.cpu_frame.pixels);
                allocation->image->initial_color.reset();
                allocations[i] = std::move(allocation);
                continue;
            }
            // Only a proven overwrite may skip initialization. A first
            // partial draw still requires zero outside its written area.
            if (load == ProgramTargetLoad::Overwrite) {
                allocation->image->initial_color.reset();
                ++frame_work.overwrite_exports;
                performance_counters().record_gles_sync(PerfGlesSync::CoveredElided);
                allocations[i] = std::move(allocation);
                continue;
            }
            // A complete GPU clear also describes an immutable sampler.
            // EGL initializes its full-sized storage on the first bind.
            allocation->image->initial_color = overwrite
                ? std::optional<std::uint32_t> { initial_color } : canonical->solid_color;
            if (allocation->image->initial_color) {
                ++frame_work.clear_imports;
                performance_counters().record_gles_sync(fresh
                    ? PerfGlesSync::CoveredElided : PerfGlesSync::ClearElidedExport);
                allocations[i] = std::move(allocation);
                continue;
            }
            const GlesWorkTrace blit { preserve ? miss : "AHB merged CPU damage" };
            needs_fence[i] = true;
            ++export_count;
            copied = true;
            auto& target = *canonical;
            begin_commands();
            snapshot_guest_target(target);
            auto& slot = command_slot();
            slot.program_targets.push_back(allocation->image);
            end_render_pass();
            transition_image(slot.command, target.image.image, target.layout,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            target.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            allocation->image->encode(
                slot.command, target.image.image, queue_family_, inverted_vertical);
            if (!allow_clear) {
                // An evicted worker cache entry can be rediscovered after
                // both the copy slot and its last EGL sampler have retired.
                allocation->published = surface;
                allocation->incarnation = target.incarnation;
                allocation->revision = target.revision;
                allocation->release_serial = batch_sequence_;
                allocation->cpu = preparation.cpu_generation;
                allocation->gpu = preparation.gpu_generation;
                allocation->inverted = inverted_vertical;
            }
            allocations[i] = std::move(allocation);
        }

        int fd { -1 };
        if (export_count) {
            const GlesWorkTrace submit { !copied ? "Vulkan AHB handback" :
                allow_clear ? "Vulkan preserve export" : "Vulkan sample export" };
            // A handback folded into a pending import is one import submit.
            // Standalone signals still cost a Vulkan export submission.
            const auto sync = !copied && imports_pending()
                ? PerfGlesSync::TargetImport : PerfGlesSync::TargetExport;
            fd = submit_program_release(sync);
        }
        // Export once. Each EGL import consumes its descriptor independently,
        // even if a cached image is first sampled in a later draw.
        ProgramTargetFence fence { fd };
        for (std::size_t i = 0; i < batch.size(); ++i) {
            auto& surface = batch[i].surface;
            auto& allocation = allocations[i];
            if (!allocation)
                continue;
            if (!allow_clear) {
                const auto descriptor = surface->descriptor();
                sample_pool_.retain(allocation, descriptor.width, descriptor.height);
            }
            if (needs_fence[i])
                --export_count;
            const bool duplicate = needs_fence[i] && export_count && fence.get() >= 0;
            ProgramTargetFence owned { releases[i] ? releases[i]->take() :
                !needs_fence[i] ? -1 : duplicate ? dup(fence.get()) : fence.take() };
            if (duplicate && owned.get() < 0)
                throw std::runtime_error("duplicate shader input fence");
            AndroidImage::Publish publish;
            if (allow_clear)
                publish = [this, inverted_vertical](const auto& target, const auto& storage,
                              int ready_fd, int covered_fd) {
                    return publish_program_target(target, storage, ready_fd, inverted_vertical, covered_fd);
                };
            batch[i].image = std::make_shared<AndroidImage>(shared_from_this(), surface,
                std::move(allocation), owned, flip_rows[i], std::move(publish));
        }
    }

    VkResult VulkanGlesRenderer::prepare_program_signal(CommandSlot& slot)
    {
        auto& ready = slot.program_target_ready;
        if (ready == VK_NULL_HANDLE) {
            auto exported = make_vulkan_structure<VkExportSemaphoreCreateInfo>(
                VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO);
            exported.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
            auto semaphore = make_vulkan_structure<VkSemaphoreCreateInfo>(
                VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
            semaphore.pNext = &exported;
            VkSemaphore created {};
            const auto result = vkCreateSemaphore(device_, &semaphore, nullptr, &created);
            if (result != VK_SUCCESS)
                return result;
            ready = created;
        }
        return VK_SUCCESS;
    }

    VkResult VulkanGlesRenderer::export_program_signal(CommandSlot& slot, int& fd)
    {
        auto info = make_vulkan_structure<VkSemaphoreGetFdInfoKHR>(
            VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR);
        info.semaphore = slot.program_target_ready;
        info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        const auto result = get_semaphore_fd_(device_, &info, &fd);
        slot.ready_export_failed = result != VK_SUCCESS;
        return result;
    }

    int VulkanGlesRenderer::submit_program_release(PerfGlesSync sync, bool cache_only)
    {
        auto& slot = command_slot();
        const auto prepared = prepare_program_signal(slot);
        if (prepared != VK_SUCCESS && cache_only) {
            flush_imports();
            return -1;
        }
        require_success(prepared, "create shader input fence");
        // An export can also submit unrelated deferred imports. Its signal
        // covers all their FOREIGN releases, so keep a duplicate for those
        // images instead of submitting a later fence-only handback.
        const bool retain_release = !cache_only && std::ranges::any_of(slot.pending_imports,
            [](const auto& pending) { return !pending.handed_back; });
        submit_commands(false, PerfSubmitReason::GlesSync, VK_NULL_HANDLE,
            VK_PIPELINE_STAGE_TRANSFER_BIT, slot.program_target_ready, sync);
        int fd = -1;
        const auto result = export_program_signal(slot, fd);
        if (cache_only) {
            // Publication already succeeded. Failure to cache a wait simply
            // takes the normal poll / fresh signal path on a later capture.
            if (result == VK_SUCCESS)
                slot.program_release.emplace(fd);
            return -1;
        }
        require_success(result, "export shader input fence");
        if (retain_release) {
            const int copy = fd < 0 ? -1 : dup(fd);
            if (fd < 0 || copy >= 0)
                slot.program_release.emplace(copy);
        }
        return fd;
    }

    void VulkanGlesRenderer::publish_targets(GlesProgramRenderer& producer,
        std::span<ProgramPublication*> batch, bool defer_import)
    {
        if (batch.empty())
            return;
        AndroidImport single;
        constexpr std::size_t inline_imports = 8;
        std::optional<std::array<AndroidImport, inline_imports>> local;
        // Fence owners are immovable. Size overflow storage before installing
        // the first leader pointer or invoking any publication callback.
        std::vector<AndroidImport> overflow(batch.size() > inline_imports ? batch.size() : 0);
        std::span<AndroidImport> imports { &single, 1 };
        if (!overflow.empty())
            imports = overflow;
        else if (batch.size() > 1)
            imports = std::span { local.emplace() }.first(batch.size());
        AndroidImport* leader = nullptr;
        for (std::size_t i = 0; i < batch.size(); ++i) {
            auto& item = *batch[i];
            auto& pending = imports[i];
            pending.renderer = this;
            pending.surface = item.surface;
            item.succeeded = false;
            // EGL still validates the FBO and retires its samples. Never hold
            // the Vulkan mutex while entering EGL or exporting native fences.
            struct Collect {
                AndroidImport* previous;
                ~Collect() { collecting_import_ = previous; }
            } collect { std::exchange(collecting_import_, &pending) };
            // Include EGL native-fence export and its implicit flush. The
            // separate Vulkan import timer starts after this loop.
            FrameWorkTimer timer { frame_work.publish_ns };
            const GlesWorkTrace trace { "EGL publication fence" };
            try {
                pending.leader = leader;
                const bool ready = leader ? producer.readback_after_fence(item.frame, item.key, leader->fence->get())
                                          : producer.readback(item.frame, item.key);
                if (ready && item.frame.host_surface == item.surface && pending.allocation &&
                    (pending.fence || pending.leader)) {
                    // All entries belong to one producer. No draw or other
                    // context can intervene before the remaining exports.
                    if (!leader && pending.fence && pending.fence->get() >= 0)
                        leader = &pending;
                    continue;
                }
            } catch (...) {
                // Failure of one EGL export does not consume sibling targets.
            }
            pending.fence.reset();
            pending.leader = nullptr;
        }
        submit_program_imports(imports, defer_import);
        for (std::size_t i = 0; i < batch.size(); ++i)
            batch[i]->succeeded = imports[i].accepted;
    }

    bool VulkanGlesRenderer::publish_program_target(const std::shared_ptr<HostSurface>& surface,
        std::shared_ptr<AndroidAllocation> allocation, int ready_fd, bool inverted, int covered_fd)
    {
        ProgramTargetFence owned { ready_fd };
        AndroidImport single;
        auto& pending = collecting_import_ ? *collecting_import_ : single;
        if (collecting_import_ && (pending.renderer != this ||
                pending.surface != surface || pending.fence))
            return false;
        if (covered_fd >= 0) {
            // Never accept a borrowed fd outside this producer's batch or
            // treat a missing fence as an already-completed GPU submission.
            if (!collecting_import_ || !pending.leader || !pending.leader->fence ||
                pending.leader->fence->get() != covered_fd)
                return false;
        } else {
            pending.leader = nullptr;
            pending.fence.emplace(owned.take());
        }
        pending.surface = surface;
        pending.allocation = std::move(allocation);
        pending.inverted = inverted;
        if (collecting_import_)
            return true;
        submit_program_imports({ &single, 1 });
        return single.accepted;
    }

    void VulkanGlesRenderer::submit_program_imports(std::span<AndroidImport> imports, bool defer)
    {
        FrameWorkTimer timer { frame_work.publish_ns };
        const GlesWorkTrace trace { defer ? "Vulkan deferred AHB import" : "Vulkan immediate AHB import" };
        std::lock_guard lock { mutex_ };
        // Adjacent deferred IOSurface batches can join the same recording.
        // Bound retained AHBs and keep one temporary semaphore for each
        // independent EGL fence, including the earlier batches.
        constexpr std::size_t max_deferred_imports = 8;
        if (!defer || (imports_pending() &&
                command_slot().pending_imports.size() + imports.size() > max_deferred_imports))
            flush_imports();
        // Resize may rotate the recording. Resolve every distinct destination
        // before importing any semaphore or encoding a FOREIGN acquire.
        std::size_t count = 0, fences = 0;
        for (auto& pending : imports) {
            if (!pending.fence && !pending.leader)
                continue;
            if (pending.fence)
                ++fences;
            const auto descriptor = pending.surface->descriptor();
            auto& target = ensure_target(pending.surface->key(), descriptor.width, descriptor.height);
            if (target.revision == std::numeric_limits<std::uint64_t>::max())
                continue;
            pending.target = &target;
            ++count;
        }
        if (!count)
            return;
        begin_commands();
        auto& slot = command_slot();
        auto& waits = slot.program_target_written;
        auto& stages = slot.program_wait_stages;
        const auto preceding = slot.pending_imports.size();
        const auto total = preceding + count;
        slot.pending_imports.reserve(total);
        const auto required_waits = slot.program_wait_count + fences;
        waits.reserve(required_waits);
        // The EGL fence precedes the FOREIGN ownership acquire as well as
        // the blit. The legacy acquire barrier starts at TOP_OF_PIPE.
        if (stages.size() < required_waits)
            stages.resize(required_waits, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
        slot.program_targets.reserve(slot.program_targets.size() + count);
        guest_snapshots_.reserve(guest_snapshots_.size() + count);
        while (waits.size() < required_waits) {
            auto info = make_vulkan_structure<VkSemaphoreCreateInfo>(VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO);
            VkSemaphore semaphore {};
            require_success(vkCreateSemaphore(device_, &info, nullptr, &semaphore),
                "create shader output fence");
            waits.push_back(semaphore);
        }

        for (auto& pending : imports) {
            if (!pending.target)
                continue;
            auto& source = pending.leader ? *pending.leader : pending;
            if (!source.waited) {
                auto imported = make_vulkan_structure<VkImportSemaphoreFdInfoKHR>(
                    VK_STRUCTURE_TYPE_IMPORT_SEMAPHORE_FD_INFO_KHR);
                imported.semaphore = waits[slot.program_wait_count];
                imported.flags = VK_SEMAPHORE_IMPORT_TEMPORARY_BIT;
                imported.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
                imported.fd = source.fence->get();
                if (import_semaphore_fd_(device_, &imported) != VK_SUCCESS) {
                    pending.target = nullptr; // The leader still owns the fd.
                    continue;
                }
                static_cast<void>(source.fence->take());
                source.waited = true;
                ++slot.program_wait_count;
            }
            auto& target = *pending.target;
            slot.pending_imports.push_back({ &target, pending.allocation });
            snapshot_guest_target(target);
            // An immediate submit admits the image to its pool before the
            // publication metadata below is committed.
            target.kind = pending.surface->descriptor().kind;
            // Pin the GPU allocation, not the registry lease which owns the
            // renderer. Target retirement transfers the canonical image to
            // RetiredResources with this submission's fence.
            slot.program_targets.push_back(pending.allocation->image);
            end_render_pass();
            transition_image(slot.command, target.image.image, target.layout,
                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
            // Leave TRANSFER_DST tracked. encode_copy and draw_host_texture
            // transition from TRANSFER_WRITE to TRANSFER_READ or SHADER_READ
            // in this very recording, including the opaque panel fast path.
            target.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            // A proven final clear has no source pixels to read. Keep the
            // EGL fence wait and storage pin, leaving the AHB in FOREIGN.
            if (const auto solid = pending.allocation->final_clear)
                clear_transfer_image(slot.command, target.image.image, *solid);
            else
                pending.allocation->image->encode_publish(slot.command, target.image.image,
                    queue_family_, pending.inverted);
        }
        if (slot.pending_imports.size() == preceding)
            return;
        const auto release = batch_sequence_;
        // Private FBOs are often consumed on the very next draw. Export
        // their release in the import submission itself. Deferred scanout
        // batches only need a signal when a capture actually requests one.
        if (!defer && std::ranges::any_of(imports, [](const auto& item) {
                return item.target && item.surface->descriptor().kind == PerfSurfaceKind::GlesRenderTarget;
            }))
            static_cast<void>(submit_program_release(PerfGlesSync::TargetImport, true));
        else if (!defer || slot.pending_imports.size() - preceding != imports.size())
            flush_imports();
        else
            slot.imports_published = true;
        for (auto& pending : imports) {
            if (!pending.target)
                continue;
            auto& target = *pending.target;
            const auto& surface = pending.surface;
            const auto& allocation = pending.allocation;
            const auto descriptor = surface->descriptor();
            target.valid = true;
            ++frame_work.publishes;
            target.cpu_generation = surface->cpu_generation();
            const HostRectangle damage { 0, 0, descriptor.width, descriptor.height };
            record_damage(target, damage);
            // Only a final full clear survives publication. Never infer the
            // result of a pass from the initial load of this allocation.
            target.solid_color = allocation->final_clear;
            allocation->image->initial_color.reset();
            allocation->gpu = surface->mark_gpu_write(damage);
            allocation->cpu = target.cpu_generation;
            allocation->incarnation = target.incarnation;
            allocation->revision = target.revision;
            allocation->release_serial = release;
            allocation->inverted = pending.inverted;
            allocation->published = surface;
            pending.accepted = true;
        }
    }
#elif defined(__linux__)
    std::shared_ptr<GlesProgramTarget>
    VulkanGlesRenderer::capture_program_target(
        std::shared_ptr<HostSurface> surface, bool inverted_vertical,
        ProgramTargetLoad load)
    {
        if (!native_program_target_ || !surface)
            return {};
        const auto descriptor = surface->descriptor();
        FrameWorkTimer timer { frame_work.capture_ns };
        ++frame_work.captures;
        // Overwrite transfers ownership of the external image only. Leave
        // canonical storage and its CPU generation untouched until publication.
        const bool overwrite = load == ProgramTargetLoad::Overwrite ||
            (load == ProgramTargetLoad::Preserve && surface->initial_zero_fill());
        auto preparation = overwrite ? SurfacePreparation {} : capture_surface_preparation(*surface);
        std::lock_guard lock { mutex_ };
        auto& target = overwrite
            ? ensure_target(surface->key(), descriptor.width, descriptor.height)
            : prepare_host_surface(*surface, preparation.cpu_frame,
                  preparation.cpu_generation, preparation.gpu_generation,
                  std::move(preparation.cpu_damage));
        if (!overwrite && !target.valid)
            throw std::runtime_error {
                "program input has no current native image"
            };
        const bool sample = load == ProgramTargetLoad::Sample;
        auto& pool = sample ? sample_pool_ : program_pool_;
        const auto take = [&] {
            return pool.take(descriptor.width, descriptor.height,
                [](const auto& item) { return item.released; });
        };
        auto allocation = take();
        if (!allocation) {
            // A completed transfer can still pin an FD allocation until
            // its command slot rotates. Poll only on a miss, never wait.
            bool retired = false;
            for (auto& slot : command_slots_)
                if (slot.in_flight && !slot.program_targets.empty() && try_wait_for_slot(slot))
                    retired = true;
            if (retired)
                allocation = take();
        }
        if (!allocation) {
            allocation = std::make_shared<VulkanFdProgramAllocation>(
                physical_device_, device_, descriptor.width, descriptor.height,
                get_memory_fd_, get_semaphore_fd_);
        } else if (sample) {
            ++frame_work.sample_pool_hits;
        } else {
            ++frame_work.reused;
            performance_counters().record_gles_sync(PerfGlesSync::TargetReused);
        }
        allocation->initial_color = overwrite
            ? std::optional<std::uint32_t> { 0U }
            : sample ? std::nullopt : target.solid_color;
        if (allocation->initial_color) {
            if (overwrite)
                ++frame_work.overwrite_exports;
            else
                ++frame_work.clear_imports;
            performance_counters().record_gles_sync(PerfGlesSync::ClearElidedExport);
        }
        auto ready = allocation->ready;
        begin_commands();
        snapshot_guest_target(target);
        auto& slot = command_slot();
        slot.program_targets.push_back(allocation);
        slot.program_targets.push_back(ready);
        end_render_pass();
        if (!allocation->initial_color) {
            transition_image(slot.command, target.image.image, target.layout,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_MEMORY_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
            target.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        }
        allocation->encode(slot.command, target.image.image, queue_family_,
            inverted_vertical, false);
        if (allocation->released)
            slot.program_targets.push_back(allocation->written);
        const auto wait = allocation->released ? allocation->written->handle() : VK_NULL_HANDLE;
        allocation->released = false;
        submit_commands(false, PerfSubmitReason::GlesSync, wait,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, ready->handle(), PerfGlesSync::TargetExport);
        pool.retain(allocation, descriptor.width, descriptor.height);
        return make_fd_program_target(shared_from_this(), surface,
            program_device_, allocation, *this, inverted_vertical);
    }

    bool VulkanGlesRenderer::publication_current(const HostSurface& surface,
        const VulkanFdProgramPublication& published)
    {
        const std::lock_guard lock { mutex_ };
        const auto found = targets_.find(surface.key());
        return found != targets_.end() && found->second.valid &&
            found->second.incarnation == published.incarnation &&
            found->second.revision == published.revision &&
            surface.pixel_generation() == published.generation;
    }

    std::optional<std::uint32_t> VulkanGlesRenderer::program_clear_color(const HostSurface& surface)
    {
        // A full native clear is reproducible in GL. Never elide a CPU
        // upload, a partial update or a capture of an unknown incarnation.
        if (surface.initial_zero_fill())
            return 0U;
        if (!surface.generations().gpu_newer())
            return {};
        const auto descriptor = surface.descriptor();
        const std::lock_guard lock { mutex_ };
        const auto found = targets_.find(surface.key());
        if (found == targets_.end() || !found->second.valid ||
            found->second.image.width != descriptor.width || found->second.image.height != descriptor.height)
            return {};
        return found->second.solid_color;
    }

    VulkanFdProgramPublication VulkanGlesRenderer::publish_program_target(HostSurface& surface,
        std::shared_ptr<VulkanFdProgramAllocation> allocation,
        std::shared_ptr<VulkanFdSemaphore> written, bool inverted_vertical)
    {
        FrameWorkTimer timer { frame_work.publish_ns };
        // GL signals written after consuming the prior ready signal.
        auto ready = allocation->ready;
        std::lock_guard lock { mutex_ };
        const auto descriptor = surface.descriptor();
        auto& target =
            ensure_target(surface.key(), descriptor.width, descriptor.height);
        begin_commands();
        snapshot_guest_target(target);
        auto& slot = command_slot();
        slot.program_targets.push_back(allocation);
        slot.program_targets.push_back(written);
        slot.program_targets.push_back(ready);
        end_render_pass();
        transition_image(slot.command, target.image.image, target.layout,
            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
            VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            VK_ACCESS_TRANSFER_WRITE_BIT);
        target.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        allocation->encode(slot.command, target.image.image, queue_family_,
            inverted_vertical, true);
        submit_commands(false, PerfSubmitReason::GlesSync, written->handle(),
            VK_PIPELINE_STAGE_TRANSFER_BIT, ready->handle(), PerfGlesSync::TargetImport);
        ++frame_work.publishes;
        target.valid = true;
        target.kind = descriptor.kind;
        target.cpu_generation = surface.cpu_generation();
        const HostRectangle damage { 0, 0, descriptor.width,
            descriptor.height };
        record_damage(target, damage);
        const auto generation = surface.mark_gpu_write(damage);
        return { std::move(ready), target.incarnation, target.revision, generation };
    }
#endif

    bool VulkanGlesRenderer::encode_fill(HostSurface& destination,
        HostRectangle rectangle, std::uint32_t argb, HostCompositeMode mode,
        std::uint8_t global_alpha)
    {
        const auto descriptor = destination.descriptor();
        if (rectangle.x < 0 || rectangle.y < 0 || rectangle.width == 0 ||
            rectangle.height == 0 || rectangle.width > descriptor.width ||
            rectangle.height > descriptor.height ||
            static_cast<std::uint32_t>(rectangle.x) >
                descriptor.width - rectangle.width ||
            static_cast<std::uint32_t>(rectangle.y) >
                descriptor.height - rectangle.height) {
            return false;
        }

        if (mode != HostCompositeMode::Copy) {
            const auto left = static_cast<float>(rectangle.x);
            const auto top = static_cast<float>(rectangle.y);
            const auto right = left + static_cast<float>(rectangle.width);
            const auto bottom = top + static_cast<float>(rectangle.height);
            const std::array<HostPoint, 4> positions { {
                { left, top },
                { right, top },
                { right, bottom },
                { left, bottom },
            } };
            return encode_fill_quad(
                destination, positions, rectangle, argb, mode, global_alpha);
        }

        const HostRectangle full { 0, 0, descriptor.width, descriptor.height };
        const bool whole = rectangle == full;
        const bool full_overwrite = whole && can_discard_contents(destination);
        SurfacePreparation destination_preparation;
        if (full_overwrite) {
            const auto versions = destination.generations();
            destination_preparation.cpu_generation = versions.cpu;
            destination_preparation.gpu_generation = versions.gpu;
        } else {
            destination_preparation = capture_surface_preparation(destination);
        }

        const auto value = argb_clear_value(argb);
        try {
            {
                std::lock_guard lock { mutex_ };
                auto& target = full_overwrite
                    ? ensure_target(destination.key(), descriptor.width, descriptor.height)
                    : prepare_host_surface(destination,
                          destination_preparation.cpu_frame,
                          destination_preparation.cpu_generation,
                          destination_preparation.gpu_generation,
                          std::move(destination_preparation.cpu_damage));
                target.kind = descriptor.kind;
                const auto cpu_generation = destination_preparation.cpu_generation;
                const auto gpu_generation = destination_preparation.gpu_generation;
                const bool cpu_upload_was_needed = !target.valid ||
                    (cpu_generation > target.cpu_generation && cpu_generation > gpu_generation);
                const bool replace_upload = full_overwrite && cpu_upload_was_needed &&
                    cpu_generation >= gpu_generation;
                if (!target.valid && !replace_upload)
                    return false;
                begin_commands();
                snapshot_guest_target(target);
                if (replace_upload) {
                    end_render_pass();
                    // Preserve previous render, copy and sampling accesses
                    // without loading the CPU image that this clear replaces.
                    const bool fresh = target.layout == VK_IMAGE_LAYOUT_UNDEFINED;
                    transition_image(command_slot().command, target.image.image, target.layout,
                        VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        fresh ? VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                        fresh ? 0U : VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                    target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                    target.cpu_generation = cpu_generation;
                    target.valid = true;
                    target.direct_read_since_cache = false;
                }
                if (render_pass_open_ && (render_pass_target_ != destination.key() ||
                        render_pass_framebuffer_ != target.framebuffer ||
                        target.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))
                    end_render_pass();
                const bool clear_on_load = whole && !render_pass_open_;
                if (!render_pass_open_) {
                    prepare_color_attachment(command_slot().command, target);
                    auto begin = make_vulkan_structure<VkRenderPassBeginInfo>(
                        VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
                    begin.renderPass = clear_on_load ? clear_render_pass_ : render_pass_;
                    begin.framebuffer = target.framebuffer;
                    begin.renderArea.extent = { descriptor.width, descriptor.height };
                    if (clear_on_load) {
                        begin.clearValueCount = 1;
                        begin.pClearValues = &value;
                    }
                    vkCmdBeginRenderPass(command_slot().command, &begin, VK_SUBPASS_CONTENTS_INLINE);
                    render_pass_open_ = true;
                    render_pass_framebuffer_ = begin.framebuffer;
                    render_pass_target_ = destination.key();
                }
                const VkRect2D bounds { { rectangle.x, rectangle.y }, { rectangle.width, rectangle.height } };
                if (!clear_on_load) {
                    VkClearAttachment attachment { };
                    attachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    attachment.colorAttachment = 0;
                    attachment.clearValue = value;
                    const VkClearRect clear { bounds, 0, 1 };
                    vkCmdClearAttachments(
                        command_slot().command, 1, &attachment, 1, &clear);
                }
                if (isolate_feedback_)
                    track_color_write(bounds);
                const bool uniform = whole || target.solid_color == argb;
                record_damage(target, rectangle);
                if (uniform)
                    target.solid_color = argb;
            }
            destination.mark_gpu_synchronized(
                destination_preparation.cpu_generation);
            static_cast<void>(destination.mark_gpu_write(rectangle));
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            std::lock_guard lock { mutex_ };
            discard_commands();
            return false;
        }
    }

    bool VulkanGlesRenderer::encode_fill_triangles(HostSurface& destination,
        std::span<const HostPoint> positions, HostRectangle scissor,
        std::uint32_t argb, HostCompositeMode mode, std::uint8_t global_alpha)
    {
        const auto descriptor = destination.descriptor();
        if (scissor.x < 0 || scissor.y < 0 || scissor.width == 0 ||
            scissor.height == 0 || scissor.width > descriptor.width ||
            scissor.height > descriptor.height ||
            static_cast<std::uint32_t>(scissor.x) >
                descriptor.width - scissor.width ||
            static_cast<std::uint32_t>(scissor.y) >
                descriptor.height - scissor.height ||
            positions.size() < 3 || positions.size() % 3 != 0 ||
            std::ranges::any_of(positions, [](const HostPoint& point) {
                return !std::isfinite(point.x) || !std::isfinite(point.y);
            })) {
            return false;
        }

        const auto channel = [argb](std::uint32_t shift) {
            return static_cast<float>((argb >> shift) & 0xffU) / 255.0F;
        };
        const auto global = static_cast<float>(global_alpha) / 255.0F;
        const auto crossfade =
            mode == HostCompositeMode::ConstantAlphaCrossfade;
        const auto premultiplied =
            mode == HostCompositeMode::PremultipliedSourceOver;
        const std::array<float, 4> color {
            channel(16) * (premultiplied ? global : 1.0F),
            channel(8) * (premultiplied ? global : 1.0F),
            channel(0) * (premultiplied ? global : 1.0F),
            channel(24) *
                (mode == HostCompositeMode::Copy || crossfade ? 1.0F : global)
        };
        std::vector<GlesRasterVertex> vertices(positions.size());
        for (std::size_t index = 0; index < vertices.size(); ++index) {
            vertices[index].position = { 2.0F * positions[index].x /
                                                 static_cast<float>(
                                                     descriptor.width) -
                                             1.0F,
                1.0F - 2.0F * positions[index].y /
                           static_cast<float>(descriptor.height),
                0.0F, 1.0F };
            vertices[index].color = color;
        }
        GlesRasterState state;
        state.viewport_width = descriptor.width;
        state.viewport_height = descriptor.height;
        state.scissor_enabled = true;
        state.scissor_box = { scissor.x,
            static_cast<std::int32_t>(
                descriptor.height -
                (static_cast<std::uint32_t>(scissor.y) + scissor.height)),
            static_cast<std::int32_t>(scissor.width),
            static_cast<std::int32_t>(scissor.height) };
        state.blend_enabled = mode != HostCompositeMode::Copy;
        state.blend_source = crossfade       ? constant_alpha_blend_factor
                             : premultiplied ? gles_abi::one
                                             : gles_abi::source_alpha;
        state.blend_destination = crossfade
                                      ? one_minus_constant_alpha_blend_factor
                                      : gles_abi::one_minus_source_alpha;
        state.blend_color = { global, global, global, global };

        auto preparation = capture_surface_preparation(destination);
        const auto cpu_generation = preparation.cpu_generation;
        DisplayFrame frame { descriptor.width, descriptor.height, 0, { } };
        if (!draw_batch(frame, destination.key(), vertices, gles_abi::triangles,
                state, mode == HostCompositeMode::SourceOver,
                PreparedTarget { destination, std::move(preparation) })) {
            return false;
        }
        destination.mark_gpu_synchronized(cpu_generation);
        static_cast<void>(destination.mark_gpu_write(scissor));
        return true;
    }

    bool VulkanGlesRenderer::encode_fill_quad(HostSurface& destination,
        std::span<const HostPoint> positions, HostRectangle scissor,
        std::uint32_t argb, HostCompositeMode mode, std::uint8_t global_alpha)
    {
        const auto descriptor = destination.descriptor();
        const auto valid_scissor = scissor.x >= 0 && scissor.y >= 0 &&
                                   scissor.width != 0 && scissor.height != 0 &&
                                   scissor.width <= descriptor.width &&
                                   scissor.height <= descriptor.height &&
                                   static_cast<std::uint32_t>(scissor.x) <=
                                       descriptor.width - scissor.width &&
                                   static_cast<std::uint32_t>(scissor.y) <=
                                       descriptor.height - scissor.height;
        if (!valid_scissor || !valid_host_quad(positions) ||
            std::ranges::any_of(positions,
                [](const HostPoint point) {
                    return !std::isfinite(point.x) || !std::isfinite(point.y);
                }) ||
            !quad_white_surface_) {
            return false;
        }

        const auto channel = [argb](std::uint32_t shift) {
            return static_cast<float>((argb >> shift) & 0xffU) / 255.0F;
        };
        const auto alpha = static_cast<float>(global_alpha) / 255.0F;
        const auto crossfade =
            mode == HostCompositeMode::ConstantAlphaCrossfade;
        const auto premultiplied =
            mode == HostCompositeMode::PremultipliedSourceOver;
        const std::array<float, 4> color { channel(16) *
                                               (premultiplied ? alpha : 1.0F),
            channel(8) * (premultiplied ? alpha : 1.0F),
            channel(0) * (premultiplied ? alpha : 1.0F),
            channel(24) *
                (mode == HostCompositeMode::Copy || crossfade ? 1.0F : alpha) };
        constexpr std::array<std::array<std::size_t, 3>, 2> triangles { {
            { 0, 1, 2 },
            { 0, 2, 3 },
        } };
        std::array<GpuVertex, 6> vertices { };
        std::size_t output { };
        for (const auto& triangle : triangles) {
            for (std::size_t vertex = 0; vertex < triangle.size(); ++vertex) {
                const auto position =
                    expand_quad_triangle_vertex(positions, triangle, vertex);
                vertices[output++] = {
                    { 2.0F * position.x / static_cast<float>(descriptor.width) -
                            1.0F,
                        1.0F - 2.0F * position.y /
                                   static_cast<float>(descriptor.height),
                        0.0F, 1.0F },
                    color, { 0.5F, 0.5F }, { }
                };
            }
        }

        auto white_preparation =
            capture_surface_preparation(*quad_white_surface_);
        auto destination_preparation = capture_surface_preparation(destination);
        try {
            {
                std::lock_guard lock { mutex_ };
                auto& white_target = prepare_host_surface(*quad_white_surface_,
                    white_preparation.cpu_frame,
                    white_preparation.cpu_generation,
                    white_preparation.gpu_generation,
                    std::move(white_preparation.cpu_damage));
                auto& destination_target = prepare_host_surface(destination,
                    destination_preparation.cpu_frame,
                    destination_preparation.cpu_generation,
                    destination_preparation.gpu_generation,
                    std::move(destination_preparation.cpu_damage));
                if (!white_target.valid || !destination_target.valid ||
                    !draw_host_texture(white_target, destination_target,
                        destination.key(), descriptor, vertices,
                        { 0, 0, descriptor.width, descriptor.height }, scissor,
                        mode, global_alpha, host_clamp_sampler_, true)) {
                    return false;
                }
                record_damage(destination_target, scissor);
            }
            quad_white_surface_->mark_gpu_synchronized(
                white_preparation.cpu_generation);
            destination.mark_gpu_synchronized(
                destination_preparation.cpu_generation);
            static_cast<void>(destination.mark_gpu_write(scissor));
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            std::lock_guard lock { mutex_ };
            discard_commands();
            return false;
        }
    }

    bool VulkanGlesRenderer::encode_copy_quad(HostSurface& source,
        HostSurface& destination,
        std::span<const HostTexturedVertex> host_vertices,
        HostRectangle source_rectangle, HostRectangle scissor,
        HostCompositeMode mode, std::uint8_t global_alpha, HostFilter filter)
    {
        if (source.key() == destination.key() ||
            filter != HostFilter::Nearest || host_vertices.size() != 4) {
            return false;
        }
        const auto source_descriptor = source.descriptor();
        const auto destination_descriptor = destination.descriptor();
        const auto valid_source =
            source_rectangle.x >= 0 && source_rectangle.y >= 0 &&
            source_rectangle.width != 0 && source_rectangle.height != 0 &&
            source_rectangle.width <= source_descriptor.width &&
            source_rectangle.height <= source_descriptor.height &&
            static_cast<std::uint32_t>(source_rectangle.x) <=
                source_descriptor.width - source_rectangle.width &&
            static_cast<std::uint32_t>(source_rectangle.y) <=
                source_descriptor.height - source_rectangle.height;
        const auto full_source =
            source_rectangle.x == 0 && source_rectangle.y == 0 &&
            source_rectangle.width == source_descriptor.width &&
            source_rectangle.height == source_descriptor.height;
        const auto valid_scissor =
            scissor.x >= 0 && scissor.y >= 0 && scissor.width != 0 &&
            scissor.height != 0 &&
            scissor.width <= destination_descriptor.width &&
            scissor.height <= destination_descriptor.height &&
            static_cast<std::uint32_t>(scissor.x) <=
                destination_descriptor.width - scissor.width &&
            static_cast<std::uint32_t>(scissor.y) <=
                destination_descriptor.height - scissor.height;
        std::array<HostPoint, 4> positions { };
        std::array<HostPoint, 4> texture { };
        for (std::size_t index = 0; index < host_vertices.size(); ++index) {
            positions[index] = host_vertices[index].position;
            texture[index] = host_vertices[index].texture;
        }
        if (!valid_source || !valid_scissor || source_descriptor.width == 0 ||
            source_descriptor.height == 0 ||
            destination_descriptor.width == 0 ||
            destination_descriptor.height == 0 || !valid_host_quad(positions) ||
            std::ranges::any_of(
                host_vertices, [](const HostTexturedVertex vertex) {
                    return !std::isfinite(vertex.position.x) ||
                           !std::isfinite(vertex.position.y) ||
                           !std::isfinite(vertex.texture.x) ||
                           !std::isfinite(vertex.texture.y) ||
                           !std::isfinite(vertex.perspective) ||
                           std::abs(vertex.perspective) <= 1.0e-6F;
                })) {
            return false;
        }

        const auto alpha = static_cast<float>(global_alpha) / 255.0F;
        const auto crossfade =
            mode == HostCompositeMode::ConstantAlphaCrossfade;
        const auto rgb =
            mode == HostCompositeMode::PremultipliedSourceOver ? alpha : 1.0F;
        const std::array<float, 4> color { rgb, rgb, rgb,
            mode == HostCompositeMode::Copy || crossfade ? 1.0F : alpha };
        constexpr std::array<std::array<std::size_t, 3>, 2> triangles { {
            { 0, 1, 2 },
            { 0, 2, 3 },
        } };
        std::array<GpuVertex, 6> vertices { };
        std::size_t output { };
        for (const auto& triangle : triangles) {
            for (std::size_t vertex = 0; vertex < triangle.size(); ++vertex) {
                const auto position =
                    expand_quad_triangle_vertex(positions, triangle, vertex);
                const auto coordinate =
                    expand_quad_triangle_vertex(texture, triangle, vertex);
                const auto perspective =
                    host_vertices[triangle[vertex]].perspective;
                const auto normalized_x =
                    2.0F * position.x /
                        static_cast<float>(destination_descriptor.width) -
                    1.0F;
                const auto normalized_y =
                    1.0F -
                    2.0F * position.y /
                        static_cast<float>(destination_descriptor.height);
                const std::array<float, 2> gpu_coordinate =
                    full_source ? std::array { coordinate.x /
                                                   static_cast<float>(
                                                       source_descriptor.width),
                        coordinate.y /
                            static_cast<float>(source_descriptor.height) }
                                : std::array { coordinate.x, coordinate.y };
                vertices[output++] = { { normalized_x * perspective,
                                           normalized_y * perspective, 0.0F,
                                           perspective },
                    color, gpu_coordinate, { } };
            }
        }

        auto source_preparation = capture_surface_preparation(source);
        auto destination_preparation = capture_surface_preparation(destination);
        try {
            {
                std::lock_guard lock { mutex_ };
                auto& source_target =
                    prepare_host_surface(source, source_preparation.cpu_frame,
                        source_preparation.cpu_generation,
                        source_preparation.gpu_generation,
                        std::move(source_preparation.cpu_damage));
                auto& destination_target = prepare_host_surface(destination,
                    destination_preparation.cpu_frame,
                    destination_preparation.cpu_generation,
                    destination_preparation.gpu_generation,
                    std::move(destination_preparation.cpu_damage));
                if (!source_target.valid || !destination_target.valid ||
                    !draw_host_texture(source_target, destination_target,
                        destination.key(), destination_descriptor, vertices,
                        { 0, 0, destination_descriptor.width,
                            destination_descriptor.height },
                        scissor, mode, global_alpha, host_clamp_sampler_, true,
                        full_source ? std::optional<HostRectangle> { }
                                    : std::optional { source_rectangle })) {
                    return false;
                }
                record_damage(destination_target, scissor);
            }
            source.mark_gpu_synchronized(source_preparation.cpu_generation);
            destination.mark_gpu_synchronized(
                destination_preparation.cpu_generation);
            static_cast<void>(destination.mark_gpu_write(scissor));
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            std::lock_guard lock { mutex_ };
            discard_commands();
            return false;
        }
    }

    bool VulkanGlesRenderer::draw_host_texture(Target& source,
        Target& destination, HostSurfaceKey destination_key,
        HostSurfaceDescriptor destination_descriptor,
        std::span<const GpuVertex> vertices, HostRectangle viewport,
        HostRectangle scissor, HostCompositeMode mode,
        std::uint8_t global_alpha, VkSampler sampler, bool ordered_quad,
        std::optional<HostRectangle> source_clamp, bool panel, bool opaque,
        const VkClearValue* panel_clear)
    {
        if (vertices.size() < 3 || (ordered_quad && vertices.size() != 6) ||
            vertices.size() >
                std::numeric_limits<VkDeviceSize>::max() / sizeof(GpuVertex)) {
            return false;
        }
        auto key = host_texture_pipeline_key(mode, ordered_quad);
        if (panel)
            key.panel_format = presentation_format_;
        const auto selected_pipeline = pipeline(key);
        if (selected_pipeline == VK_NULL_HANDLE)
            return false;
        if (command_slot().draw_count == maximum_batch_draws)
            submit_commands(false, PerfSubmitReason::BatchCapacity);
        wait_for_slot(command_slot());
        const auto vertex_bytes =
            static_cast<VkDeviceSize>(vertices.size()) * sizeof(GpuVertex);
        if (command_slot().vertex.buffer != VK_NULL_HANDLE &&
            (vertex_bytes > command_slot().vertex.size ||
                command_slot().vertex_bytes_used >
                    command_slot().vertex.size - vertex_bytes)) {
            submit_commands(false, PerfSubmitReason::BatchCapacity);
            wait_for_slot(command_slot());
        }
        ensure_buffer(command_slot().vertex,
            std::max(minimum_vertex_arena_bytes, vertex_bytes),
            VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
        auto& commands = command_slot();
        const auto vertex_offset = commands.vertex_bytes_used;
        upload(commands.vertex, vertices.data(),
            static_cast<std::size_t>(vertex_bytes), vertex_offset);

        auto bindings = commands.written[0];
        // RGB copies must synthesize alpha one even for transparent source pixels.
        if (opaque && !source.image.opaque_view) {
            auto info = make_vulkan_structure<VkImageViewCreateInfo>(VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
            info.image = source.image.image;
            info.viewType = VK_IMAGE_VIEW_TYPE_2D;
            info.format = color_format;
            info.components.a = VK_COMPONENT_SWIZZLE_ONE;
            info.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
            require_success(vkCreateImageView(device_, &info, nullptr, &source.image.opaque_view),
                "vkCreateImageView(RGB copy)");
        }
        bindings[0] = { sampler, opaque ? source.image.opaque_view : source.image.view,
            source.image.incarnation };
        const auto descriptor = descriptor_for(commands, bindings);
        constexpr std::uint32_t dynamic_offset = 0;
        begin_commands();
        source.last_use_serial = batch_sequence_;
        if (!panel)
            snapshot_guest_target(destination);
        if (ordered_quad)
            ensure_stencil_framebuffer(destination);
        const auto framebuffer = ordered_quad ? destination.stencil_framebuffer
                                              : destination.framebuffer;
        // Keep consecutive draws in one pass. Framebuffer identity separates
        // color, depth and stencil attachments for the same target. Layout
        // transitions still require a barrier outside the render pass.
        if (render_pass_open_ &&
            (panel_clear || render_pass_target_ != destination_key ||
                render_pass_framebuffer_ != framebuffer ||
                source.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL ||
                destination.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL))
            end_render_pass();
        if (source.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            snapshot_guest_target(source);
            VkPipelineStageFlags source_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
            VkAccessFlags source_access =
                source.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                    ? VK_ACCESS_TRANSFER_READ_BIT
                    : VK_ACCESS_TRANSFER_WRITE_BIT;
            if (source.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                source_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                source_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            }
            transition_image(commands.command, source.image.image,
                source.layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                source_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                source_access, VK_ACCESS_SHADER_READ_BIT);
            source.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        }
        if (!panel)
            prepare_color_attachment(commands.command, destination);
        if (!render_pass_open_) {
            auto render_begin = make_vulkan_structure<VkRenderPassBeginInfo>(
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
            std::array<VkClearValue, 2> clear_values { };
            if (panel_clear) {
                render_begin.clearValueCount = 1;
                render_begin.pClearValues = panel_clear;
            } else if (panel) {
                clear_values[0].color.float32[3] = 1.0F;
                render_begin.clearValueCount = 1;
                render_begin.pClearValues = clear_values.data();
            } else if (ordered_quad) {
                render_begin.clearValueCount = 2;
                render_begin.pClearValues = clear_values.data();
            }
            render_begin.renderPass = panel_clear ? clear_render_pass_ :
                panel ? panel_pass_ : ordered_quad ? stencil_render_pass_ : render_pass_;
            render_begin.framebuffer = framebuffer;
            render_begin.renderArea.extent = { destination_descriptor.width,
                destination_descriptor.height };
            vkCmdBeginRenderPass(
                commands.command, &render_begin, VK_SUBPASS_CONTENTS_INLINE);
            render_pass_open_ = true;
            render_pass_framebuffer_ = framebuffer;
            render_pass_target_ = destination_key;
        }

        vkCmdBindPipeline(commands.command, VK_PIPELINE_BIND_POINT_GRAPHICS,
            selected_pipeline);
        vkCmdBindVertexBuffers(
            commands.command, 0, 1, &commands.vertex.buffer, &vertex_offset);
        vkCmdBindDescriptorSets(commands.command,
            VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 0, 1,
            &descriptor, 1, &dynamic_offset);
        VkViewport vulkan_viewport { };
        vulkan_viewport.x = static_cast<float>(viewport.x);
        vulkan_viewport.y = static_cast<float>(viewport.y);
        vulkan_viewport.width = static_cast<float>(viewport.width);
        vulkan_viewport.height = static_cast<float>(viewport.height);
        vulkan_viewport.minDepth = 0.0F;
        vulkan_viewport.maxDepth = 1.0F;
        vkCmdSetViewport(commands.command, 0, 1, &vulkan_viewport);
        VkRect2D vulkan_scissor { };
        vulkan_scissor.offset = { scissor.x, scissor.y };
        vulkan_scissor.extent = { scissor.width, scissor.height };
        vkCmdSetScissor(commands.command, 0, 1, &vulkan_scissor);
        const auto alpha = static_cast<float>(global_alpha) / 255.0F;
        const std::array blend_constant { alpha, alpha, alpha, alpha };
        vkCmdSetDepthBias(commands.command, 0, 0, 0);
        vkCmdSetBlendConstants(commands.command, blend_constant.data());
        // A negative origin denotes already normalized texture coordinates.
        std::array<float, 4> bounds { -1.0F };
        if (source_clamp) {
            const auto& rect = *source_clamp;
            bounds = { static_cast<float>(rect.x), static_cast<float>(rect.y),
                static_cast<float>(static_cast<std::uint32_t>(rect.x) + rect.width - 1),
                static_cast<float>(static_cast<std::uint32_t>(rect.y) + rect.height - 1) };
        }
        vkCmdPushConstants(commands.command, pipeline_layout_,
            VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(bounds), bounds.data());
        if (ordered_quad) {
            // The first triangle owns any overlap. Start each pass at zero
            // and give each draw a distinct nonzero value in the 8-bit stencil.
            static_assert(maximum_batch_draws <= 0xffU);
            vkCmdSetStencilReference(commands.command, VK_STENCIL_FACE_FRONT_AND_BACK,
                static_cast<std::uint32_t>(commands.draw_count) + 1);
        }
        vkCmdDraw(commands.command,
            static_cast<std::uint32_t>(vertices.size()), 1U, 0U, 0U);
        bound_ = {};
        if (isolate_feedback_ && !panel && !ordered_quad)
            track_color_write(vulkan_scissor);
        ++commands.draw_count;
        commands.vertex_bytes_used += vertex_bytes;
        return true;
    }

    bool VulkanGlesRenderer::encode_copy(HostSurface& source,
        HostSurface& destination, HostRectangle source_rectangle,
        HostRectangle destination_rectangle, HostCompositeMode mode,
        std::uint8_t global_alpha, HostFilter filter, HostRotation rotation,
        std::optional<HostRectangle> clip, const ColorBlit* transfer,
        const VkClearValue* panel_clear)
    {
        const bool flip = rotation == HostRotation::FlipVertical;
        const bool flip_x = transfer && transfer->flip_x;
        const bool opaque = transfer && transfer->opaque;
        if (source.key() == destination.key())
            return false;
        if (!transfer && ((flip && (mode != HostCompositeMode::Copy || clip ||
                                      filter != HostFilter::Linear)) ||
                            ((mode != HostCompositeMode::Copy ||
                                 (rotation != HostRotation::Identity && !flip)) &&
                                filter == HostFilter::Linear))) {
            return false;
        }
        const auto source_descriptor = source.descriptor();
        const auto destination_descriptor = destination.descriptor();
        const auto valid = [](HostSurfaceDescriptor descriptor,
                               HostRectangle rectangle) {
            return rectangle.x >= 0 && rectangle.y >= 0 &&
                   rectangle.width != 0 && rectangle.height != 0 &&
                   rectangle.width <= descriptor.width &&
                   rectangle.height <= descriptor.height &&
                   static_cast<std::uint32_t>(rectangle.x) <=
                       descriptor.width - rectangle.width &&
                   static_cast<std::uint32_t>(rectangle.y) <=
                       descriptor.height - rectangle.height;
        };
        if (!valid(source_descriptor, source_rectangle) ||
            !valid(destination_descriptor, destination_rectangle) ||
            (clip && !valid(destination_descriptor, *clip))) {
            return false;
        }
        const auto right = [](HostRectangle rectangle) {
            return static_cast<std::int64_t>(rectangle.x) + rectangle.width;
        };
        const auto bottom = [](HostRectangle rectangle) {
            return static_cast<std::int64_t>(rectangle.y) + rectangle.height;
        };
        auto scissor_rectangle = clip.value_or(destination_rectangle);
        const auto scissor_left =
            std::max(scissor_rectangle.x, destination_rectangle.x);
        const auto scissor_top =
            std::max(scissor_rectangle.y, destination_rectangle.y);
        const auto scissor_right =
            std::min(right(scissor_rectangle), right(destination_rectangle));
        const auto scissor_bottom =
            std::min(bottom(scissor_rectangle), bottom(destination_rectangle));
        if (scissor_right <= scissor_left || scissor_bottom <= scissor_top) {
            return true;
        }
        scissor_rectangle = { scissor_left, scissor_top,
            static_cast<std::uint32_t>(scissor_right - scissor_left),
            static_cast<std::uint32_t>(scissor_bottom - scissor_top) };

        auto source_preparation = capture_surface_preparation(source);
        // The panel's opaque copy and preservation copy replace all pixels
        // of a leased scanout. Avoid uploading its obsolete CPU shadow.
        const bool scanout_copy = destination_descriptor.kind == PerfSurfaceKind::Scanout &&
            mode == HostCompositeMode::Copy && global_alpha == 255 && !clip &&
            rotation == HostRotation::Identity && filter == HostFilter::Nearest;
        const HostRectangle full { 0, 0, destination_descriptor.width, destination_descriptor.height };
        if (panel_clear && (scissor_rectangle != full || transfer ||
                mode != HostCompositeMode::PremultipliedSourceOver ||
                destination_descriptor.kind != PerfSurfaceKind::Scanout))
            return false;
        const bool overwrite = scissor_rectangle == full &&
            (transfer || scanout_copy || (panel_clear && can_discard_contents(destination)));
        SurfacePreparation destination_preparation;
        if (overwrite) {
            const auto versions = destination.generations();
            destination_preparation.cpu_generation = versions.cpu;
            destination_preparation.gpu_generation = versions.gpu;
        } else
            destination_preparation = capture_surface_preparation(destination);

        try {
            {
                std::lock_guard lock { mutex_ };
                auto& source_target =
                    prepare_host_surface(source, source_preparation.cpu_frame,
                        source_preparation.cpu_generation,
                        source_preparation.gpu_generation,
                        std::move(source_preparation.cpu_damage));
                auto& destination_target = overwrite
                    ? ensure_target(destination.key(), destination_descriptor.width, destination_descriptor.height)
                    : prepare_host_surface(destination,
                    destination_preparation.cpu_frame,
                    destination_preparation.cpu_generation,
                    destination_preparation.gpu_generation,
                    std::move(destination_preparation.cpu_damage));
                // Preserve the full fill's failure on a lost GPU-only
                // binding. A failed deferred import cannot supply a baseline.
                if (!source_target.valid || (!destination_target.valid &&
                        (!overwrite || (panel_clear && destination_preparation.gpu_generation >
                            destination_preparation.cpu_generation))))
                    return false;
                // Both rectangles are in bounds, so a full extent implies zero origin.
                const bool same_size = source_rectangle.width == destination_rectangle.width &&
                                       source_rectangle.height == destination_rectangle.height;
                const bool whole_resource_copy = same_size &&
                    source_rectangle.width == source_descriptor.width &&
                    source_rectangle.height == source_descriptor.height &&
                    destination_rectangle.width == destination_descriptor.width &&
                    destination_rectangle.height == destination_descriptor.height;
                // A 1:1 nearest copy samples exact texel centers. Keep partial
                // copies in the color pass without switching to transfer layouts.
                const bool draw_partial_copy =
                    !transfer && same_size && !whole_resource_copy && filter == HostFilter::Nearest;
                if (opaque || mode != HostCompositeMode::Copy ||
                    (rotation != HostRotation::Identity && !flip) || draw_partial_copy ||
                    scissor_rectangle != destination_rectangle) {
                    constexpr auto vertex_count = 6U;
                    const auto u0 = static_cast<float>(source_rectangle.x) /
                                    static_cast<float>(source_descriptor.width);
                    const auto v0 =
                        static_cast<float>(source_rectangle.y) /
                        static_cast<float>(source_descriptor.height);
                    const auto u1 =
                        static_cast<float>(
                            source_rectangle.x +
                            static_cast<std::int32_t>(source_rectangle.width)) /
                        static_cast<float>(source_descriptor.width);
                    const auto v1 =
                        static_cast<float>(
                            source_rectangle.y + static_cast<std::int32_t>(
                                                     source_rectangle.height)) /
                        static_cast<float>(source_descriptor.height);
                    const auto alpha =
                        static_cast<float>(global_alpha) / 255.0F;
                    const auto crossfade =
                        mode == HostCompositeMode::ConstantAlphaCrossfade;
                    const auto rgb =
                        mode == HostCompositeMode::PremultipliedSourceOver
                            ? alpha
                            : 1.0F;
                    const std::array<float, 4> color { rgb, rgb, rgb,
                        mode == HostCompositeMode::Copy || crossfade ? 1.0F
                                                                     : alpha };
                    std::array<std::array<float, 2>, 4> texture { {
                        { u0, v0 },
                        { u1, v0 },
                        { u0, v1 },
                        { u1, v1 },
                    } };
                    if (flip_x) {
                        std::swap(texture[0], texture[1]);
                        std::swap(texture[2], texture[3]);
                    }
                    if (flip) {
                        std::swap(texture[0], texture[2]);
                        std::swap(texture[1], texture[3]);
                    }
                    if (rotation == HostRotation::Clockwise90) {
                        texture = { {
                            { u0, v1 },
                            { u0, v0 },
                            { u1, v1 },
                            { u1, v0 },
                        } };
                    } else if (rotation == HostRotation::Rotate180) {
                        texture = { {
                            { u1, v1 },
                            { u0, v1 },
                            { u1, v0 },
                            { u0, v0 },
                        } };
                    } else if (rotation == HostRotation::Clockwise270) {
                        texture = { {
                            { u1, v0 },
                            { u1, v1 },
                            { u0, v0 },
                            { u0, v1 },
                        } };
                    }
                    const std::array<GpuVertex, vertex_count> vertices {
                        GpuVertex { { -1.0F, 1.0F, 0.0F, 1.0F }, color,
                            texture[0], { } },
                        GpuVertex { { 1.0F, 1.0F, 0.0F, 1.0F }, color,
                            texture[1], { } },
                        GpuVertex { { -1.0F, -1.0F, 0.0F, 1.0F }, color,
                            texture[2], { } },
                        GpuVertex { { -1.0F, -1.0F, 0.0F, 1.0F }, color,
                            texture[2], { } },
                        GpuVertex { { 1.0F, 1.0F, 0.0F, 1.0F }, color,
                            texture[1], { } },
                        GpuVertex { { 1.0F, -1.0F, 0.0F, 1.0F }, color,
                            texture[3], { } }
                    };
                    if (!draw_host_texture(source_target, destination_target,
                            destination.key(), destination_descriptor, vertices,
                            destination_rectangle, scissor_rectangle, mode,
                            global_alpha, transfer ? (filter == HostFilter::Linear
                                ? host_linear_sampler_ : host_clamp_sampler_) : source_target.image.sampler,
                            false, {}, false, opaque, panel_clear))
                        return false;
                } else {
                    begin_commands();
                    source_target.last_use_serial = batch_sequence_;
                    snapshot_guest_target(destination_target);
                    end_render_pass();
                    // Both independent images enter the same transfer. Issue
                    // one dependency, keeping each image's access masks and
                    // the WAW barrier for a repeated transfer destination.
                    std::array<VkImageMemoryBarrier, 2> barriers;
                    std::uint32_t barrier_count = 0;
                    VkPipelineStageFlags stages = 0;
                    const auto prepare = [&](Target& target, VkImageLayout layout, VkAccessFlags access) {
                        auto& barrier = barriers[barrier_count++];
                        barrier = make_vulkan_structure<VkImageMemoryBarrier>(
                            VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
                        barrier.image = target.image.image;
                        barrier.oldLayout = target.layout;
                        barrier.newLayout = layout;
                        barrier.dstAccessMask = access;
                        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
                        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
                        switch (target.layout) {
                        case VK_IMAGE_LAYOUT_UNDEFINED:
                            stages |= VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                            break;
                        case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
                            stages |= VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                            barrier.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                            break;
                        case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL:
                            stages |= VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
                            barrier.srcAccessMask = VK_ACCESS_SHADER_READ_BIT;
                            break;
                        default:
                            stages |= VK_PIPELINE_STAGE_TRANSFER_BIT;
                            barrier.srcAccessMask = target.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
                                ? VK_ACCESS_TRANSFER_READ_BIT : VK_ACCESS_TRANSFER_WRITE_BIT;
                            break;
                        }
                        target.layout = layout;
                    };
                    if (source_target.layout != VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                        snapshot_guest_target(source_target);
                        prepare(source_target, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT);
                    }
                    prepare(destination_target, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT);
                    vkCmdPipelineBarrier(command_slot().command, stages, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, nullptr, 0, nullptr, barrier_count, barriers.data());

                    if (same_size && !flip && !flip_x) {
                        VkImageCopy copy { };
                        copy.srcSubresource.aspectMask =
                            VK_IMAGE_ASPECT_COLOR_BIT;
                        copy.srcSubresource.layerCount = 1;
                        copy.srcOffset = { source_rectangle.x,
                            source_rectangle.y, 0 };
                        copy.dstSubresource.aspectMask =
                            VK_IMAGE_ASPECT_COLOR_BIT;
                        copy.dstSubresource.layerCount = 1;
                        copy.dstOffset = { destination_rectangle.x,
                            destination_rectangle.y, 0 };
                        copy.extent = { source_rectangle.width,
                            source_rectangle.height, 1 };
                        vkCmdCopyImage(command_slot().command,
                            source_target.image.image,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            destination_target.image.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &copy);
                    } else {
                        VkImageBlit blit { };
                        blit.srcSubresource.aspectMask =
                            VK_IMAGE_ASPECT_COLOR_BIT;
                        blit.srcSubresource.layerCount = 1;
                        blit.srcOffsets[0] = { source_rectangle.x,
                            source_rectangle.y, 0 };
                        blit.srcOffsets[1] = { source_rectangle.x +
                                                   static_cast<std::int32_t>(
                                                       source_rectangle.width),
                            source_rectangle.y + static_cast<std::int32_t>(
                                                     source_rectangle.height),
                            1 };
                        if (flip_x)
                            std::swap(blit.srcOffsets[0].x, blit.srcOffsets[1].x);
                        if (flip)
                            std::swap(blit.srcOffsets[0].y, blit.srcOffsets[1].y);
                        blit.dstSubresource.aspectMask =
                            VK_IMAGE_ASPECT_COLOR_BIT;
                        blit.dstSubresource.layerCount = 1;
                        blit.dstOffsets[0] = { destination_rectangle.x,
                            destination_rectangle.y, 0 };
                        blit.dstOffsets[1] = {
                            destination_rectangle.x +
                                static_cast<std::int32_t>(
                                    destination_rectangle.width),
                            destination_rectangle.y +
                                static_cast<std::int32_t>(
                                    destination_rectangle.height),
                            1
                        };
                        vkCmdBlitImage(command_slot().command,
                            source_target.image.image,
                            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            destination_target.image.image,
                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit,
                            filter == HostFilter::Linear ? VK_FILTER_LINEAR
                                                         : VK_FILTER_NEAREST);
                    }
                }
                if (overwrite) {
                    destination_target.kind = destination_descriptor.kind;
                    destination_target.valid = true;
                    destination_target.cpu_generation = destination_preparation.cpu_generation;
                    destination_target.direct_read_since_cache = false;
                }
                record_damage(destination_target, scissor_rectangle);
            }
            source.mark_gpu_synchronized(source_preparation.cpu_generation);
            destination.mark_gpu_synchronized(
                destination_preparation.cpu_generation);
            static_cast<void>(destination.mark_gpu_write(scissor_rectangle));
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            std::lock_guard lock { mutex_ };
            discard_commands();
            return false;
        }
    }

    bool VulkanGlesRenderer::encode_copy_triangles(HostSurface& source,
        HostSurface& destination,
        std::span<const HostTexturedVertex> host_vertices,
        HostRectangle scissor, HostCompositeMode mode,
        std::uint8_t global_alpha, HostFilter filter)
    {
        if (source.key() == destination.key() ||
            filter != HostFilter::Nearest) {
            return false;
        }
        const auto source_descriptor = source.descriptor();
        const auto destination_descriptor = destination.descriptor();
        const auto valid_scissor =
            scissor.x >= 0 && scissor.y >= 0 && scissor.width != 0 &&
            scissor.height != 0 &&
            scissor.width <= destination_descriptor.width &&
            scissor.height <= destination_descriptor.height &&
            static_cast<std::uint32_t>(scissor.x) <=
                destination_descriptor.width - scissor.width &&
            static_cast<std::uint32_t>(scissor.y) <=
                destination_descriptor.height - scissor.height;
        const auto valid_positions = std::ranges::all_of(
            host_vertices, [](const HostTexturedVertex& vertex) {
                return std::isfinite(vertex.position.x) &&
                       std::isfinite(vertex.position.y);
            });
        const auto valid_texture = std::ranges::all_of(
            host_vertices, [](const HostTexturedVertex& vertex) {
                return std::isfinite(vertex.texture.x) &&
                       std::isfinite(vertex.texture.y);
            });
        if (!valid_scissor || !valid_positions || !valid_texture ||
            host_vertices.size() < 3 || host_vertices.size() % 3 != 0 ||
            source_descriptor.width == 0 || source_descriptor.height == 0 ||
            destination_descriptor.width == 0 ||
            destination_descriptor.height == 0) {
            return false;
        }

        const auto alpha = static_cast<float>(global_alpha) / 255.0F;
        const auto crossfade =
            mode == HostCompositeMode::ConstantAlphaCrossfade;
        const auto rgb =
            mode == HostCompositeMode::PremultipliedSourceOver ? alpha : 1.0F;
        const std::array<float, 4> color { rgb, rgb, rgb,
            mode == HostCompositeMode::Copy || crossfade ? 1.0F : alpha };
        std::vector<GpuVertex> vertices(host_vertices.size());
        for (std::size_t index = 0; index < vertices.size(); ++index) {
            vertices[index] = GpuVertex {
                { 2.0F * host_vertices[index].position.x /
                            static_cast<float>(destination_descriptor.width) -
                        1.0F,
                    1.0F -
                        2.0F * host_vertices[index].position.y /
                            static_cast<float>(destination_descriptor.height),
                    0.0F, 1.0F },
                color,
                { host_vertices[index].texture.x /
                        static_cast<float>(source_descriptor.width),
                    host_vertices[index].texture.y /
                        static_cast<float>(source_descriptor.height) },
                { }
            };
        }

        auto source_preparation = capture_surface_preparation(source);
        auto destination_preparation = capture_surface_preparation(destination);

        try {
            {
                std::lock_guard lock { mutex_ };
                auto& source_target =
                    prepare_host_surface(source, source_preparation.cpu_frame,
                        source_preparation.cpu_generation,
                        source_preparation.gpu_generation,
                        std::move(source_preparation.cpu_damage));
                auto& destination_target = prepare_host_surface(destination,
                    destination_preparation.cpu_frame,
                    destination_preparation.cpu_generation,
                    destination_preparation.gpu_generation,
                    std::move(destination_preparation.cpu_damage));
                if (!source_target.valid || !destination_target.valid ||
                    !draw_host_texture(source_target, destination_target,
                        destination.key(), destination_descriptor, vertices,
                        { 0, 0, destination_descriptor.width,
                            destination_descriptor.height },
                        scissor, mode, global_alpha, host_clamp_sampler_)) {
                    return false;
                }
                record_damage(destination_target, scissor);
            }
            source.mark_gpu_synchronized(source_preparation.cpu_generation);
            destination.mark_gpu_synchronized(
                destination_preparation.cpu_generation);
            static_cast<void>(destination.mark_gpu_write(scissor));
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            std::lock_guard lock { mutex_ };
            discard_commands();
            return false;
        }
    }

    void VulkanGlesRenderer::with_images(VulkanSurfaceBatch& images,
        const std::function<void()>& execute)
    {
        std::map<HostSurfaceKey, SurfacePreparation> preparations;
        for (auto& [key, item] : images) {
            auto reader = item.written ? item.surface->reader() : nullptr;
            if (!item.surface->work_succeeded(gles_executing_work_sequence()) ||
                (reader && !reader->ready()))
                throw std::runtime_error("Metal surface has pending or failed GLES work");
            preparations.emplace(key, capture_surface_preparation(*item.surface,
                PerfCpuMapReason::Internal));
        }
        std::lock_guard lock { mutex_ };
        // Retire earlier GLES recording independently. Failure while preparing
        // a Metal attachment must never discard unrelated frontend commands.
        submit_commands(false, PerfSubmitReason::GlesSync);
        try {
            for (auto& [key, item] : images) {
                auto& p = preparations.at(key);
                auto& target = prepare_host_surface(*item.surface, p.cpu_frame,
                    p.cpu_generation, p.gpu_generation, std::move(p.cpu_damage));
                if (!target.valid)
                    throw std::runtime_error("Metal surface unavailable");
                item.image = target.image.image;
                item.view = target.image.view;
                item.layout = target.layout;
            }
            submit_commands(false, PerfSubmitReason::GlesSync);
        } catch (...) {
            discard_commands();
            throw;
        }
        execute();
        for (auto& [key, item] : images) {
            auto& target = targets_.at(key);
            target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            if (item.written) {
                const HostRectangle damage { 0, 0, target.image.width,
                    target.image.height };
                record_damage(target, damage);
                (void)item.surface->mark_gpu_write(damage);
            }
        }
    }

    HostNativeImage VulkanGlesRenderer::native_image(
        const HostSurface& surface) const
    {
        const auto gpu_generation = surface.gpu_generation();
        std::lock_guard lock { mutex_ };
        try {
            const_cast<VulkanGlesRenderer*>(this)->flush_imports();
        } catch (...) {
            return {};
        }
        const auto found = targets_.find(surface.key());
        if (found == targets_.end() || !found->second.valid)
            return { };
        return HostNativeImage { HostNativeImage::Api::Vulkan,
            reinterpret_cast<std::uintptr_t>(device_),
            reinterpret_cast<std::uintptr_t>(found->second.image.image),
            static_cast<std::uint32_t>(found->second.layout),
            surface.descriptor(), gpu_generation };
    }

    std::unique_ptr<CommandEncoder> VulkanGlesRenderer::create_command_encoder()
    {
        return std::make_unique<Encoder>(*this);
    }

    HostGraphicsDevice::PresentResult VulkanGlesRenderer::present(
        const std::shared_ptr<HostSurface>& surface)
    {
        return present(surface, { });
    }

    HostGraphicsDevice::PresentResult VulkanGlesRenderer::present(
        const std::shared_ptr<HostSurface>& surface,
        std::chrono::nanoseconds nominal_period)
    {
        return present_panel(surface, nominal_period,
            DisplayOrientation::Portrait, 255, nullptr);
    }

    HostGraphicsDevice::PresentResult VulkanGlesRenderer::present_panel(
        const std::shared_ptr<HostSurface>& surface,
        std::chrono::nanoseconds nominal_period, DisplayOrientation orientation,
        std::uint8_t backlight, std::chrono::steady_clock::time_point* submitted_at)
    {
        if (!surface)
            return PresentResult::Failed;
        if (const auto writer = surface->writer(); writer && !writer->succeeded())
            return writer->ready() ? PresentResult::Failed : PresentResult::Skipped;
        last_failure_reason_.store(
            PerfFallbackReason::None, std::memory_order_relaxed);
        const auto deadline = std::chrono::steady_clock::now() +
            (nominal_period.count() > 0 ? nominal_period : std::chrono::milliseconds { 16 });
        std::lock_guard lifetime { present_mutex_ };
        std::unique_lock lock { mutex_ };
        try {
            return present_target(*surface, nominal_period, orientation,
                backlight, lock, deadline, submitted_at);
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            if (!lock.owns_lock())
                lock.lock();
            static_cast<void>(wait_device_idle());
            // A failed recording may own an acquired image and a signalled
            // semaphore that was never consumed by a queue submission.
            destroy_presentation_swapchain();
            return PresentResult::Failed;
        }
    }

    bool VulkanGlesRenderer::refresh_presentation_surface()
    {
        if (!presenter_.create_surface || instance_ == VK_NULL_HANDLE ||
            device_ == VK_NULL_HANDLE) {
            return false;
        }
        try {
            std::lock_guard lifetime { present_mutex_ };
            std::lock_guard lock { mutex_ };
            return recreate_presentation_surface();
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            return false;
        }
    }

    bool VulkanGlesRenderer::release_presentation_surface()
    {
        std::lock_guard lifetime { present_mutex_ };
        std::lock_guard lock { mutex_ };
        if (device_ != VK_NULL_HANDLE &&
            wait_device_idle() != VK_SUCCESS) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
        }
        destroy_presentation_swapchain();
        if (presentation_surface_ != VK_NULL_HANDLE &&
            instance_ != VK_NULL_HANDLE) {
            vkDestroySurfaceKHR(instance_, presentation_surface_, nullptr);
        }
        presentation_surface_ = VK_NULL_HANDLE;
        return true;
    }

    bool VulkanGlesRenderer::draw(DisplayFrame& frame,
        GlesRenderTargetKey target, std::span<const GlesRasterVertex> vertices,
        std::uint32_t mode, const GlesRasterState& state)
    {
        const auto fetches_framebuffer =
            std::ranges::any_of(state.texture_units, [](const auto& unit) {
                return unit.enabled && unit.framebuffer_fetch;
            });
        if (!fetches_framebuffer)
            return draw_batch(frame, target, vertices, mode, state);

        // Framebuffer fetch is coherent between primitives, including those in
        // one guest draw. Only pixel-local, disjoint reads can share a snapshot.
        const auto local_fetch = std::ranges::none_of(state.texture_units,
            [](const auto& u) { return u.samples_render_target && !u.framebuffer_fetch; });
        const auto batch =
            GlesPrimitiveAssembler::assemble(vertices, mode, state);
        if (!batch)
            return false;
        const auto source = batch->vertices();
        auto primitive_state = state;
        if (batch->ignores_culling())
            primitive_state.cull_enabled = false;
        const auto emit = [&](std::size_t a, std::size_t b, std::size_t c) {
            const std::array triangle { source[a], source[b], source[c] };
            return draw_batch(
                frame, target, triangle, gles_abi::triangles, primitive_state);
        };
        if (batch->mode() == gles_abi::triangles) {
            auto remaining = source;
            while (remaining.size() >= 3) {
                const auto n = local_fetch ? fetch_batch_vertices(remaining) : 3U;
                if (!draw_batch(frame, target, remaining.first(n),
                        gles_abi::triangles, primitive_state))
                    return false;
                remaining = remaining.subspan(n);
            }
        } else if (batch->mode() == gles_abi::triangle_strip) {
            for (std::size_t i = 2U; i < source.size(); ++i)
                if (!emit(i - 2U + (i & 1U), i - 1U - (i & 1U), i))
                    return false;
        } else if (batch->mode() == gles_abi::triangle_fan) {
            for (std::size_t i = 2U; i < source.size(); ++i)
                if (!emit(0U, i - 1U, i))
                    return false;
        }
        return true;
    }

    bool VulkanGlesRenderer::draw_batch(DisplayFrame& frame,
        GlesRenderTargetKey target, std::span<const GlesRasterVertex> vertices,
        std::uint32_t mode, const GlesRasterState& state,
        bool blend_to_premultiplied, std::optional<PreparedTarget> prepared)
    {
        // CPU readback takes HostSurface before the renderer mutex.  Resolve
        // the inverse dependency here before serializing Vulkan state so
        // texture selection cannot deadlock a concurrent readback.
        if (!prepared && frame.host_surface && frame.host_surface->key() == target) {
            prepared.emplace(*frame.host_surface,
                capture_surface_preparation(*frame.host_surface));
        }
        // The raster packet owns immutable textures throughout draw_batch.
        // Resolve each name and base level once, before taking the GPU lock.
        std::array<const GlesResourceStore::Texture*, gles_abi::texture_unit_count> textures {};
        std::array<const GlesResourceStore::TextureLevel*, gles_abi::texture_unit_count> base_levels {};
        std::array<bool, gles_abi::texture_unit_count> gpu_newer_host_surfaces {};
        for (std::size_t index = 0; index < gpu_newer_host_surfaces.size();
            ++index) {
            const auto& unit = state.texture_units[index];
            if (!unit.enabled || unit.texture == 0 ||
                state.resources == nullptr)
                continue;
            const auto* texture = state.resources->texture(unit.texture);
            if (!texture)
                continue;
            const auto level = texture->levels.find(0);
            if (level == texture->levels.end())
                continue;
            const auto& image = level->second;
            if (image.width && image.height && (image.host_surface || image.surface_id ||
                    image.pixel_count() == static_cast<std::size_t>(image.width) * image.height)) {
                textures[index] = texture;
                base_levels[index] = &image;
            }
            if (!image.host_surface || image.host_surface->key() == target)
                continue;
            const auto& surface = *image.host_surface;
            // An owned native input has no CPU pixels. An earlier readback
            // may publish the surface cache after that input was prepared;
            // it does not change which image this draw must sample.
            if (level->second.pixels().empty() ||
                surface.generations().gpu_newer())
                gpu_newer_host_surfaces[index] = true;
        }
        std::lock_guard lock { mutex_ };
        last_failure_reason_.store(
            PerfFallbackReason::None, std::memory_order_relaxed);
        const auto cpu_frame_valid =
            frame.pixels.size() ==
            static_cast<std::size_t>(frame.width) * frame.height;
        if (frame.width == 0 || frame.height == 0 ||
            (!prepared && !cpu_frame_valid) ||
            state.viewport_width == 0 || state.viewport_height == 0) {
            last_failure_reason_.store(
                PerfFallbackReason::InvalidTarget, std::memory_order_relaxed);
            return false;
        }
        if (!GlesPrimitiveAssembler::supports(mode)) {
            last_failure_reason_.store(PerfFallbackReason::UnsupportedPrimitive,
                std::memory_order_relaxed);
            return false;
        }
        if (std::any_of(vertices.begin(), vertices.end(),
                [](const GlesRasterVertex& vertex) {
                    return vertex.position[3] == 0.0F;
                })) {
            last_failure_reason_.store(
                PerfFallbackReason::InvalidVertex, std::memory_order_relaxed);
            return false;
        }
        const auto primitive =
            GlesPrimitiveAssembler::assemble(vertices, mode, state);
        if (!primitive) {
            last_failure_reason_.store(
                PerfFallbackReason::InvalidVertex, std::memory_order_relaxed);
            return false;
        }
        const auto primitive_vertices = primitive->vertices();
        if (primitive_vertices.size() < 3)
            return true;
        if (state.blend_enabled &&
            (!blend_factor(state.blend_source) ||
                !blend_factor(state.blend_destination))) {
            last_failure_reason_.store(PerfFallbackReason::UnsupportedBlend,
                std::memory_order_relaxed);
            return false;
        }

        std::int64_t scissor_left = 0;
        std::int64_t scissor_bottom = 0;
        std::int64_t scissor_right = frame.width;
        std::int64_t scissor_top = frame.height;
        if (state.scissor_enabled) {
            const auto requested_left =
                static_cast<std::int64_t>(state.scissor_box[0]);
            const auto requested_bottom =
                static_cast<std::int64_t>(state.scissor_box[1]);
            const auto requested_right =
                requested_left +
                std::max<std::int64_t>(0, state.scissor_box[2]);
            const auto requested_top =
                requested_bottom +
                std::max<std::int64_t>(0, state.scissor_box[3]);
            scissor_left =
                std::clamp<std::int64_t>(requested_left, 0, frame.width);
            scissor_bottom =
                std::clamp<std::int64_t>(requested_bottom, 0, frame.height);
            scissor_right =
                std::clamp<std::int64_t>(requested_right, 0, frame.width);
            scissor_top =
                std::clamp<std::int64_t>(requested_top, 0, frame.height);
            if (scissor_right <= scissor_left ||
                scissor_top <= scissor_bottom) {
                return true;
            }
        }

        VkViewport viewport { };
        viewport.x = static_cast<float>(state.viewport_x);
        viewport.y = state.render_target_inverted_vertical
                         ? static_cast<float>(state.viewport_y)
                         : static_cast<float>(frame.height) -
                               static_cast<float>(state.viewport_y) -
                               static_cast<float>(state.viewport_height);
        viewport.width = static_cast<float>(state.viewport_width);
        viewport.height = static_cast<float>(state.viewport_height);
        viewport.minDepth = state.depth.range_near;
        viewport.maxDepth = state.depth.range_far;
        VkRect2D scissor { };
        scissor.offset.x = static_cast<std::int32_t>(scissor_left);
        scissor.offset.y = static_cast<std::int32_t>(
            state.render_target_inverted_vertical
                ? scissor_bottom
                : static_cast<std::int64_t>(frame.height) - scissor_top);
        scissor.extent.width =
            static_cast<std::uint32_t>(scissor_right - scissor_left);
        scissor.extent.height =
            static_cast<std::uint32_t>(scissor_top - scissor_bottom);

        const auto triangles = primitive->mode() == gles_abi::triangles
                                   ? primitive_vertices.size() / 3U
                                   : primitive_vertices.size() - 2U;
        if (triangles > std::numeric_limits<std::uint32_t>::max() / 3U)
            return false;
        // Keep at most 18 KiB of vertex storage between small UI draws.
        constexpr std::size_t scratch_limit = 192;
        std::vector<GpuVertex> large;
        auto& expanded = triangles * 3U <= scratch_limit ? vertex_scratch_ : large;
        expanded.clear();
        expanded.reserve(triangles * 3U);
        expand_vertices(expanded, primitive_vertices, primitive->mode(),
            state, primitive->ignores_culling());
        if (expanded.empty())
            return true;
        PipelineKey pipeline_key;
        pipeline_key.blend_enabled = state.blend_enabled;
        pipeline_key.blend_alpha = state.blend_alpha;
        pipeline_key.depth_bias =
            !primitive->ignores_culling() &&
            (state.polygon_factor != 0 || state.polygon_units != 0);
        pipeline_key.blend_source = state.blend_source;
        pipeline_key.blend_destination = state.blend_destination;
        if (state.blend_enabled) {
            pipeline_key.color_blend_op = blend_op(state.blend_equation_rgb);
            pipeline_key.alpha_blend_op = blend_op(state.blend_equation_alpha);
        }
        pipeline_key.straight_source_over =
            state.blend_enabled && !state.blend_alpha &&
            (blend_to_premultiplied || state.render_target_premultiplied) &&
            pipeline_key.color_blend_op == VK_BLEND_OP_ADD &&
            pipeline_key.alpha_blend_op == VK_BLEND_OP_ADD &&
            state.blend_source == gles_abi::source_alpha &&
            state.blend_destination == gles_abi::one_minus_source_alpha;
        if (state.stencil_test && state.stencil_identity) {
            pipeline_key.guest_stencil = true;
            pipeline_key.clockwise =
                (state.front_face == gles_abi::clockwise) !=
                state.render_target_inverted_vertical;
            pipeline_key.front = { state.stencil_func_front,
                state.stencil_fail_front, state.stencil_zfail_front,
                state.stencil_zpass_front };
            pipeline_key.back = { state.stencil_func_back,
                state.stencil_fail_back, state.stencil_zfail_back,
                state.stencil_zpass_back };
            if (primitive->ignores_culling())
                pipeline_key.back = pipeline_key.front;
        }
        if (state.depth.test && state.depth.attachment) {
            pipeline_key.depth_function = state.depth.function;
            pipeline_key.depth_write = state.depth.write;
        }
        for (std::size_t component = 0; component < state.color_mask.size();
            ++component) {
            if (state.color_mask[component]) {
                pipeline_key.color_mask |=
                    static_cast<std::uint8_t>(1U << component);
            }
        }
        try {
            pipeline_key.simple_units = simple_texture_units(state);
            // Depth/stencil passes and nonlocal feedback retain the sampled
            // snapshot. Only the destination operation reads this subpass.
            const auto dest = state.fragment_operation_texture_unit;
            pipeline_key.input_attachment = !pipeline_key.depth_function &&
                !pipeline_key.guest_stencil && dest < state.texture_units.size() &&
                state.texture_units[dest].enabled &&
                state.texture_units[dest].framebuffer_fetch &&
                state.texture_units[dest].samples_render_target &&
                state.fragment_operation != GlesFragmentOperation::TextureEnvironment &&
                state.filter.operation == GlesFilterProfile::Operation::None &&
                std::ranges::none_of(state.texture_units, [](const auto& u) {
                    return u.samples_render_target && !u.framebuffer_fetch;
                });
            const auto selected_pipeline = pipeline(pipeline_key);
            if (selected_pipeline == VK_NULL_HANDLE) {
                last_failure_reason_.store(
                    PerfFallbackReason::PipelineUnavailable,
                    std::memory_order_relaxed);
                return false;
            }

            const auto frame_bytes = static_cast<VkDeviceSize>(frame.width) *
                                     frame.height * sizeof(std::uint32_t);
            // vkCmdClearAttachments ignores stencil write masks. A masked
            // clear uses a colorless full-screen triangle with REPLACE.
            const bool masked_clear =
                pipeline_key.guest_stencil &&
                (state.stencil_clear_mask & 0xffU) != 0xffU;
            const auto draw_bytes =
                static_cast<VkDeviceSize>(expanded.size()) * sizeof(GpuVertex);
            const auto vertex_bytes =
                draw_bytes + (masked_clear ? 3U * sizeof(GpuVertex) : 0U);
            VkPipeline clear_pipeline = VK_NULL_HANDLE;
            if (masked_clear) {
                PipelineKey clear_key;
                clear_key.host_copy = true;
                clear_key.guest_stencil = true;
                clear_key.front = clear_key.back = { gles_abi::always, 0x1e00,
                    0x1e00, 0x1e01 };
                clear_pipeline = pipeline(clear_key);
            }
            auto& gpu_target =
                prepared
                    ? prepare_host_surface(prepared->surface,
                          prepared->preparation.cpu_frame,
                          prepared->preparation.cpu_generation,
                          prepared->preparation.gpu_generation,
                          std::move(prepared->preparation.cpu_damage))
                    : ensure_target(target, frame.width, frame.height);
            if (prepared && !gpu_target.valid) {
                last_failure_reason_.store(PerfFallbackReason::InvalidTarget,
                    std::memory_order_relaxed);
                return false;
            }
            auto* depth_framebuffer =
                pipeline_key.depth_function || pipeline_key.guest_stencil
                    ? &ensure_depth_framebuffer(gpu_target,
                          state.depth.attachment ? state.depth.attachment
                                                 : state.stencil_identity)
                    : nullptr;
            const auto depth_framebuffer_handle =
                depth_framebuffer ? depth_framebuffer->framebuffer : VK_NULL_HANDLE;

            const auto texture_cache_over_budget = [&] {
                return texture_cache_bytes_ > texture_cache_budget_bytes_ ||
                       texture_cache_.size() > maximum_texture_cache_entries;
            };
            constexpr std::array<std::uint32_t, 1> white_pixel { 0xffffffffU };
            std::array<bool, gles_abi::texture_unit_count> texture_changed { };
            std::array<bool, gles_abi::texture_unit_count>
                selected_render_target_snapshots { };
            std::array<CachedTexture*, gles_abi::texture_unit_count>
                selected_textures { };
            std::array<Target*, gles_abi::texture_unit_count>
                selected_surface_targets { };
            std::array<VkDeviceSize, gles_abi::texture_unit_count>
                selected_upload_offsets { };
            std::array<std::optional<GlesTextureMipChain>,
                gles_abi::texture_unit_count> selected_mips;
            std::array<VkDeviceSize, gles_abi::texture_unit_count>
                selected_byte_counts { };
            std::array<std::array<HostRectangle, 32>, gles_abi::texture_unit_count> regions {};
            std::array<std::uint64_t, gles_abi::texture_unit_count>
                texture_revisions { };
            for (std::size_t index = 0; index < selected_textures.size();
                ++index) {
                const auto& unit = state.texture_units[index];
                if (!unit.enabled)
                    continue;
                const auto* level = base_levels[index];
                const auto width = level ? level->width : 1U;
                const auto height = level ? level->height : 1U;
                if (unit.samples_render_target && !pipeline_key.input_attachment) {
                    selected_render_target_snapshots[index] = true;
                    continue;
                }
                if (level && level->host_surface &&
                    level->host_surface->key() != target &&
                    gpu_newer_host_surfaces[index]) {
                    const auto native =
                        targets_.find(level->host_surface->key());
                    if (native != targets_.end() && native->second.valid &&
                        native->second.image.width == width &&
                        native->second.image.height == height) {
                        selected_surface_targets[index] = &native->second;
                        texture_revisions[index] = level->host_generation;
                        continue;
                    }
                }
                if (level && gpu_newer_host_surfaces[index]) {
                    last_failure_reason_.store(PerfFallbackReason::TargetBusy,
                        std::memory_order_relaxed);
                    return false;
                }
                auto revision = level ? level->revision : 1U;
                if (level) {
                    selected_mips[index].emplace(
                        *textures[index], unit.rectangle);
                    const auto levels = selected_mips[index]->levels();
                    for (std::size_t mip = 1; mip < levels.size(); ++mip)
                        revision = std::max(revision, levels[mip]->revision);
                }
                const auto mip_count = static_cast<std::uint32_t>(
                    selected_mips[index] ? selected_mips[index]->levels().size()
                                         : 1U);
                TextureKey key;
                key.owner = level ? state.resource_owner : 0;
                key.rectangle = unit.rectangle;
                if (level && level->host_surface) {
                    // CoreSurface is the pixel resource. GLES texture names are
                    // transient views and older firmware routinely deletes and
                    // recreates those names while retaining the same surface.
                    key.surface = level->host_surface->key();
                    key.uses_surface = true;
                } else {
                    key.name = level ? unit.texture : 0;
                }
                auto& cached = texture_cache_[key];
                cached.last_used = ++texture_use_sequence_;
                if (cached.image.image == VK_NULL_HANDLE ||
                    cached.image.width != width ||
                    cached.image.height != height ||
                    cached.image.mip_levels != mip_count) {
                    auto replacement = create_image(width, height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT,
                        true, unit.rectangle, color_format,
                        VK_IMAGE_ASPECT_COLOR_BIT, mip_count);
                    const auto old_bytes = cached.image.allocation_size;
                    retire_texture(cached);
                    cached.last_use_serial = 0;
                    texture_cache_bytes_ -= std::min(texture_cache_bytes_, old_bytes);
                    texture_cache_bytes_ += replacement.allocation_size;
                    cached.image = std::move(replacement);
                    cached.revision = 0;
                }
                selected_textures[index] = &cached;
                if (cached.revision != revision && level &&
                    level->pixel_count() != static_cast<std::size_t>(width) * height) {
                    last_failure_reason_.store(PerfFallbackReason::TargetBusy, std::memory_order_relaxed);
                    return false;
                }
                texture_revisions[index] = revision;
                VkDeviceSize byte_count = 0;
                if (level) {
                    const auto levels = selected_mips[index]->levels();
                    for (std::size_t mip = 0; mip < levels.size(); ++mip) {
                        const auto& part = *levels[mip];
                        const auto baseline = cached.revision ? cached.mip_revisions[mip] : 0;
                        if (baseline && part.revision == baseline)
                            continue;
                        const auto area = texture_updates.region(state.resource_owner, baseline, part);
                        regions[index][mip] = area;
                        byte_count += VkDeviceSize { area.width } * area.height * sizeof(std::uint32_t);
                    }
                } else {
                    byte_count = sizeof(std::uint32_t);
                    regions[index][0] = { 0, 0, 1, 1 };
                }
                selected_byte_counts[index] = byte_count;
                texture_changed[index] = level ? byte_count != 0 : cached.revision != revision;
                if (texture_changed[index] &&
                    cached.last_upload_batch == batch_sequence_) {
                    submit_commands(false, PerfSubmitReason::TextureHazard);
                }
                for (std::size_t previous = 0; previous < index; ++previous) {
                    if (selected_textures[previous] == &cached) {
                        texture_changed[index] = false;
                        break;
                    }
                }
            }

            const auto samples_render_target =
                std::ranges::any_of(selected_render_target_snapshots,
                    [](bool selected) { return selected; });
            if (samples_render_target &&
                gpu_target.render_target_snapshot.image == VK_NULL_HANDLE) {
                gpu_target.render_target_snapshot =
                    create_image(frame.width, frame.height,
                        VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                            VK_IMAGE_USAGE_SAMPLED_BIT,
                        true, false);
                gpu_target.render_target_snapshot_layout =
                    VK_IMAGE_LAYOUT_UNDEFINED;
            }

            // Exclude this draw, then prefer completed images before LRU.
            if (texture_cache_over_budget()) {
                for (auto& slot : command_slots_)
                    if (slot.in_flight && slot.serial > completed_serial_)
                        (void)try_wait_for_slot(slot);
                const auto rank = [&](const CachedTexture& texture) {
                    return std::pair { texture.last_use_serial > completed_serial_, texture.last_used };
                };
                while (texture_cache_over_budget()) {
                    auto oldest = texture_cache_.end();
                    for (auto candidate = texture_cache_.begin();
                        candidate != texture_cache_.end(); ++candidate) {
                        const auto selected =
                            std::find(selected_textures.begin(),
                                selected_textures.end(), &candidate->second);
                        if (selected != selected_textures.end())
                            continue;
                        if (oldest == texture_cache_.end() ||
                            rank(candidate->second) < rank(oldest->second)) {
                            oldest = candidate;
                        }
                    }
                    // Textures needed by this draw are allowed to exceed the
                    // budget temporarily; there is no correct eviction
                    // candidate.
                    if (oldest == texture_cache_.end())
                        break;
                    texture_cache_bytes_ -= std::min(texture_cache_bytes_,
                        oldest->second.image.allocation_size);
                    retire_texture(oldest->second);
                    texture_cache_.erase(oldest);
                }
            }

            if (command_slot().draw_count == maximum_batch_draws) {
                submit_commands(false, PerfSubmitReason::BatchCapacity);
            }
            wait_for_slot(command_slot());
            if (command_slot().vertex.buffer != VK_NULL_HANDLE &&
                (vertex_bytes > command_slot().vertex.size ||
                    command_slot().vertex_bytes_used >
                        command_slot().vertex.size - vertex_bytes)) {
                submit_commands(false, PerfSubmitReason::BatchCapacity);
                wait_for_slot(command_slot());
            }
            const auto align_staging = [](VkDeviceSize value) {
                return (value + staging_alignment - 1U) &
                       ~(staging_alignment - 1U);
            };
            auto staging_end = command_slot().staging_bytes_used;
            if (!gpu_target.valid)
                staging_end = align_staging(staging_end) + frame_bytes;
            for (std::size_t index = 0; index < selected_textures.size();
                ++index) {
                if (texture_changed[index]) {
                    staging_end = align_staging(staging_end) +
                                  selected_byte_counts[index];
                }
            }
            if (command_slot().staging.buffer != VK_NULL_HANDLE &&
                staging_end > command_slot().staging.size) {
                if (command_recording_)
                    submit_commands(false, PerfSubmitReason::StagingCapacity);
                wait_for_slot(command_slot());
                staging_end = 0;
                if (!gpu_target.valid)
                    staging_end = frame_bytes;
                for (std::size_t index = 0; index < selected_textures.size();
                    ++index) {
                    if (texture_changed[index]) {
                        staging_end = align_staging(staging_end) +
                                      selected_byte_counts[index];
                    }
                }
            }
            if (staging_end != 0)
                ensure_buffer(command_slot().staging,
                    std::max(staging_end, minimum_staging_arena_bytes),
                    VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            // The staging-capacity check may submit the current batch and
            // rotate to another command slot. Allocate per-slot draw buffers
            // only after that final rotation decision.
            ensure_buffer(command_slot().vertex,
                std::max(vertex_bytes, minimum_vertex_arena_bytes),
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
            auto& commands = command_slot();
            const auto vertex_offset = commands.vertex_bytes_used;
            const auto uniform_offset =
                uniform_stride_ *
                static_cast<VkDeviceSize>(commands.draw_count);
            upload(commands.vertex, expanded.data(),
                static_cast<std::size_t>(draw_bytes), vertex_offset);
            if (masked_clear) {
                constexpr std::array triangle { GpuVertex { { -1, -1, 0, 1 } },
                    GpuVertex { { 3, -1, 0, 1 } },
                    GpuVertex { { -1, 3, 0, 1 } } };
                upload(commands.vertex, triangle.data(), sizeof(triangle),
                    vertex_offset + draw_bytes);
            }
            if (pipeline_key.simple_units) {
                // The specialized shader only consumes mode, projection,
                // base format, rectangle flags and target premultiplication.
                auto& buffer = commands.uniform;
                auto* base = static_cast<std::byte*>(buffer.mapped) + uniform_offset;
                for (unsigned j = 0; j < pipeline_key.simple_units; ++j) {
                    const auto& unit = state.texture_units[j];
                    auto* dst = base + sizeof(GpuTextureEnvironment) * j;
                    const std::array<std::int32_t, 4> modes {
                        static_cast<std::int32_t>(unit.environment.mode), 0, 0,
                        unit.enabled ? (unit.projected ? 2 : 1) : 0 };
                    std::memcpy(dst, modes.data(), sizeof(modes));
                    if (!unit.enabled)
                        continue;
                    const auto format = static_cast<std::int32_t>(unit.base_format);
                    std::memcpy(dst + offsetof(GpuTextureEnvironment, alpha_sources_base_format) +
                        3 * sizeof(format), &format, sizeof(format));
                    const std::array flags { unit.rectangle ? 1.F : 0.F, 0.F };
                    std::memcpy(dst + offsetof(GpuTextureEnvironment, scales_rectangle) +
                        2 * sizeof(float), flags.data(), sizeof(flags));
                }
                const std::array<std::int32_t, 4> flags {
                    state.render_target_premultiplied && !state.blend_enabled ? 1 : 0, 0, 0, 0 };
                constexpr auto end = offsetof(GpuFixedFunctionState, target_flags) + sizeof(flags);
                std::memcpy(base + offsetof(GpuFixedFunctionState, target_flags), flags.data(), sizeof(flags));
                if (!buffer.coherent)
                    buffer.dirty_end = uniform_offset + end;
                performance_counters().record_upload(sizeof(flags) + 28U * pipeline_key.simple_units,
                    PerfSurfaceKind::Unknown);
            } else {
                const auto uniforms = fixed_function_state(state);
                upload(commands.uniform, &uniforms, sizeof(uniforms), uniform_offset);
            }
            VkDeviceSize target_upload_offset { };
            if (!gpu_target.valid) {
                target_upload_offset =
                    align_staging(commands.staging_bytes_used);
                upload(commands.staging, frame.pixels.data(),
                    static_cast<std::size_t>(frame_bytes), target_upload_offset,
                    gpu_target.kind);
                commands.staging_bytes_used =
                    target_upload_offset + frame_bytes;
            }
            for (std::size_t index = 0; index < selected_textures.size();
                ++index) {
                if (!texture_changed[index])
                    continue;
                const auto byte_count = selected_byte_counts[index];
                const auto offset = align_staging(commands.staging_bytes_used);
                if (!selected_mips[index]) {
                    upload(commands.staging, white_pixel.data(),
                        static_cast<std::size_t>(byte_count), offset);
                } else {
                    auto mip_offset = offset;
                    const auto levels = selected_mips[index]->levels();
                    for (std::size_t m = 0; m < levels.size(); ++m) {
                        const auto area = regions[index][m];
                        if (!area.width)
                            continue;
                        const auto* mip = levels[m];
                        std::vector<std::uint32_t> scratch;
                        const auto pixels = mip->upload_pixels(scratch);
                        if (pixels.size() != std::size_t { mip->width } * mip->height)
                            return false;
                        upload_rectangle(commands.staging, mip_offset, pixels.data(), mip->width, area);
                        mip_offset += VkDeviceSize { area.width } * area.height * sizeof(std::uint32_t);
                    }
                }
                commands.staging_bytes_used = offset + byte_count;
                selected_upload_offsets[index] = offset;
            }

            auto bindings = commands.written[0];
            for (std::size_t index = 0; index < state.texture_units.size(); ++index) {
                if (!state.texture_units[index].enabled)
                    continue;
                const auto& image = selected_render_target_snapshots[index]
                                        ? gpu_target.render_target_snapshot
                                    : selected_surface_targets[index]
                                        ? selected_surface_targets[index]->image
                                        : selected_textures[index]->image;
                auto sampler = image.sampler;
                const auto& unit = state.texture_units[index];
                if (unit.enabled && state.resources) {
                    if (const auto* texture =
                            state.resources->texture(unit.texture)) {
                        auto sampling = GlesSamplerState::from_parameters(
                            *texture, unit.rectangle);
                        sampling.lod_bias = unit.environment.lod_bias;
                        sampler = texture_sampler(sampling);
                    }
                }
                bindings[index] = { sampler, image.view, image.incarnation };
            }
            if (pipeline_key.input_attachment)
                bindings.back() = { VK_NULL_HANDLE, gpu_target.image.view, gpu_target.image.incarnation };
            const auto descriptor = descriptor_for(commands, bindings);
            const auto dynamic_offset = static_cast<std::uint32_t>(uniform_offset);

            begin_commands();
            snapshot_guest_target(gpu_target);
            const auto framebuffer = depth_framebuffer
                ? depth_framebuffer_handle : gpu_target.framebuffer;
            if (render_pass_open_ &&
                (render_pass_target_ != target || render_pass_framebuffer_ != framebuffer))
                end_render_pass();
            if (!gpu_target.valid ||
                gpu_target.layout != VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL ||
                samples_render_target ||
                std::any_of(texture_changed.begin(), texture_changed.end(),
                    [](bool changed) { return changed; }) ||
                std::any_of(selected_surface_targets.begin(),
                    selected_surface_targets.end(), [](const Target* source) {
                        return source != nullptr &&
                               source->layout !=
                                   VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                    })) {
                end_render_pass();
            }
            if (!gpu_target.valid) {
                // Invalidation retains the allocation while earlier GPU work
                // is in flight. Order all its reads/writes before CPU upload,
                // including shader sampling and transfer destinations.
                transition_image(commands.command, gpu_target.image.image,
                    gpu_target.layout, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT);
                VkBufferImageCopy target_copy { };
                target_copy.bufferOffset = target_upload_offset;
                target_copy.imageSubresource.aspectMask =
                    VK_IMAGE_ASPECT_COLOR_BIT;
                target_copy.imageSubresource.layerCount = 1;
                target_copy.imageExtent = { frame.width, frame.height, 1 };
                vkCmdCopyBufferToImage(commands.command,
                    commands.staging.buffer, gpu_target.image.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &target_copy);
                transition_image(commands.command, gpu_target.image.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                gpu_target.valid = true;
                gpu_target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            } else {
                prepare_color_attachment(commands.command, gpu_target);
            }
            for (auto* source : selected_surface_targets) {
                if (source)
                    source->last_use_serial = batch_sequence_;
                if (source == nullptr ||
                    source->layout ==
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                    continue;
                }
                VkPipelineStageFlags source_stage =
                    VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                VkAccessFlags source_access { };
                snapshot_guest_target(*source);
                if (source->layout ==
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                    source_stage =
                        VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
                    source_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                } else if (source->layout ==
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
                    source_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                    source_access = VK_ACCESS_TRANSFER_WRITE_BIT;
                } else if (source->layout ==
                           VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
                    source_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
                    source_access = VK_ACCESS_TRANSFER_READ_BIT;
                }
                transition_image(commands.command, source->image.image,
                    source->layout, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    source_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    source_access, VK_ACCESS_SHADER_READ_BIT);
                source->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            }
            for (std::size_t index = 0; index < selected_textures.size();
                ++index) {
                if (!texture_changed[index])
                    continue;
                auto& texture = *selected_textures[index];
                auto& image = texture.image;
                transition_image(commands.command, image.image,
                    texture.revision != 0
                        ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                        : VK_IMAGE_LAYOUT_UNDEFINED,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    texture.revision != 0
                        ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                        : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    texture.revision != 0 ? VK_ACCESS_SHADER_READ_BIT : 0,
                    VK_ACCESS_TRANSFER_WRITE_BIT, image.mip_levels);
                std::array<VkBufferImageCopy, 32> copies { };
                auto offset = selected_upload_offsets[index];
                std::uint32_t copy_count = 0;
                for (std::uint32_t mip = 0; mip < image.mip_levels; ++mip) {
                    const auto area = regions[index][mip];
                    if (!area.width)
                        continue;
                    auto& copy = copies[copy_count++];
                    copy.bufferOffset = offset;
                    copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                    copy.imageSubresource.mipLevel = mip;
                    copy.imageSubresource.layerCount = 1;
                    copy.imageOffset = { area.x, area.y, 0 };
                    copy.imageExtent = { area.width, area.height, 1 };
                    if (selected_mips[index])
                        texture.mip_revisions[mip] = selected_mips[index]->levels()[mip]->revision;
                    offset += static_cast<VkDeviceSize>(copy.imageExtent.width) *
                              copy.imageExtent.height * sizeof(std::uint32_t);
                }
                vkCmdCopyBufferToImage(commands.command,
                    commands.staging.buffer, image.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, copy_count,
                    copies.data());
                transition_image(commands.command, image.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT,
                    image.mip_levels);
                texture.revision = texture_revisions[index];
                texture.last_upload_batch = batch_sequence_;
            }
            if (samples_render_target) {
                transition_image(commands.command, gpu_target.image.image,
                    gpu_target.layout, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
                const auto snapshot_source_stage =
                    gpu_target.render_target_snapshot_layout ==
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                        ? VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT
                        : VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
                const auto snapshot_source_access =
                    gpu_target.render_target_snapshot_layout ==
                            VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL
                        ? VkAccessFlags { VK_ACCESS_SHADER_READ_BIT }
                        : VkAccessFlags { };
                transition_image(commands.command,
                    gpu_target.render_target_snapshot.image,
                    gpu_target.render_target_snapshot_layout,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, snapshot_source_stage,
                    VK_PIPELINE_STAGE_TRANSFER_BIT, snapshot_source_access,
                    VK_ACCESS_TRANSFER_WRITE_BIT);
                VkImageCopy copy { };
                copy.srcSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                copy.srcSubresource.layerCount = 1U;
                copy.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
                copy.dstSubresource.layerCount = 1U;
                const auto fetch_only = std::ranges::all_of(
                    state.texture_units, [](const auto& unit) {
                        return !unit.samples_render_target ||
                               unit.framebuffer_fetch;
                    });
                const auto region = fetch_only
                                        ? framebuffer_fetch_region(expanded,
                                              viewport, scissor,
                                              { frame.width, frame.height })
                                        : VkRect2D { { 0, 0 },
                                              { frame.width, frame.height } };
                copy.srcOffset = { region.offset.x, region.offset.y, 0 };
                copy.dstOffset = copy.srcOffset;
                copy.extent = { region.extent.width, region.extent.height, 1U };
                vkCmdCopyImage(commands.command, gpu_target.image.image,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    gpu_target.render_target_snapshot.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1U, &copy);
                transition_image(commands.command,
                    gpu_target.render_target_snapshot.image,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                    VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
                transition_image(commands.command, gpu_target.image.image,
                    VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_TRANSFER_BIT,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT,
                    VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
                gpu_target.render_target_snapshot_layout =
                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
                gpu_target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            }

            auto render_begin = make_vulkan_structure<VkRenderPassBeginInfo>(
                VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
            VkRect2D written {};
            if (isolate_feedback_ && !depth_framebuffer) {
                written = framebuffer_fetch_region(expanded, viewport, scissor,
                    { frame.width, frame.height });
                if (pipeline_key.input_attachment && overlaps_color_write(written))
                    end_render_pass();
            }
            render_begin.renderPass = render_pass_;
            render_begin.framebuffer = framebuffer;
            render_begin.renderArea.extent = { frame.width, frame.height };
            if (depth_framebuffer) {
                auto& depth = *depth_framebuffer->depth;
                if (!depth.initialized) {
                    transition_image(commands.command, depth.image.image,
                        VK_IMAGE_LAYOUT_UNDEFINED,
                        VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                        0,
                        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        1, stencil_aspect(depth_format_));
                }
                render_begin.renderPass = depth_render_pass_;
            }
            if (!render_pass_open_) {
                vkCmdBeginRenderPass(commands.command, &render_begin,
                    VK_SUBPASS_CONTENTS_INLINE);
                render_pass_open_ = true;
                render_pass_framebuffer_ = render_begin.framebuffer;
                render_pass_target_ = target;
            }
            if (depth_framebuffer) {
                auto& depth = *depth_framebuffer->depth;
                clear_depth(commands.command, depth, state.depth,
                    state.render_target_inverted_vertical);
                if (pipeline_key.guest_stencil &&
                    (depth.stencil_identity.lock() != state.stencil_identity ||
                        depth.stencil_generation != state.stencil_generation)) {
                    VkClearAttachment clear { };
                    clear.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
                    clear.clearValue.depthStencil.stencil = state.stencil_clear;
                    VkClearRect region {
                        { { 0, 0 }, { frame.width, frame.height } }, 0, 1
                    };
                    if (state.stencil_clear_scissor) {
                        const auto& box = *state.stencil_clear_scissor;
                        const auto left =
                            std::clamp<std::int64_t>(box[0], 0, frame.width);
                        const auto bottom =
                            std::clamp<std::int64_t>(box[1], 0, frame.height);
                        const auto right = std::clamp<std::int64_t>(
                            std::int64_t { box[0] } + box[2], left,
                            frame.width);
                        const auto top = std::clamp<std::int64_t>(
                            std::int64_t { box[1] } + box[3], bottom,
                            frame.height);
                        region.rect = {
                            { static_cast<std::int32_t>(left),
                                static_cast<std::int32_t>(
                                    state.render_target_inverted_vertical
                                        ? bottom
                                        : frame.height - top) },
                            { static_cast<std::uint32_t>(right - left),
                                static_cast<std::uint32_t>(top - bottom) }
                        };
                    }
                    if (region.rect.extent.width && region.rect.extent.height) {
                        if (!masked_clear) {
                            vkCmdClearAttachments(
                                commands.command, 1, &clear, 1, &region);
                        } else {
                            const VkViewport full { 0, 0,
                                static_cast<float>(frame.width),
                                static_cast<float>(frame.height), 0, 1 };
                            const auto command = commands.command;
                            vkCmdBindPipeline(command,
                                VK_PIPELINE_BIND_POINT_GRAPHICS,
                                clear_pipeline);
                            vkCmdBindVertexBuffers(command, 0, 1,
                                &commands.vertex.buffer, &vertex_offset);
                            vkCmdBindDescriptorSets(command,
                                VK_PIPELINE_BIND_POINT_GRAPHICS,
                                pipeline_layout_, 0, 1, &descriptor, 1,
                                &dynamic_offset);
                            constexpr std::array<float, 4> bounds { -1.0F };
                            vkCmdPushConstants(command, pipeline_layout_,
                                VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(bounds),
                                bounds.data());
                            vkCmdSetViewport(command, 0, 1, &full);
                            vkCmdSetScissor(command, 0, 1, &region.rect);
                            vkCmdSetDepthBias(command, 0, 0, 0);
                            vkCmdSetBlendConstants(
                                command, state.blend_color.data());
                            vkCmdSetStencilReference(command,
                                VK_STENCIL_FACE_FRONT_AND_BACK,
                                state.stencil_clear);
                            vkCmdSetStencilWriteMask(command,
                                VK_STENCIL_FACE_FRONT_AND_BACK,
                                state.stencil_clear_mask);
                            vkCmdSetStencilCompareMask(
                                command, VK_STENCIL_FACE_FRONT_AND_BACK, 0xffU);
                            vkCmdDraw(command, 3, 1,
                                static_cast<std::uint32_t>(expanded.size()), 0);
                            bound_ = {};
                        }
                    }
                    depth.stencil_generation = state.stencil_generation;
                    depth.stencil_identity = state.stencil_identity;
                }
                depth.last_batch = batch_sequence_;
            }
            const bool first = !bound_.pipeline;
            if (bound_.pipeline != selected_pipeline) {
                vkCmdBindPipeline(commands.command, VK_PIPELINE_BIND_POINT_GRAPHICS, selected_pipeline);
                bound_.pipeline = selected_pipeline;
            }
            if (bound_.vertex != commands.vertex.buffer) {
                constexpr VkDeviceSize zero = 0;
                vkCmdBindVertexBuffers(commands.command, 0, 1, &commands.vertex.buffer, &zero);
                bound_.vertex = commands.vertex.buffer;
            }
            vkCmdBindDescriptorSets(commands.command,
                VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout_, 0, 1,
                &descriptor, 1, &dynamic_offset);
            if (first || std::memcmp(&bound_.viewport, &viewport, sizeof(viewport))) {
                vkCmdSetViewport(commands.command, 0, 1, &viewport);
                bound_.viewport = viewport;
            }
            if (first || std::memcmp(&bound_.scissor, &scissor, sizeof(scissor))) {
                vkCmdSetScissor(commands.command, 0, 1, &scissor);
                bound_.scissor = scissor;
            }
            const std::array bias { state.polygon_units, state.polygon_factor };
            if (first || bound_.bias != bias) {
                vkCmdSetDepthBias(commands.command, bias[0], 0, bias[1]);
                bound_.bias = bias;
            }
            if (first || bound_.blend != state.blend_color) {
                vkCmdSetBlendConstants(commands.command, state.blend_color.data());
                bound_.blend = state.blend_color;
            }
            if (pipeline_key.guest_stencil) {
                const auto set_face = [&](VkStencilFaceFlags face, bool front) {
                    vkCmdSetStencilCompareMask(commands.command, face,
                        front ? state.stencil_value_mask_front
                              : state.stencil_value_mask_back);
                    vkCmdSetStencilWriteMask(commands.command, face,
                        front ? state.stencil_writemask_front
                              : state.stencil_writemask_back);
                    vkCmdSetStencilReference(commands.command, face,
                        static_cast<std::uint32_t>(
                            front ? state.stencil_ref_front
                                  : state.stencil_ref_back));
                };
                set_face(VK_STENCIL_FACE_FRONT_BIT, true);
                set_face(
                    VK_STENCIL_FACE_BACK_BIT, primitive->ignores_culling());
            }
            if (pipeline_key.input_attachment) {
                // A self-dependency permits this barrier, but does not provide
                // ordering by itself. Publish earlier writes at the same pixel.
                const VkMemoryBarrier barrier { VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    nullptr, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_ACCESS_INPUT_ATTACHMENT_READ_BIT };
                vkCmdPipelineBarrier(commands.command,
                    VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_DEPENDENCY_BY_REGION_BIT,
                    1, &barrier, 0, nullptr, 0, nullptr);
            }
            vkCmdDraw(commands.command,
                static_cast<std::uint32_t>(expanded.size()), 1,
                static_cast<std::uint32_t>(vertex_offset / sizeof(GpuVertex)), 0);
            if (isolate_feedback_ && !depth_framebuffer)
                track_color_write(written);
            record_damage(gpu_target, raster_damage(state, frame.width, frame.height));
            gpu_target.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            for (auto* texture : selected_textures) {
                if (texture != nullptr)
                    texture->last_use_serial = batch_sequence_;
            }
            ++commands.draw_count;
            commands.vertex_bytes_used += vertex_bytes;
            return true;
        } catch (...) {
            last_failure_reason_.store(
                PerfFallbackReason::BackendFailure, std::memory_order_relaxed);
            discard_commands();
            return false;
        }
    }

} // namespace

#if defined(__ANDROID__)
GlesProgramImageState* vulkan_program_image_state(GlesProgramTarget& target) noexcept
{
    // AndroidImage is final. An exact type check keeps legacy AHB targets
    // on their original path without a multiple-inheritance RTTI traversal.
    return typeid(target) == typeid(AndroidImage) ? static_cast<AndroidImage*>(&target) : nullptr;
}
#endif

std::unique_ptr<GlesRenderer> create_vulkan_gles_renderer(
    const std::filesystem::path& pipeline_cache,
    const VulkanPresenterConfiguration* presenter,
    GlesDeviceSelection selection, std::string* failure) noexcept
{
    try {
        auto renderer = std::make_unique<VulkanGlesRenderer>(
            pipeline_cache, presenter, selection);
        std::clog << "[gles-renderer] selected " << renderer->name() << "\n";
        return renderer;
    } catch (const std::exception& error) {
        if (failure != nullptr)
            *failure = error.what();
        std::clog << "[gles-renderer] Vulkan unavailable: " << error.what()
                  << "\n";
        return { };
    } catch (...) {
        if (failure != nullptr)
            *failure = "unknown error";
        std::clog << "[gles-renderer] Vulkan unavailable: unknown error\n";
        return { };
    }
}

} // namespace ilemu
