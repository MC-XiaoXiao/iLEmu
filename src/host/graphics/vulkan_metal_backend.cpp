// SPDX-License-Identifier: MPL-2.0

#include "graphics/host_metal.hpp"
#include "vulkan_device_context.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>
#include <set>
#include <stdexcept>

namespace ilemu {
namespace {
    using U = uint32_t;
    using H = MetalHandle;
    constexpr auto general = VK_IMAGE_LAYOUT_GENERAL;
    constexpr auto color = VK_IMAGE_ASPECT_COLOR_BIT;
    constexpr auto all = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    constexpr auto rw = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    void require(bool good, const char* reason)
    {
        if (!good)
            throw std::runtime_error(reason);
    }
    void vkcheck(VkResult r)
    {
        if (r != VK_SUCCESS)
            throw std::runtime_error("Metal Vulkan error " + std::to_string(r));
    }
    template <class T> T info(VkStructureType s)
    {
        T t { };
        t.sType = s;
        return t;
    }
    struct Format {
        VkFormat vk;
        U bytes;
        VkImageAspectFlags aspect { color };
    };
    Format format(MetalFormat f)
    {
        static constexpr Format formats[] = { { VK_FORMAT_B8G8R8A8_UNORM, 4 },
            { VK_FORMAT_B8G8R8A8_SRGB, 4 }, { VK_FORMAT_R8G8B8A8_UNORM, 4 },
            { VK_FORMAT_R8G8B8A8_SRGB, 4 }, { VK_FORMAT_R8_UNORM, 1 },
            { VK_FORMAT_R8G8_UNORM, 2 }, { VK_FORMAT_R16G16B16A16_SFLOAT, 8 },
            { VK_FORMAT_R32G32B32A32_SFLOAT, 16 },
            { VK_FORMAT_D32_SFLOAT, 4, VK_IMAGE_ASPECT_DEPTH_BIT },
            { VK_FORMAT_S8_UINT, 1, VK_IMAGE_ASPECT_STENCIL_BIT },
            { VK_FORMAT_D32_SFLOAT_S8_UINT, 8,
                VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT },
            { VK_FORMAT_R8_UNORM, 1 },
            // Metal names the least significant component first.
            { VK_FORMAT_R5G6B5_UNORM_PACK16, 2 },
            { VK_FORMAT_R5G5B5A1_UNORM_PACK16, 2 },
            { VK_FORMAT_R4G4B4A4_UNORM_PACK16, 2 },
            { VK_FORMAT_A1R5G5B5_UNORM_PACK16, 2 } };
        require(size_t(f) < std::size(formats), "invalid format");
        return formats[size_t(f)];
    }
    VkBlendFactor blend_factor(MetalBlendFactor factor)
    {
        static constexpr std::array factors { VK_BLEND_FACTOR_ZERO,
            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_SRC_COLOR,
            VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR, VK_BLEND_FACTOR_SRC_ALPHA,
            VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_FACTOR_DST_COLOR,
            VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR, VK_BLEND_FACTOR_DST_ALPHA,
            VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA,
            VK_BLEND_FACTOR_SRC_ALPHA_SATURATE, VK_BLEND_FACTOR_CONSTANT_COLOR,
            VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR,
            VK_BLEND_FACTOR_CONSTANT_ALPHA,
            VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA };
        return factors.at(size_t(factor));
    }
    struct Buffer {
        VmaAllocator allocator { };
        VmaAllocation memory { };
        VkBuffer buffer { };
        std::span<uint8_t> data;
        ~Buffer()
        {
            if (buffer)
                vmaDestroyBuffer(allocator, buffer, memory);
        }
        void range(uint64_t off, uint64_t n) const
        {
            require(
                off <= data.size() && n <= data.size() - off, "buffer range");
        }
        void sync(bool upload) const
        {
            vkcheck(
                upload ? vmaFlushAllocation(allocator, memory, 0, VK_WHOLE_SIZE)
                       : vmaInvalidateAllocation(
                             allocator, memory, 0, VK_WHOLE_SIZE));
        }
    };
    struct Texture {
        VkDevice device { };
        VmaAllocator allocator { };
        VmaAllocation memory { };
        VkImage image { };
        VkImageView view { }, attachment { };
        MetalTexture desc { };
        Format fmt { };
        std::shared_ptr<HostSurface> surface;
        bool initialized { };
        ~Texture()
        {
            if (!surface) {
                if (attachment && attachment != view)
                    vkDestroyImageView(device, attachment, nullptr);
                if (view)
                    vkDestroyImageView(device, view, nullptr);
                if (image)
                    vmaDestroyImage(allocator, image, memory);
            }
        }
        VkExtent3D extent(U level) const
        {
            require(level < desc.levels, "mip level");
            return { std::max(1u, desc.width >> level),
                std::max(1u, desc.height >> level), 1 };
        }
        void check(MetalRegion r) const
        {
            auto e = extent(r.level);
            require(r.width && r.height && r.x <= e.width && r.y <= e.height &&
                        r.width <= e.width - r.x && r.height <= e.height - r.y,
                "texture region");
        }
    };
    struct Sampler {
        VkDevice device { };
        VkSampler handle { };
        ~Sampler()
        {
            if (handle)
                vkDestroySampler(device, handle, nullptr);
        }
    };
    void make_sampler(VkDevice device, Sampler& sampler, const MetalSampler& s)
    {
        auto mode = [](MetalAddress a) {
            return a == MetalAddress::Clamp
                       ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE
                   : a == MetalAddress::Zero
                       ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER
                   : a == MetalAddress::Repeat
                       ? VK_SAMPLER_ADDRESS_MODE_REPEAT
                       : VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT;
        };
        auto i =
            info<VkSamplerCreateInfo>(VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO);
        i.minFilter = s.linear_min ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        i.magFilter = s.linear_mag ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        i.mipmapMode = s.linear_mip ? VK_SAMPLER_MIPMAP_MODE_LINEAR
                                    : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        i.addressModeU = mode(s.s);
        i.addressModeV = mode(s.t);
        i.maxLod = s.max_lod;
        if (s.pixel_coordinates) {
            auto clamp = [](auto a) {
                return a == MetalAddress::Clamp || a == MetalAddress::Zero;
            };
            require(i.minFilter == i.magFilter && !s.linear_mip && clamp(s.s) &&
                        clamp(s.t),
                "invalid pixel sampler");
            i.unnormalizedCoordinates = VK_TRUE;
            i.maxLod = 0;
        }
        sampler.device = device;
        vkcheck(vkCreateSampler(device, &i, nullptr, &sampler.handle));
    }
    VkDescriptorType descriptor(MetalResource r)
    {
        switch (r) {
        case MetalResource::Buffer:
            return VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        case MetalResource::Texture:
            return VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        case MetalResource::Sampler:
            return VK_DESCRIPTOR_TYPE_SAMPLER;
        case MetalResource::InputAttachment:
            return VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;
        default:
            return VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
        }
    }
    VkShaderStageFlagBits stage(MetalStage s)
    {
        return s == MetalStage::Vertex     ? VK_SHADER_STAGE_VERTEX_BIT
               : s == MetalStage::Fragment ? VK_SHADER_STAGE_FRAGMENT_BIT
                                           : VK_SHADER_STAGE_COMPUTE_BIT;
    }
    struct Pipeline {
        VkDevice device { };
        VkDescriptorSetLayout set { };
        VkPipelineLayout layout { };
        std::vector<MetalBinding> bindings;
        std::map<U, Sampler> constant_samplers;
        bool framebuffer_fetch { };
        std::map<std::vector<H>, VkPipeline> variants;
        MetalRenderPipeline render;
        MetalComputePipeline compute;
        ~Pipeline()
        {
            for (auto& [_, p] : variants)
                if (p)
                    vkDestroyPipeline(device, p, nullptr);
            if (layout)
                vkDestroyPipelineLayout(device, layout, nullptr);
            if (set)
                vkDestroyDescriptorSetLayout(device, set, nullptr);
        }
        void init(const VulkanDeviceContext& context,
            const VkPhysicalDeviceLimits& limits,
            std::initializer_list<const MetalFunction*> shaders)
        {
            std::vector<VkDescriptorSetLayoutBinding> entries;
            std::array<U, 5> total { };
            for (auto f : shaders) {
                std::array<U, 5> counts { };
                require(f->bindings.size() <= limits.maxPerStageResources,
                    "stage resource limit");
                for (auto b : f->bindings) {
                    require(b.stage == f->stage, "binding stage");
                    if (b.writable && b.stage != MetalStage::Compute)
                        require(b.stage == MetalStage::Vertex
                                    ? context.features
                                          .vertexPipelineStoresAndAtomics
                                    : context.features.fragmentStoresAndAtomics,
                            "graphics storage writes not supported");
                    counts.at(size_t(b.resource))++;
                    total.at(size_t(b.resource))++;
                    framebuffer_fetch |=
                        b.resource == MetalResource::InputAttachment;
                    entries.push_back({ b.binding, descriptor(b.resource), 1,
                        stage(b.stage), nullptr });
                    if (b.constant_sampler) {
                        auto& sampler = constant_samplers[b.binding];
                        make_sampler(device, sampler, *b.constant_sampler);
                        entries.back().pImmutableSamplers = &sampler.handle;
                    }
                    bindings.push_back(b);
                }
                require(
                    counts[0] <= limits.maxPerStageDescriptorStorageBuffers &&
                        counts[1] <=
                            limits.maxPerStageDescriptorSampledImages &&
                        counts[2] <= limits.maxPerStageDescriptorSamplers &&
                        counts[3] <=
                            limits.maxPerStageDescriptorStorageImages &&
                        counts[4] <=
                            limits.maxPerStageDescriptorInputAttachments,
                    "stage descriptor limit");
            }
            require(total[0] <= limits.maxDescriptorSetStorageBuffers &&
                        total[1] <= limits.maxDescriptorSetSampledImages &&
                        total[2] <= limits.maxDescriptorSetSamplers &&
                        total[3] <= limits.maxDescriptorSetStorageImages &&
                        total[4] <= limits.maxDescriptorSetInputAttachments,
                "descriptor set limit");
            auto d = info<VkDescriptorSetLayoutCreateInfo>(
                VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO);
            d.bindingCount = U(entries.size());
            d.pBindings = entries.data();
            vkcheck(vkCreateDescriptorSetLayout(device, &d, nullptr, &set));
            auto p = info<VkPipelineLayoutCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO);
            p.setLayoutCount = 1;
            p.pSetLayouts = &set;
            vkcheck(vkCreatePipelineLayout(device, &p, nullptr, &layout));
        }
    };
    struct Shader {
        VkDevice device;
        VkPipelineShaderStageCreateInfo shader =
            info<VkPipelineShaderStageCreateInfo>(
                VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO);
        Shader(VkDevice d, const MetalFunction& f, MetalSize threads = { })
            : device(d)
        {
            auto words = f.spirv;
            require(
                words.size() > 5 && words[0] == 0x07230203, "invalid shader");
            // Metal specifies the local size at dispatch, Vulkan 1.0 at
            // pipeline creation.
            if (f.stage == MetalStage::Compute) {
                bool found = false;
                for (size_t i = 5; i < words.size();) {
                    U count = words[i] >> 16;
                    require(
                        count && count <= words.size() - i, "invalid SPIR-V");
                    if ((words[i] & 65535) == 16 && count == 6 &&
                        words[i + 2] == 17) {
                        words[i + 3] = threads.x;
                        words[i + 4] = threads.y;
                        words[i + 5] = threads.z;
                        found = true;
                        break;
                    }
                    i += count;
                }
                require(found, "missing LocalSize");
            }
            auto ci = info<VkShaderModuleCreateInfo>(
                VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO);
            ci.codeSize = words.size() * 4;
            ci.pCode = words.data();
            shader.stage = stage(f.stage);
            shader.pName = "main";
            vkcheck(vkCreateShaderModule(device, &ci, nullptr, &shader.module));
        }
        ~Shader() { vkDestroyShaderModule(device, shader.module, nullptr); }
    };
    struct Batch {
        VkDevice device;
        VkCommandPool pool { };
        VkCommandBuffer cmd { };
        VkFence fence { };
        std::vector<VkImageView> surface_views;
        std::vector<VkFramebuffer> frames;
        std::vector<VkRenderPass> passes;
        std::vector<VkDescriptorPool> descriptors;
        std::vector<std::unique_ptr<Buffer>> temporary;
        std::set<Texture*> used;
        VulkanSurfaceBatch images;
        std::vector<std::shared_ptr<HostSurface>> presents;
        explicit Batch(VkDevice d)
            : device(d)
        {
        }
        ~Batch()
        {
            if (pool)
                vkDestroyCommandPool(device, pool, nullptr);
            if (fence)
                vkDestroyFence(device, fence, nullptr);
            for (auto frame : frames)
                vkDestroyFramebuffer(device, frame, nullptr);
            for (auto view : surface_views)
                vkDestroyImageView(device, view, nullptr);
            for (auto pass : passes)
                vkDestroyRenderPass(device, pass, nullptr);
            for (auto p : descriptors)
                vkDestroyDescriptorPool(device, p, nullptr);
        }
        void begin(U family)
        {
            auto p = info<VkCommandPoolCreateInfo>(
                VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO);
            p.queueFamilyIndex = family;
            p.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
            vkcheck(vkCreateCommandPool(device, &p, nullptr, &pool));
            auto a = info<VkCommandBufferAllocateInfo>(
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO);
            a.commandPool = pool;
            a.commandBufferCount = 1;
            vkcheck(vkAllocateCommandBuffers(device, &a, &cmd));
            auto b = info<VkCommandBufferBeginInfo>(
                VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO);
            b.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
            vkcheck(vkBeginCommandBuffer(cmd, &b));
        }
        void barrier()
        {
            auto b = info<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            b.srcAccessMask = rw;
            b.dstAccessMask = rw;
            vkCmdPipelineBarrier(
                cmd, all, all, 0, 1, &b, 0, nullptr, 0, nullptr);
        }
        void transition(VkImage image, VkImageAspectFlags aspect, U levels,
            VkImageLayout from, VkImageLayout to)
        {
            auto b = info<VkImageMemoryBarrier>(
                VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER);
            b.srcAccessMask = from == VK_IMAGE_LAYOUT_UNDEFINED ? 0 : rw;
            b.dstAccessMask = rw;
            b.srcQueueFamilyIndex = b.dstQueueFamilyIndex =
                VK_QUEUE_FAMILY_IGNORED;
            b.oldLayout = from;
            b.newLayout = to;
            b.image = image;
            b.subresourceRange = { aspect, 0, levels, 0, 1 };
            vkCmdPipelineBarrier(
                cmd, all, all, 0, 0, nullptr, 0, nullptr, 1, &b);
        }
        void finish(VulkanDeviceContext& context)
        {
            for (auto& [_, item] : images)
                transition(item.image, color, 1, general,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
            auto host = info<VkMemoryBarrier>(VK_STRUCTURE_TYPE_MEMORY_BARRIER);
            host.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
            host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
            vkCmdPipelineBarrier(cmd, all, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                &host, 0, nullptr, 0, nullptr);
            vkcheck(vkEndCommandBuffer(cmd));
            auto f =
                info<VkFenceCreateInfo>(VK_STRUCTURE_TYPE_FENCE_CREATE_INFO);
            vkcheck(vkCreateFence(device, &f, nullptr, &fence));
            auto s = info<VkSubmitInfo>(VK_STRUCTURE_TYPE_SUBMIT_INFO);
            s.commandBufferCount = 1;
            s.pCommandBuffers = &cmd;
            {
                std::lock_guard lock(context.queue_mutex);
                vkcheck(vkQueueSubmit(context.queue, 1, &s, fence));
            }
            vkcheck(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_MAX));
            for (auto t : used)
                t->initialized = true;
        }
    };
    class VulkanMetalBackend final : public HostMetalDevice {
        std::shared_ptr<VulkanDeviceContext> context;
        std::shared_ptr<HostGraphicsDevice> owner;
        VkDevice device;
        VkPhysicalDeviceLimits limits;
        std::mutex mutex;
        H next { 1 };
        std::map<H, Buffer> buffers;
        std::map<H, Texture> textures;
        std::map<H, Sampler> samplers;
        std::map<H, MetalDepthStencilState> states;
        std::map<H, Pipeline> pipelines;
        void allocate(
            Buffer& buffer, uint64_t size, std::span<const uint8_t> initial)
        {
            require(size && size <= SIZE_MAX - 3 && initial.size() <= size,
                "buffer size");
            auto b =
                info<VkBufferCreateInfo>(VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO);
            // Packed half constants can end halfway through a shader word.
            // Keep transfers and CPU mappings bounded by the logical length.
            b.size = (size + 3) & ~uint64_t { 3 };
            b.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
                      VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                      VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                      VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                      VK_BUFFER_USAGE_INDEX_BUFFER_BIT;
            VmaAllocationCreateInfo a { };
            a.usage = VMA_MEMORY_USAGE_AUTO;
            a.flags = VMA_ALLOCATION_CREATE_MAPPED_BIT |
                      VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT;
            buffer.allocator = context->allocator;
            VmaAllocationInfo mapped { };
            vkcheck(vmaCreateBuffer(buffer.allocator, &b, &a, &buffer.buffer,
                &buffer.memory, &mapped));
            buffer.data = { static_cast<uint8_t*>(mapped.pMappedData),
                size_t(size) };
            std::memset(mapped.pMappedData, 0, size_t(b.size));
            std::ranges::copy(initial, buffer.data.begin());
            buffer.sync(true);
        }
        template <class Map, class F> H create(Map& map, F init)
        {
            std::lock_guard lock(mutex);
            auto h = next++;
            try {
                init(map[h]);
                return h;
            } catch (...) {
                map.erase(h);
                throw;
            }
        }
        template <class Map> void destroy(Map& map, H h)
        {
            std::lock_guard lock(mutex);
            map.erase(h);
        }

