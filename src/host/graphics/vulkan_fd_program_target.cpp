/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "vulkan_fd_program_target.hpp"
#include "vulkan_program_transfer.hpp"
#include "graphics/host_graphics.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>
namespace ilemu {
namespace {
    constexpr VkImageUsageFlags usage =
        VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
        VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
        VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT;
    void check(VkResult result, const char* operation)
    {
        if (result != VK_SUCCESS)
            throw std::runtime_error { operation };
    }
    class SharedTarget final : public FdProgramTarget {
    public:
        SharedTarget(std::shared_ptr<GlesRenderer> owner,
            std::shared_ptr<HostSurface> surface, DeviceIdentity device,
            std::shared_ptr<VulkanFdProgramAllocation> allocation,
            VulkanFdProgramOwner& publisher, bool inverted)
            : FdProgramTarget { std::move(owner), std::move(surface), device }
            , allocation_ { std::move(allocation) }
            , publisher_ { publisher }
            , inverted_ { inverted }
            , width_ { surface_->descriptor().width }
            , height_ { surface_->descriptor().height }
        {
        }
        ImportKey allocation_key() const override { return allocation_; }
        std::uint64_t allocation_size() const override
        {
            return allocation_->size();
        }
        int export_memory_fd() const override
        {
            return allocation_->export_fd();
        }
        int export_ready_fd() const override { return allocation_->ready->export_fd(); }
        std::optional<std::uint32_t> initial_color() const override
        {
            return allocation_->initial_color;
        }
        ImportKey begin_publication() override
        {
            allocation_->prepare_publication();
            return allocation_->written;
        }
        int export_publication_fd() const override { return allocation_->written->export_fd(); }
        void released() override { allocation_->released = true; }
        void publish() override
        {
            published_ = publisher_.publish_program_target(*surface_, allocation_, allocation_->written, inverted_);
            if (published_.ready != allocation_->ready)
                throw std::runtime_error { "external program ready semaphore changed" };
            published_.ready.reset();
        }
        bool publication_current(const GlesRenderer& renderer, const HostSurface& surface) const override
        {
            return owner_.get() == &renderer && surface_.get() == &surface &&
                published_.generation != 0 && publisher_.publication_current(surface, published_);
        }
        bool recycle(const GlesRenderer& renderer, const std::shared_ptr<HostSurface>& surface,
            bool inverted, bool overwrite) override
        {
            if (surface_ || owner_.get() != &renderer || allocation_->released || !surface)
                return false;
            const auto descriptor = surface->descriptor();
            if (descriptor.kind != PerfSurfaceKind::GlesRenderTarget ||
                descriptor.width != width_ || descriptor.height != height_)
                return false;
            const auto color = overwrite ? std::optional<std::uint32_t> { 0U }
                                         : publisher_.program_clear_color(*surface);
            if (!color)
                return false;
            published_ = {};
            allocation_->initial_color = color;
            surface_ = surface;
            inverted_ = inverted;
            return true;
        }