    public:
        VulkanMetalBackend(std::shared_ptr<VulkanDeviceContext> c,
            std::shared_ptr<HostGraphicsDevice> renderer)
            : context(std::move(c))
            , owner(std::move(renderer))
            , device(context->device)
        {
            VkPhysicalDeviceProperties p { };
            vkGetPhysicalDeviceProperties(context->physical, &p);
            limits = p.limits;
        }
        MetalCapabilities capabilities() const override
        {
            return { bool(context->flags & VK_QUEUE_COMPUTE_BIT),
                limits.maxImageDimension2D,
                std::min(31u, limits.maxPerStageDescriptorStorageBuffers),
                std::min(128u, limits.maxPerStageDescriptorSampledImages),
                std::min(16u, limits.maxPerStageDescriptorSamplers),
                limits.maxComputeWorkGroupInvocations,
                limits.maxColorAttachments,
                U(limits.minStorageBufferOffsetAlignment) };
        }
        H create_buffer(uint64_t size, std::span<const uint8_t> data) override
        {
            return create(buffers, [&](Buffer& b) { allocate(b, size, data); });
        }
        void destroy_buffer(H h) override { destroy(buffers, h); }
        void write_buffer(
            H h, uint64_t off, std::span<const uint8_t> src) override
        {
            std::lock_guard lock(mutex);
            auto& b = buffers.at(h);
            b.range(off, src.size());
            std::ranges::copy(src, b.data.data() + off);
            b.sync(true);
        }
        void read_buffer(H h, uint64_t off, std::span<uint8_t> dst) override
        {
            std::lock_guard lock(mutex);
            auto& b = buffers.at(h);
            b.range(off, dst.size());
            b.sync(false);
            std::memcpy(dst.data(), b.data.data() + off, dst.size());
        }
        std::span<uint8_t> contents(H h) override
        {
            std::lock_guard lock(mutex);
            return buffers.at(h).data;
        }
        void synchronize_buffer(H h, bool upload) override
        {
            std::lock_guard lock(mutex);
            buffers.at(h).sync(upload);
        }
        H create_texture(
            MetalTexture d, std::shared_ptr<HostSurface> surface) override
        {
            return create(textures, [&](Texture& t) {
                require(d.width && d.height &&
                            std::max(d.width, d.height) <=
                                limits.maxImageDimension2D &&
                            d.levels &&
                            d.levels <=
                                U(std::bit_width(std::max(d.width, d.height))),
                    "texture dimensions");
                t.desc = d;
                t.fmt = format(d.format);
                t.surface = surface;
                t.device = device;
                if (d.linear) {
                    const auto& view = *d.linear;
                    auto row = H(d.width) * t.fmt.bytes;
                    require(!surface && d.levels == 1 &&
                                t.fmt.aspect == color && view.pitch >= row &&
                                view.pitch % t.fmt.bytes == 0 &&
                                view.offset % 4 == 0 &&
                                view.offset % t.fmt.bytes == 0,
                        "invalid linear texture");
                    buffers.at(view.buffer)
                        .range(
                            view.offset, H(view.pitch) * (d.height - 1) + row);
                }
                if (surface) {
                    auto desc = surface->descriptor();
                    require(desc.width == d.width && desc.height == d.height &&
                                (d.format == MetalFormat::BGRA8Unorm ||
                                    d.format == MetalFormat::BGRA8Unorm_sRGB) &&
                                d.levels == 1 && !d.storage,
                        "surface format or dimensions");
                    return;
                }
                require(!d.storage || d.format == MetalFormat::RGBA8Unorm,
                    "storage image requires RGBA8Unorm");
                auto i = info<VkImageCreateInfo>(
                    VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO);
                i.imageType = VK_IMAGE_TYPE_2D;
                i.format = t.fmt.vk;
                i.extent = { d.width, d.height, 1 };
                i.mipLevels = d.levels;
                i.arrayLayers = 1;
                i.samples = VK_SAMPLE_COUNT_1_BIT;
                i.usage =
                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                    VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    (t.fmt.aspect == color
                            ? VK_IMAGE_USAGE_SAMPLED_BIT |
                                  VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                                  VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT
                            : VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT);
                if (d.storage)
                    i.usage |= VK_IMAGE_USAGE_STORAGE_BIT;
                VmaAllocationCreateInfo a { };
                a.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
                t.allocator = context->allocator;
                vkcheck(vmaCreateImage(
                    t.allocator, &i, &a, &t.image, &t.memory, nullptr));
                auto v = info<VkImageViewCreateInfo>(
                    VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
                v.image = t.image;
                v.viewType = VK_IMAGE_VIEW_TYPE_2D;
                v.format = i.format;
                v.subresourceRange = { t.fmt.aspect, 0, d.levels, 0, 1 };
                if (d.format == MetalFormat::A8Unorm) {
                    // A8 is stored in the red channel on Vulkan 1.0.
                    v.components = { VK_COMPONENT_SWIZZLE_ZERO,
                        VK_COMPONENT_SWIZZLE_ZERO, VK_COMPONENT_SWIZZLE_ZERO,
                        VK_COMPONENT_SWIZZLE_R };
                }
                vkcheck(vkCreateImageView(device, &v, nullptr, &t.view));
                if (d.levels == 1 && d.format != MetalFormat::A8Unorm)
                    t.attachment = t.view;
                else {
                    v.components = { };
                    v.subresourceRange.levelCount = 1;
                    vkcheck(
                        vkCreateImageView(device, &v, nullptr, &t.attachment));
                }
            });
        }
        void destroy_texture(H h) override { destroy(textures, h); }
        void transfer(H h, MetalRegion region, U stride,
            std::span<const uint8_t> src, std::span<uint8_t> dst, bool upload)
        {
            // Preserve padding and bytes outside the last copied scanline.
            auto initial = upload ? src : std::span<const uint8_t>(dst);
            auto staging = create_buffer(initial.size(), initial);
            try {
                auto r = submit({ MetalBufferTextureCopy {
                    staging, h, 0, stride, region, upload } });
                if (!r.completed)
                    throw std::runtime_error(r.error);
                if (!upload)
                    read_buffer(staging, 0, dst);
            } catch (...) {
                destroy_buffer(staging);
                throw;
            }
            destroy_buffer(staging);
        }
        void replace_region(H h, MetalRegion region, U row,
            std::span<const uint8_t> data) override
        {
            transfer(h, region, row, data, { }, true);
        }
        void get_bytes(
            H h, MetalRegion region, U row, std::span<uint8_t> data) override
        {
            transfer(h, region, row, { }, data, false);
        }
        H create_sampler(MetalSampler s) override
        {
            return create(samplers, [&](Sampler& sampler) {
                make_sampler(device, sampler, s);
            });
        }
        void destroy_sampler(H h) override { destroy(samplers, h); }
        H create_depth_stencil_state(MetalDepthStencilState s) override
        {
            return create(states, [&](auto& state) { state = s; });
        }
        void destroy_depth_stencil_state(H h) override { destroy(states, h); }
        H create_render_pipeline(const MetalRenderPipeline& p) override
        {
            return create(pipelines, [&](Pipeline& pipe) {
                pipe.device = device;
                pipe.render = link_render_pipeline(p.vertex, p.fragment);
                pipe.render.attributes = p.attributes;
                pipe.render.alpha_blend = p.alpha_blend;
                pipe.render.blend = p.blend;
                pipe.init(*context, limits, { &p.vertex, &p.fragment });
            });
        }
        H create_compute_pipeline(const MetalComputePipeline& p) override
        {
            require(capabilities().supports_compute, "no compute queue");
            return create(pipelines, [&](Pipeline& pipe) {
                pipe.device = device;
                pipe.compute = link_compute_pipeline(p.kernel);
                pipe.init(*context, limits, { &p.kernel });
            });
        }
        void destroy_render_pipeline(H h) override { destroy(pipelines, h); }
        void destroy_compute_pipeline(H h) override { destroy(pipelines, h); }
        MetalCompletion submit(const MetalCommandList&) override;

    private:
        void bind(Batch&, Pipeline&, const MetalBindings&,
            const MetalBindings* fragment = nullptr,
            std::span<const VkImageView> colors = { });
        VkPipeline graphics(Batch&, Pipeline&, const MetalDraw&,
            const std::vector<H>&, VkRenderPass, U);
        void encode(Batch&, const MetalRenderPass&);
        void encode(Batch&, const MetalDispatch&);
        void encode(Batch&, const MetalCopyBuffer&);
        void encode(Batch&, const MetalFillBuffer&);
        void encode(Batch&, const MetalCopyTexture&);
        void encode(Batch&, const MetalBufferTextureCopy&);
        void encode(Batch&, const MetalMipmaps&);
        void encode(Batch&, const MetalPresent&);
    };

    void VulkanMetalBackend::bind(Batch& b, Pipeline& pipe,
        const MetalBindings& bindings, const MetalBindings* fragment,
        std::span<const VkImageView> colors)
    {
        if (pipe.bindings.empty())
            return;
        std::map<VkDescriptorType, U> counts;
        for (auto& r : pipe.bindings)
            counts[descriptor(r.resource)]++;
        std::vector<VkDescriptorPoolSize> sizes;
        for (auto [type, n] : counts)
            sizes.push_back({ type, n });
        auto p = info<VkDescriptorPoolCreateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO);
        p.maxSets = 1;
        p.poolSizeCount = U(sizes.size());
        p.pPoolSizes = sizes.data();
        auto& pool = b.descriptors.emplace_back();
        vkcheck(vkCreateDescriptorPool(device, &p, nullptr, &pool));
        auto a = info<VkDescriptorSetAllocateInfo>(
            VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO);
        a.descriptorPool = pool;
        a.descriptorSetCount = 1;
        a.pSetLayouts = &pipe.set;
        VkDescriptorSet set { };
        vkcheck(vkAllocateDescriptorSets(device, &a, &set));
        for (auto r : pipe.bindings) {
            if (r.constant_sampler)
                continue;
            const auto& state =
                r.stage == MetalStage::Fragment ? *fragment : bindings;
            auto w = info<VkWriteDescriptorSet>(
                VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET);
            w.dstSet = set;
            w.dstBinding = r.binding;
            w.descriptorCount = 1;
            w.descriptorType = descriptor(r.resource);
            VkDescriptorBufferInfo buf { };
            VkDescriptorImageInfo image { };
            if (r.resource == MetalResource::Buffer) {
                auto& binding = state.buffers.at(r.index);
                Buffer* buffer { };
                if (!binding.bytes.empty()) {
                    auto& temp =
                        b.temporary.emplace_back(std::make_unique<Buffer>());
                    allocate(*temp, binding.bytes.size(), binding.bytes);
                    buffer = temp.get();
                } else
                    buffer = &buffers.at(binding.buffer);
                buffer->range(binding.offset, 1);
                require(
                    binding.offset % limits.minStorageBufferOffsetAlignment ==
                        0,
                    "unaligned storage buffer");
                buf = { buffer->buffer, binding.offset,
                    std::min<VkDeviceSize>(
                        ((buffer->data.size() + 3) & ~size_t { 3 }) -
                            binding.offset,
                        limits.maxStorageBufferRange) };
                w.pBufferInfo = &buf;
            } else {
                if (r.resource == MetalResource::InputAttachment) {
                    require(
                        r.index < colors.size(), "missing framebuffer input");
                    image.imageView = colors[r.index];
                    image.imageLayout = general;
                } else if (r.resource == MetalResource::Sampler)
                    image.sampler =
                        samplers.at(state.samplers.at(r.index)).handle;
                else {
                    auto& t = textures.at(state.textures.at(r.index));
                    bool write = r.resource == MetalResource::StorageTexture;
                    require(t.fmt.aspect == color && (!write || t.desc.storage),
                        "texture usage");
                    image.imageView = write ? t.attachment : t.view;
                    image.imageLayout = general;
                }
                w.pImageInfo = &image;
            }
            vkUpdateDescriptorSets(device, 1, &w, 0, nullptr);
        }
        vkCmdBindDescriptorSets(b.cmd,
            fragment ? VK_PIPELINE_BIND_POINT_GRAPHICS
                     : VK_PIPELINE_BIND_POINT_COMPUTE,
            pipe.layout, 0, 1, &set, 0, nullptr);
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalDispatch& dispatch)
    {
        auto& pipe = pipelines.at(dispatch.pipeline);
        require(bool(pipe.compute.kernel.ir), "expected compute pipeline");
        auto t = dispatch.threads_per_group, g = dispatch.groups;
        auto valid = [&](U local, U count, U i) {
            return local && local <= limits.maxComputeWorkGroupSize[i] &&
                   count <= limits.maxComputeWorkGroupCount[i];
        };
        require(valid(t.x, g.x, 0) && valid(t.y, g.y, 1) &&
                    valid(t.z, g.z, 2) &&
                    uint64_t(t.x) * t.y * t.z <=
                        limits.maxComputeWorkGroupInvocations,
            "invalid dispatch dimensions");
        auto& p = pipe.variants[{ t.x, t.y, t.z }];
        if (!p) {
            Shader shader(device, pipe.compute.kernel, t);
            auto ci = info<VkComputePipelineCreateInfo>(
                VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO);
            ci.layout = pipe.layout;
            ci.stage = shader.shader;
            vkcheck(vkCreateComputePipelines(
                device, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
        }
        vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
        bind(b, pipe, dispatch.bindings);
        vkCmdDispatch(b.cmd, g.x, g.y, g.z);
    }
    VkFormat attribute_format(MetalType t, U source)
    {
        require(t.lanes && t.lanes <= 4 && t.columns == 1, "vertex attribute");
        // Vertex fetch performs widening, normalization and missing-channel
        // expansion. Shader arithmetic may use float even for a half or
        // normalized byte attribute.
        static constexpr VkFormat packed[] = { VK_FORMAT_UNDEFINED,
            VK_FORMAT_R8G8_UINT, VK_FORMAT_R8G8B8_UINT, VK_FORMAT_R8G8B8A8_UINT,
            VK_FORMAT_R8G8_SINT, VK_FORMAT_R8G8B8_SINT, VK_FORMAT_R8G8B8A8_SINT,
            VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8B8_UNORM,
            VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8_SNORM,
            VK_FORMAT_R8G8B8_SNORM, VK_FORMAT_R8G8B8A8_SNORM,
            VK_FORMAT_R16G16_UINT, VK_FORMAT_R16G16B16_UINT,
            VK_FORMAT_R16G16B16A16_UINT, VK_FORMAT_R16G16_SINT,
            VK_FORMAT_R16G16B16_SINT, VK_FORMAT_R16G16B16A16_SINT,
            VK_FORMAT_R16G16_UNORM, VK_FORMAT_R16G16B16_UNORM,
            VK_FORMAT_R16G16B16A16_UNORM, VK_FORMAT_R16G16_SNORM,
            VK_FORMAT_R16G16B16_SNORM, VK_FORMAT_R16G16B16A16_SNORM,
            VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16_SFLOAT,
            VK_FORMAT_R16G16B16A16_SFLOAT };
        if (source && source < std::size(packed))
            return packed[source];
        if (source == 40 || source == 41)
            return source == 40 ? VK_FORMAT_A2B10G10R10_SNORM_PACK32
                                : VK_FORMAT_A2B10G10R10_UNORM_PACK32;
        if (source == 42)
            return VK_FORMAT_B8G8R8A8_UNORM;
        static constexpr VkFormat formats[][4] = {
            { VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT,
                VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT },
            { VK_FORMAT_R32_SINT, VK_FORMAT_R32G32_SINT,
                VK_FORMAT_R32G32B32_SINT, VK_FORMAT_R32G32B32A32_SINT },
            { VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT,
                VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT }
        };
        require(t.scalar >= MetalScalar::Float && t.scalar <= MetalScalar::UInt,
            "vertex scalar");
        if (source) {
            require(source >= 28 && source < 40, "vertex format");
            return formats[(source - 28) / 4][(source - 28) % 4];
        }
        return formats[U(t.scalar) - 1][t.lanes - 1];
    }
    VkPipeline VulkanMetalBackend::graphics(Batch& b, Pipeline& pipe,
        const MetalDraw& draw, const std::vector<H>& formats, VkRenderPass pass,
        U colors)
    {
        auto& r = pipe.render;
        require(bool(r.vertex.ir), "expected render pipeline");
        auto key = formats;
        key.insert(key.end(),
            { colors, H(draw.primitive), H(draw.cull), H(draw.winding),
                H(draw.fill), draw.depth_stencil, draw.stencil_reference });
        auto& p = pipe.variants[key];
        std::vector<VkVertexInputAttributeDescription> attrs;
        std::vector<VkVertexInputBindingDescription> inputs;
        for (auto& input : r.vertex.inputs) {
            auto it = std::ranges::find(
                r.attributes, input.location, &MetalVertexAttribute::location);
            require(it != r.attributes.end(), "missing vertex attribute");
            auto& a = *it;
            require(a.buffer < limits.maxVertexInputBindings &&
                        a.offset <= limits.maxVertexInputAttributeOffset &&
                        a.stride <= limits.maxVertexInputBindingStride,
                "vertex layout");
            attrs.push_back({ a.location, a.buffer,
                attribute_format(input.type, a.format), a.offset });
            if (std::ranges::find(inputs, a.buffer,
                    &VkVertexInputBindingDescription::binding) ==
                inputs.end()) {
                inputs.push_back({ a.buffer, a.stride,
                    a.per_instance ? VK_VERTEX_INPUT_RATE_INSTANCE
                                   : VK_VERTEX_INPUT_RATE_VERTEX });
                auto& src = draw.vertex.buffers.at(a.buffer);
                Buffer* buffer { };
                if (src.bytes.empty())
                    buffer = &buffers.at(src.buffer);
                else {
                    auto& temp =
                        b.temporary.emplace_back(std::make_unique<Buffer>());
                    allocate(*temp, src.bytes.size(), src.bytes);
                    buffer = temp.get();
                }
                buffer->range(src.offset, 1);
                VkDeviceSize offset = src.offset;
                vkCmdBindVertexBuffers(
                    b.cmd, a.buffer, 1, &buffer->buffer, &offset);
            }
        }
        if (p)
            return p;
        Shader vertex(device, r.vertex), fragment(device, r.fragment);
        VkPipelineShaderStageCreateInfo shaders[] { vertex.shader,
            fragment.shader };
        auto vi = info<VkPipelineVertexInputStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO);
        vi.vertexAttributeDescriptionCount = U(attrs.size());
        vi.pVertexAttributeDescriptions = attrs.data();
        vi.vertexBindingDescriptionCount = U(inputs.size());
        vi.pVertexBindingDescriptions = inputs.data();
        auto ia = info<VkPipelineInputAssemblyStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO);
        ia.topology = VkPrimitiveTopology(draw.primitive);
        auto vp = info<VkPipelineViewportStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO);
        vp.viewportCount = vp.scissorCount = 1;
        auto rs = info<VkPipelineRasterizationStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO);
        rs.lineWidth = 1;
        rs.depthBiasEnable = VK_TRUE;
        if (draw.fill == MetalTriangleFill::Lines) {
            require(context->features.fillModeNonSolid, "triangle line fill");
            rs.polygonMode = VK_POLYGON_MODE_LINE;
        }
        rs.cullMode = U(draw.cull);
        rs.frontFace = draw.winding == MetalWinding::Clockwise
                           ? VK_FRONT_FACE_CLOCKWISE
                           : VK_FRONT_FACE_COUNTER_CLOCKWISE;
        auto ms = info<VkPipelineMultisampleStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO);
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        auto ds = info<VkPipelineDepthStencilStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO);
        if (draw.depth_stencil) {
            auto& s = states.at(draw.depth_stencil);
            ds.depthTestEnable =
                s.depth_write || s.depth_compare != MetalCompare::Always;
            ds.depthWriteEnable = s.depth_write;
            ds.depthCompareOp = VkCompareOp(s.depth_compare);
            ds.stencilTestEnable = s.stencil_test;
            auto face = [&](MetalStencilFace f) {
                return VkStencilOpState { VkStencilOp(f.fail),
                    VkStencilOp(f.pass), VkStencilOp(f.depth_fail),
                    VkCompareOp(f.compare), f.read_mask, f.write_mask,
                    draw.stencil_reference };
            };
            ds.front = face(s.front);
            ds.back = face(s.back);
        }
        VkPipelineColorBlendAttachmentState blend { };
        // Metal's RGBA write mask runs from the high bit to the low bit.
        auto mask = r.blend.write_mask;
        blend.colorWriteMask = ((mask & 8) >> 3) | ((mask & 4) >> 1) |
                               ((mask & 2) << 1) | ((mask & 1) << 3);
        blend.blendEnable = r.alpha_blend;
        blend.srcColorBlendFactor = blend_factor(r.blend.source_rgb);
        blend.dstColorBlendFactor = blend_factor(r.blend.destination_rgb);
        blend.srcAlphaBlendFactor = blend_factor(r.blend.source_alpha);
        blend.dstAlphaBlendFactor = blend_factor(r.blend.destination_alpha);
        blend.colorBlendOp = VkBlendOp(r.blend.rgb_op);
        blend.alphaBlendOp = VkBlendOp(r.blend.alpha_op);
        std::vector<VkPipelineColorBlendAttachmentState> attachments(
            colors, blend);
        auto cb = info<VkPipelineColorBlendStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO);
        cb.attachmentCount = colors;
        cb.pAttachments = attachments.data();
        VkDynamicState dynamic[] { VK_DYNAMIC_STATE_VIEWPORT,
            VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_BLEND_CONSTANTS,
            VK_DYNAMIC_STATE_DEPTH_BIAS };
        auto dyn = info<VkPipelineDynamicStateCreateInfo>(
            VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO);
        dyn.dynamicStateCount = std::size(dynamic);
        dyn.pDynamicStates = dynamic;
        auto ci = info<VkGraphicsPipelineCreateInfo>(
            VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO);
        ci.stageCount = 2;
        ci.pStages = shaders;
        ci.pVertexInputState = &vi;
        ci.pInputAssemblyState = &ia;
        ci.pViewportState = &vp;
        ci.pRasterizationState = &rs;
        ci.pMultisampleState = &ms;
        ci.pDepthStencilState = &ds;
        ci.pColorBlendState = &cb;
        ci.pDynamicState = &dyn;
        ci.layout = pipe.layout;
        ci.renderPass = pass;
        vkcheck(vkCreateGraphicsPipelines(
            device, VK_NULL_HANDLE, 1, &ci, nullptr, &p));
        return p;
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalRenderPass& pass)
    {
        std::vector<VkAttachmentDescription> descriptions;
        std::vector<VkClearValue> clears;
        std::vector<VkAttachmentReference> colors;
        std::vector<VkImageView> views;
        std::set<VkImage> attached;
        std::vector<H> formats;
        VkExtent2D extent { };
        auto attach = [&](const MetalAttachment& a, bool depth) {
            auto& t = textures.at(a.texture);
            require((t.fmt.aspect != color) == depth, "attachment format");
            if (!extent.width)
                extent = { t.desc.width, t.desc.height };
            require(extent.width == t.desc.width &&
                        extent.height == t.desc.height &&
                        attached.insert(t.image).second,
                "incompatible attachments");
            VkAttachmentDescription d { };
            d.format = t.fmt.vk;
            d.samples = VK_SAMPLE_COUNT_1_BIT;
            d.initialLayout = d.finalLayout = general;
            d.loadOp = d.stencilLoadOp =
                a.load == MetalLoad::Load    ? VK_ATTACHMENT_LOAD_OP_LOAD
                : a.load == MetalLoad::Clear ? VK_ATTACHMENT_LOAD_OP_CLEAR
                                             : VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            d.storeOp = d.stencilStoreOp =
                a.store == MetalStore::Store ? VK_ATTACHMENT_STORE_OP_STORE
                                             : VK_ATTACHMENT_STORE_OP_DONT_CARE;
            VkClearValue clear { };
            if (depth)
                clear.depthStencil = { a.clear_depth, a.clear_stencil };
            else
                std::ranges::copy(a.clear, clear.color.float32);
            formats.push_back(d.format);
            views.push_back(t.attachment);
            clears.push_back(clear);
            descriptions.push_back(d);
            return VkAttachmentReference { U(views.size() - 1), general };
        };
        require(pass.colors.size() <= limits.maxColorAttachments,
            "too many attachments");
        for (auto& a : pass.colors)
            colors.push_back(attach(a, false));
        VkAttachmentReference depth { };
        if (pass.depth_stencil)
            depth = attach(*pass.depth_stencil, true);
        require(!views.empty(), "empty render pass");
        VkSubpassDescription sub { };
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = U(colors.size());
        sub.pColorAttachments = colors.data();
        if (pass.depth_stencil)
            sub.pDepthStencilAttachment = &depth;
        auto rp = info<VkRenderPassCreateInfo>(
            VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO);
        rp.attachmentCount = U(views.size());
        rp.pAttachments = descriptions.data();
        rp.subpassCount = 1;
        rp.pSubpasses = &sub;
        const auto feedback =
            std::ranges::any_of(pass.draws, [&](const auto& draw) {
                return pipelines.at(draw.pipeline).framebuffer_fetch;
            });
        // Reading a prior fragment's color is a subpass input, not
        // arbitrary sampling of an image currently being rendered.
        const VkSubpassDependency between_draws { 0, 0,
            VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
            VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_ACCESS_INPUT_ATTACHMENT_READ_BIT, VK_DEPENDENCY_BY_REGION_BIT };
        if (feedback) {
            require(
                colors.size() <= limits.maxPerStageDescriptorInputAttachments,
                "too many framebuffer inputs");
            sub.inputAttachmentCount = U(colors.size());
            sub.pInputAttachments = colors.data();
            rp.dependencyCount = 1;
            rp.pDependencies = &between_draws;
        }
        formats.push_back(feedback);
        auto& render = b.passes.emplace_back();
        vkcheck(vkCreateRenderPass(device, &rp, nullptr, &render));
        auto fb = info<VkFramebufferCreateInfo>(
            VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO);
        fb.renderPass = render;
        fb.attachmentCount = U(views.size());
        fb.pAttachments = views.data();
        fb.width = extent.width;
        fb.height = extent.height;
        fb.layers = 1;
        auto& frame = b.frames.emplace_back();
        vkcheck(vkCreateFramebuffer(device, &fb, nullptr, &frame));
        auto start = info<VkRenderPassBeginInfo>(
            VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO);
        start.renderPass = render;
        start.framebuffer = frame;
        start.renderArea.extent = extent;
        start.clearValueCount = U(clears.size());
        start.pClearValues = clears.data();
        vkCmdBeginRenderPass(b.cmd, &start, VK_SUBPASS_CONTENTS_INLINE);
        for (auto& d : pass.draws) {
            auto& pipe = pipelines.at(d.pipeline);
            for (auto& resource : pipe.bindings) {
                if (resource.resource != MetalResource::Texture &&
                    resource.resource != MetalResource::StorageTexture)
                    continue;
                auto& state = resource.stage == MetalStage::Vertex ? d.vertex
                                                                   : d.fragment;
                require(
                    !attached.contains(
                        textures.at(state.textures.at(resource.index)).image),
                    "attachment feedback is unsupported");
            }
            auto p = graphics(b, pipe, d, formats, render, U(colors.size()));
            vkCmdBindPipeline(b.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
            auto v = d.viewport.value_or(MetalViewport {
                0, 0, float(extent.width), float(extent.height) });
            require(v.width > 0 && v.height > 0 &&
                        v.width <= float(limits.maxViewportDimensions[0]) &&
                        v.height <= float(limits.maxViewportDimensions[1]) &&
                        v.near_z >= 0 && v.far_z <= 1,
                "viewport");
            VkViewport viewport { v.x, v.y, v.width, v.height, v.near_z,
                v.far_z };
            vkCmdSetViewport(b.cmd, 0, 1, &viewport);
            vkCmdSetBlendConstants(b.cmd, d.blend_color.data());
            const auto& bias = d.depth_bias;
            require(bias.clamp == 0 || context->features.depthBiasClamp,
                "depth bias clamp");
            vkCmdSetDepthBias(b.cmd, bias.bias, bias.clamp, bias.slope_scale);
            auto s = d.scissor.value_or(
                MetalScissor { 0, 0, extent.width, extent.height });
            require(s.x <= extent.width && s.y <= extent.height &&
                        s.width <= extent.width - s.x &&
                        s.height <= extent.height - s.y,
                "scissor");
            VkRect2D rect { { int32_t(s.x), int32_t(s.y) },
                { s.width, s.height } };
            vkCmdSetScissor(b.cmd, 0, 1, &rect);
            bind(b, pipe, d.vertex, &d.fragment,
                std::span(views).first(colors.size()));
            if (pipe.framebuffer_fetch) {
                const VkMemoryBarrier barrier {
                    VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr,
                    between_draws.srcAccessMask, between_draws.dstAccessMask
                };
                vkCmdPipelineBarrier(b.cmd, between_draws.srcStageMask,
                    between_draws.dstStageMask, between_draws.dependencyFlags,
                    1, &barrier, 0, nullptr, 0, nullptr);
            }
            if (d.index_buffer) {
                auto& indices = buffers.at(d.index_buffer);
                U stride = d.index32 ? 4 : 2;
                indices.range(d.index_offset, (H(d.first) + d.count) * stride);
                require(d.index_offset % stride == 0, "index offset");
                vkCmdBindIndexBuffer(b.cmd, indices.buffer, d.index_offset,
                    d.index32 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16);
                vkCmdDrawIndexed(b.cmd, d.count, d.instances, d.first,
                    d.base_vertex, d.base_instance);
            } else
                vkCmdDraw(
                    b.cmd, d.count, d.instances, d.first, d.base_instance);
        }
        vkCmdEndRenderPass(b.cmd);
    }

    void VulkanMetalBackend::encode(Batch& b, const MetalCopyBuffer& c)
    {
        auto& src = buffers.at(c.src);
        auto& dst = buffers.at(c.dst);
        src.range(c.src_offset, c.size);
        dst.range(c.dst_offset, c.size);
        require(c.size &&
                    (c.src != c.dst || c.src_offset + c.size <= c.dst_offset ||
                        c.dst_offset + c.size <= c.src_offset),
            "overlapping buffer copy");
        VkBufferCopy region { c.src_offset, c.dst_offset, c.size };
        vkCmdCopyBuffer(b.cmd, src.buffer, dst.buffer, 1, &region);
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalFillBuffer& c)
    {
        auto& dst = buffers.at(c.buffer);
        dst.range(c.offset, c.size);
        require(
            c.size && c.size % 4 == 0 && c.offset % 4 == 0, "fill alignment");
        vkCmdFillBuffer(
            b.cmd, dst.buffer, c.offset, c.size, 0x01010101u * c.value);
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalBufferTextureCopy& c)
    {
        auto& t = textures.at(c.texture);
        auto& buffer = buffers.at(c.buffer);
        auto r = c.region;
        t.check(r);
        U bytes = t.fmt.bytes;
        U row = c.bytes_per_row ? c.bytes_per_row : r.width * bytes;
        require(row % bytes == 0 && row / bytes >= r.width &&
                    c.offset % bytes == 0 && c.offset % 4 == 0,
            "buffer texture pitch or aspect");
        buffer.range(c.offset, H(row) * (r.height - 1) + H(r.width) * bytes);
        VkBufferImageCopy copy { c.offset, row / bytes, 0,
            { t.fmt.aspect, r.level, 0, 1 }, { int32_t(r.x), int32_t(r.y), 0 },
            { r.width, r.height, 1 } };
        auto transfer = [&](const VkBufferImageCopy* regions, U count) {
            if (c.to_texture)
                vkCmdCopyBufferToImage(
                    b.cmd, buffer.buffer, t.image, general, count, regions);
            else
                vkCmdCopyImageToBuffer(
                    b.cmd, t.image, general, buffer.buffer, count, regions);
        };
        if (std::has_single_bit(t.fmt.aspect)) {
            transfer(&copy, 1);
            return;
        }
        // Metal packs D32 and S8 into an eight-byte texel. Vulkan copies
        // each aspect separately. A one-column region lets bufferRowLength
        // describe the original interleaved stride without a CPU round trip.
        std::vector<VkBufferImageCopy> regions;
        regions.reserve(2 * r.width);
        copy.imageExtent.width = 1;
        for (U x = 0; x < r.width; ++x) {
            copy.imageOffset.x = int32_t(r.x + x);
            copy.bufferOffset = c.offset + H(x) * bytes;
            copy.bufferRowLength = row / 4;
            copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT;
            regions.push_back(copy);
            copy.bufferOffset += 4;
            copy.bufferRowLength = row;
            copy.imageSubresource.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT;
            regions.push_back(copy);
        }
        transfer(regions.data(), U(regions.size()));
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalCopyTexture& c)
    {
        auto& src = textures.at(c.src);
        auto& dst = textures.at(c.dst);
        auto r = c.region;
        src.check(r);
        dst.check({ c.x, c.y, r.width, r.height, c.level });
        require(src.fmt.vk == dst.fmt.vk &&
                    (src.image != dst.image || r.level != c.level),
            "incompatible texture copy");
        VkImageCopy copy { { src.fmt.aspect, r.level, 0, 1 },
            { int32_t(r.x), int32_t(r.y), 0 },
            { dst.fmt.aspect, c.level, 0, 1 },
            { int32_t(c.x), int32_t(c.y), 0 }, { r.width, r.height, 1 } };
        vkCmdCopyImage(b.cmd, src.image, general, dst.image, general, 1, &copy);
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalMipmaps& c)
    {
        auto& t = textures.at(c.texture);
        VkFormatProperties props { };
        vkGetPhysicalDeviceFormatProperties(
            context->physical, t.fmt.vk, &props);
        constexpr auto required =
            VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT |
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT;
        require(t.fmt.aspect == color &&
                    (props.optimalTilingFeatures & required) == required,
            "mipmap format");
        for (U i = 1; i < t.desc.levels; i++) {
            auto src = t.extent(i - 1), dst = t.extent(i);
            VkImageBlit blit { { color, i - 1, 0, 1 },
                { { }, { int32_t(src.width), int32_t(src.height), 1 } },
                { color, i, 0, 1 },
                { { }, { int32_t(dst.width), int32_t(dst.height), 1 } } };
            vkCmdBlitImage(b.cmd, t.image, general, t.image, general, 1, &blit,
                VK_FILTER_LINEAR);
            b.barrier();
        }
    }
    void VulkanMetalBackend::encode(Batch& b, const MetalPresent& c)
    {
        auto& t = textures.at(c.texture);
        require(bool(t.surface), "present requires a surface");
        b.presents.push_back(t.surface);
    }
    MetalCompletion VulkanMetalBackend::submit(const MetalCommandList& commands)
    {
        std::lock_guard lock(mutex);
        try {
            Batch batch(device);
            // Vulkan optimal images are distinct from the Metal buffer
            // they alias. Synchronize each active view at encoder boundaries
            // in this same command buffer, preserving row padding.
            std::vector<std::map<H, bool>> linear;
            auto use = [&](H handle, bool write) {
                auto& t = textures.at(handle);
                batch.used.insert(&t);
                if (t.desc.linear)
                    linear.back()[handle] |= write;
                if (t.surface) {
                    auto& item = batch.images[t.surface->key()];
                    require(!item.surface || item.surface == t.surface,
                        "conflicting surface identities");
                    item.surface = t.surface;
                    item.written |= write;
                }
            };
            auto resources = [&](H pipeline, const MetalBindings& first,
                                 const MetalBindings* second = nullptr) {
                for (auto& r : pipelines.at(pipeline).bindings) {
                    if (r.resource != MetalResource::Texture &&
                        r.resource != MetalResource::StorageTexture)
                        continue;
                    auto& state = second && r.stage == MetalStage::Fragment
                                      ? *second
                                      : first;
                    use(state.textures.at(r.index), r.writable);
                }
            };
            for (auto& cmd : commands) {
                linear.emplace_back();
                std::visit(
                    [&](auto& c) {
                        using T = std::decay_t<decltype(c)>;
                        if constexpr (std::is_same_v<T, MetalRenderPass>) {
                            for (auto a : c.colors)
                                use(a.texture, true);
                            if (c.depth_stencil)
                                use(c.depth_stencil->texture, true);
                            for (auto& draw : c.draws)
                                resources(
                                    draw.pipeline, draw.vertex, &draw.fragment);
                        } else if constexpr (std::is_same_v<T, MetalDispatch>)
                            resources(c.pipeline, c.bindings);
                        else if constexpr (std::is_same_v<T,
                                               MetalCopyTexture>) {
                            use(c.src, false);
                            use(c.dst, true);
                        } else if constexpr (std::is_same_v<T,
                                                 MetalBufferTextureCopy>)
                            use(c.texture, c.to_texture);
                        else if constexpr (std::is_same_v<T, MetalMipmaps>)
                            use(c.texture, true);
                        else if constexpr (std::is_same_v<T, MetalPresent>)
                            use(c.texture, false);
                    },
                    cmd);
            }
            auto execute = [&] {
                batch.begin(context->family);
                for (auto& [_, s] : batch.images)
                    batch.transition(s.image, color, 1, s.layout, general);
                for (auto t : batch.used) {
                    if (t->surface) {
                        auto& s = batch.images.at(t->surface->key());
                        t->image = s.image;
                        t->view = t->attachment = s.view;
                        if (t->desc.format == MetalFormat::BGRA8Unorm_sRGB) {
                            auto v = info<VkImageViewCreateInfo>(
                                VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO);
                            v.image = s.image;
                            v.viewType = VK_IMAGE_VIEW_TYPE_2D;
                            v.format = t->fmt.vk;
                            v.subresourceRange = { color, 0, 1, 0, 1 };
                            auto& view = batch.surface_views.emplace_back();
                            vkcheck(
                                vkCreateImageView(device, &v, nullptr, &view));
                            t->view = t->attachment = view;
                        }
                    } else if (!t->initialized)
                        batch.transition(t->image, t->fmt.aspect,
                            t->desc.levels, VK_IMAGE_LAYOUT_UNDEFINED, general);
                }
                size_t index = 0;
                for (auto& cmd : commands) {
                    const auto& views = linear[index++];
                    auto synchronize = [&](bool upload) {
                        for (auto [handle, write] : views) {
                            if (!upload && !write)
                                continue;
                            const auto& d = textures.at(handle).desc;
                            const auto& v = *d.linear;
                            batch.barrier();
                            encode(batch,
                                MetalBufferTextureCopy { v.buffer, handle,
                                    v.offset, v.pitch,
                                    { 0, 0, d.width, d.height }, upload });
                        }
                    };
                    synchronize(true);
                    batch.barrier();
                    std::visit([&](auto& c) { encode(batch, c); }, cmd);
                    synchronize(false);
                }
                batch.finish(*context);
            };
            if (batch.images.empty())
                execute();
            else {
                std::lock_guard lifetime(context->surface_mutex);
                require(context->surfaces, "renderer detached");
                context->surfaces->with_images(batch.images, execute);
                for (auto& surface : batch.presents)
                    context->surfaces->present_image(surface);
            }
            return { true, { } };
        } catch (const std::exception& e) {
            return { false, e.what() };
        }
    }
}
std::shared_ptr<HostMetalDevice> make_vulkan_metal_backend(
    std::shared_ptr<VulkanDeviceContext> context,
    std::shared_ptr<HostGraphicsDevice> owner)
{
    return std::make_shared<VulkanMetalBackend>(
        std::move(context), std::move(owner));
}
}