    private:
        std::shared_ptr<VulkanFdProgramAllocation> allocation_;
        VulkanFdProgramOwner& publisher_;
        bool inverted_;
        const std::uint32_t width_, height_;
        VulkanFdProgramPublication published_;
    };
}
std::optional<GlesProgramTarget::DeviceIdentity> configure_fd_program_target(
    VkPhysicalDevice physical, std::uint32_t instance_version,
    std::vector<const char*>& extensions)
{
    VkPhysicalDeviceProperties legacy;
    vkGetPhysicalDeviceProperties(physical, &legacy);
    if (std::min(instance_version, legacy.apiVersion) < VK_API_VERSION_1_1)
        return std::nullopt;
    VkPhysicalDeviceIDProperties id {};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    VkPhysicalDeviceProperties2 properties {};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = &id;
    vkGetPhysicalDeviceProperties2(physical, &properties);
    std::uint32_t count { };
    check(vkEnumerateDeviceExtensionProperties(
              physical, nullptr, &count, nullptr),
        "enumerate external target extensions");
    std::vector<VkExtensionProperties> available(count);
    check(vkEnumerateDeviceExtensionProperties(
              physical, nullptr, &count, available.data()),
        "enumerate external target extensions");
    const char* required[] { VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME };
    for (const auto* name : required)
        if (std::ranges::none_of(available, [name](const auto& p) {
                return std::strcmp(name, p.extensionName) == 0;
            }))
            return std::nullopt;
    VkPhysicalDeviceExternalImageFormatInfo external {};
    external.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO;
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkPhysicalDeviceImageFormatInfo2 image {};
    image.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2;
    image.pNext = &external;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.type = VK_IMAGE_TYPE_2D;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = usage;
    image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkExternalImageFormatProperties exported {};
    exported.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    VkImageFormatProperties2 format {};
    format.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    format.pNext = &exported;
    const auto result =
        vkGetPhysicalDeviceImageFormatProperties2(physical, &image, &format);
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED)
        return std::nullopt;
    check(result, "query external target format");
    if (!(exported.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
        return std::nullopt;
    VkPhysicalDeviceExternalSemaphoreInfo semaphore {};
    semaphore.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
    semaphore.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkExternalSemaphoreProperties sync {};
    sync.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
    vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &semaphore, &sync);
    if (!(sync.externalSemaphoreFeatures &
            VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT))
        return std::nullopt;
    VkFormatProperties source, destination;
    vkGetPhysicalDeviceFormatProperties(
        physical, VK_FORMAT_B8G8R8A8_UNORM, &source);
    vkGetPhysicalDeviceFormatProperties(physical, image.format, &destination);
    constexpr auto blit =
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((source.optimalTilingFeatures & blit) != blit ||
        (destination.optimalTilingFeatures & blit) != blit)
        return std::nullopt;
    extensions.insert(
        extensions.end(), std::begin(required), std::end(required));
    GlesProgramTarget::DeviceIdentity device;
    std::copy(std::begin(id.deviceUUID), std::end(id.deviceUUID),
        device.uuid.begin());
    std::copy(std::begin(id.driverUUID), std::end(id.driverUUID),
        device.driver.begin());
    return device;
}
VulkanFdSemaphore::VulkanFdSemaphore(VkDevice device, PFN_vkGetSemaphoreFdKHR get_fd)
    : device_ { device }
    , get_fd_ { get_fd }
{
    VkExportSemaphoreCreateInfo external {};
    external.sType = VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO;
    external.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkSemaphoreCreateInfo info {};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    info.pNext = &external;
    check(vkCreateSemaphore(device_, &info, nullptr, &semaphore_),
        "create external program semaphore");
}
VulkanFdSemaphore::~VulkanFdSemaphore()
{
    vkDestroySemaphore(device_, semaphore_, nullptr);
}
int VulkanFdSemaphore::export_fd() const
{
    VkSemaphoreGetFdInfoKHR info {};
    info.sType = VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR;
    info.semaphore = semaphore_;
    info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    int fd;
    check(get_fd_(device_, &info, &fd), "export program semaphore");
    return fd;
}
VulkanFdProgramAllocation::VulkanFdProgramAllocation(VkPhysicalDevice physical,
    VkDevice device, std::uint32_t width, std::uint32_t height,
    PFN_vkGetMemoryFdKHR get_memory_fd, PFN_vkGetSemaphoreFdKHR get_semaphore_fd)
    : ready { std::make_shared<VulkanFdSemaphore>(device, get_semaphore_fd) }
    , device_ { device }
    , get_memory_fd_ { get_memory_fd }
    , get_semaphore_fd_ { get_semaphore_fd }
    , extent_ { width, height }
{
    try {
        VkExternalMemoryImageCreateInfo external {};
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo image {};
        image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image.pNext = &external;
        image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = { width, height, 1 };
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage = usage;
        check(vkCreateImage(device_, &image, nullptr, &image_),
            "create external program image");
        VkMemoryRequirements requirements;
        vkGetImageMemoryRequirements(device_, image_, &requirements);
        VkPhysicalDeviceMemoryProperties properties;
        vkGetPhysicalDeviceMemoryProperties(physical, &properties);
        std::uint32_t type = 0;
        while (type < properties.memoryTypeCount &&
               (!(requirements.memoryTypeBits & (1U << type)) ||
                   !(properties.memoryTypes[type].propertyFlags &
                       VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)))
            ++type;
        if (type == properties.memoryTypeCount)
            throw std::runtime_error {
                "external program image has no device-local memory"
            };
        VkExportMemoryAllocateInfo exported {};
        exported.sType = VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO;
        exported.handleTypes = external.handleTypes;
        VkMemoryDedicatedAllocateInfo dedicated {};
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.pNext = &exported;
        dedicated.image = image_;
        VkMemoryAllocateInfo memory {};
        memory.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        memory.pNext = &dedicated;
        memory.allocationSize = size_ = requirements.size;
        memory.memoryTypeIndex = type;
        check(vkAllocateMemory(device_, &memory, nullptr, &memory_),
            "allocate external program memory");
        check(vkBindImageMemory(device_, image_, memory_, 0),
            "bind external program memory");
    } catch (...) {
        destroy();
        throw;
    }
}
void VulkanFdProgramAllocation::destroy()
{
    if (image_)
        vkDestroyImage(device_, image_, nullptr);
    if (memory_)
        vkFreeMemory(device_, memory_, nullptr);
}
VulkanFdProgramAllocation::~VulkanFdProgramAllocation() { destroy(); }
int VulkanFdProgramAllocation::export_fd() const
{
    VkMemoryGetFdInfoKHR info {};
    info.sType = VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR;
    info.memory = memory_;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    int fd;
    check(get_memory_fd_(device_, &info, &fd), "export program image memory");
    return fd;
}
void VulkanFdProgramAllocation::prepare_publication()
{
    // Each command slot owns its wait through fence retirement. Keep a
    // rotating set of imports so a live wait is never signalled twice.
    if (written.use_count() == 1)
        return;
    for (auto& semaphore : pending_waits_) {
        if (semaphore.use_count() == 1) {
            written.swap(semaphore);
            return;
        }
    }
    if (written)
        pending_waits_.push_back(std::move(written));
    written = std::make_shared<VulkanFdSemaphore>(device_, get_semaphore_fd_);
}
void VulkanFdProgramAllocation::encode(VkCommandBuffer command,
    VkImage canonical, std::uint32_t queue_family, bool inverted_vertical,
    bool publishing) const
{
    if (!publishing && initial_color) {
        // GL initializes color. Vulkan still has to hand off image ownership.
        VkImageMemoryBarrier barrier {};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.image = image_;
        barrier.subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
        barrier.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
        if (released) {
            barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
            barrier.dstQueueFamilyIndex = queue_family;
            vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
            barrier.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        }
        barrier.srcQueueFamilyIndex = queue_family;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_EXTERNAL;
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
            VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &barrier);
        return;
    }
    encode_program_transfer(command, canonical, image_, extent_, queue_family,
        VK_QUEUE_FAMILY_EXTERNAL, released, inverted_vertical, publishing);
}
std::shared_ptr<GlesProgramTarget> make_fd_program_target(
    std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
    GlesProgramTarget::DeviceIdentity device,
    std::shared_ptr<VulkanFdProgramAllocation> allocation,
    VulkanFdProgramOwner& publisher, bool inverted)
{
    return std::make_shared<SharedTarget>(std::move(owner), std::move(surface),
        device, std::move(allocation), publisher, inverted);
}
}
