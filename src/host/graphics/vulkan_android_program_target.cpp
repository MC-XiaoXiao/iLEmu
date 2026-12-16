// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "vulkan_android_program_target.hpp"
#include "graphics/gles_renderer.hpp"
#include "program_target_fence.hpp"
#include "vulkan_program_transfer.hpp"
#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <utility>

namespace ilemu {
namespace {
    void check(VkResult result, const char* operation)
    {
        if (result != VK_SUCCESS)
            throw std::runtime_error { operation };
    }
    class SharedTarget final : public AndroidProgramTarget {
    public:
        SharedTarget(std::shared_ptr<GlesRenderer> owner,
            std::shared_ptr<HostSurface> surface,
            std::shared_ptr<VulkanProgramTargetAllocation> allocation, ProgramTargetFence& ready,
            std::function<int(int)> publish)
            : AndroidProgramTarget { std::move(owner), std::move(surface) }
            , allocation_ { std::move(allocation) }
            , ready_ { ready.take() }
            , publish_ { std::move(publish) }
        {
        }
        AHardwareBuffer* buffer() const override
        {
            return allocation_->buffer();
        }
        int take_ready_fd() override { return ready_.take(); }
        void retain_import(std::shared_ptr<void> image) override
        {
            allocation_->retain_import(std::move(image));
        }
        bool publish(int fd) override
        {
            invalidate_publication();
            ready_.publish(fd, publish_);
            return true;
        }

    private:
        std::shared_ptr<VulkanProgramTargetAllocation> allocation_;
        ProgramTargetFence ready_;
        std::function<int(int)> publish_;
    };
}

bool configure_android_program_target(VkPhysicalDevice physical,
    std::uint32_t instance_version, std::vector<const char*>& extensions)
{
    VkPhysicalDeviceProperties properties;
    vkGetPhysicalDeviceProperties(physical, &properties);
    if (std::min(instance_version, properties.apiVersion) < VK_API_VERSION_1_1)
        return false;
    std::uint32_t count { };
    check(vkEnumerateDeviceExtensionProperties(
              physical, nullptr, &count, nullptr),
        "enumerate program-input extensions");
    std::vector<VkExtensionProperties> available(count);
    check(vkEnumerateDeviceExtensionProperties(
              physical, nullptr, &count, available.data()),
        "enumerate program-input extensions");
    const char* required[] {
        VK_ANDROID_EXTERNAL_MEMORY_ANDROID_HARDWARE_BUFFER_EXTENSION_NAME,
        VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
        VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME
    };
    for (const auto* name : required)
        if (std::ranges::none_of(available, [name](const auto& extension) {
                return std::strcmp(name, extension.extensionName) == 0;
            }))
            return false;
    VkPhysicalDeviceExternalSemaphoreInfo info { };
    info.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO;
    info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
    VkExternalSemaphoreProperties semaphore { };
    semaphore.sType = VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES;
    vkGetPhysicalDeviceExternalSemaphoreProperties(physical, &info, &semaphore);
    constexpr auto required_features =
        VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT |
        VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
    if ((semaphore.externalSemaphoreFeatures & required_features) !=
        required_features)
        return false;
    VkFormatProperties source, destination;
    vkGetPhysicalDeviceFormatProperties(
        physical, VK_FORMAT_B8G8R8A8_UNORM, &source);
    vkGetPhysicalDeviceFormatProperties(
        physical, VK_FORMAT_R8G8B8A8_UNORM, &destination);
    constexpr auto blit_features =
        VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
    if ((source.optimalTilingFeatures & blit_features) != blit_features ||
        (destination.optimalTilingFeatures & blit_features) != blit_features)
        return false;
    extensions.insert(
        extensions.end(), std::begin(required), std::end(required));
    return true;
}

VulkanProgramTargetAllocation::VulkanProgramTargetAllocation(
    VkPhysicalDevice physical, VkDevice device, std::uint32_t width,
    std::uint32_t height)
    : device_ { device }
    , width_ { width }
    , height_ { height }
{
    try {
        AHardwareBuffer_Desc description { };
        description.width = width;
        description.height = height;
        description.layers = 1;
        description.format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM;
        description.usage = AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT |
                            AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE;
        if (AHardwareBuffer_allocate(&description, &buffer_) != 0)
            throw std::runtime_error { "allocate shader input buffer" };
        VkExternalMemoryImageCreateInfo external { };
        external.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        external.handleTypes =
            VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
        VkImageCreateInfo image { };
        image.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        image.pNext = &external;
        image.imageType = VK_IMAGE_TYPE_2D;
        image.format = VK_FORMAT_R8G8B8A8_UNORM;
        image.extent = { width, height, 1 };
        image.mipLevels = image.arrayLayers = 1;
        image.samples = VK_SAMPLE_COUNT_1_BIT;
        image.tiling = VK_IMAGE_TILING_OPTIMAL;
        image.usage =
            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        image.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        check(vkCreateImage(device_, &image, nullptr, &image_),
            "create shader input image");
        const auto get_properties =
            reinterpret_cast<PFN_vkGetAndroidHardwareBufferPropertiesANDROID>(
                vkGetDeviceProcAddr(
                    device_, "vkGetAndroidHardwareBufferPropertiesANDROID"));
        VkAndroidHardwareBufferFormatPropertiesANDROID format { };
        format.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_FORMAT_PROPERTIES_ANDROID;
        VkAndroidHardwareBufferPropertiesANDROID properties { };
        properties.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
        properties.pNext = &format;
        if (!get_properties)
            throw std::runtime_error { "missing AHB property query" };
        check(get_properties(device_, buffer_, &properties),
            "query shader input buffer");
        constexpr auto blit_features =
            VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
        if (format.format != image.format ||
            (format.formatFeatures & blit_features) != blit_features)
            throw std::runtime_error {
                "shader input buffer cannot receive image blits"
            };
        VkPhysicalDeviceMemoryProperties types;
        vkGetPhysicalDeviceMemoryProperties(physical, &types);
        std::uint32_t type = 0;
        while (type < types.memoryTypeCount &&
               !(properties.memoryTypeBits & (1U << type)))
            ++type;
        VkImportAndroidHardwareBufferInfoANDROID imported { };
        imported.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
        imported.buffer = buffer_;
        VkMemoryDedicatedAllocateInfo dedicated { };
        dedicated.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        dedicated.pNext = &imported;
        dedicated.image = image_;
        VkMemoryAllocateInfo allocation { };
        allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        allocation.pNext = &dedicated;
        allocation.allocationSize = properties.allocationSize;
        allocation.memoryTypeIndex = type;
        check(vkAllocateMemory(device_, &allocation, nullptr, &memory_),
            "import shader input memory");
        check(vkBindImageMemory(device_, image_, memory_, 0),
            "bind shader input memory");
    } catch (...) {
        destroy();
        throw;
    }
}

void VulkanProgramTargetAllocation::destroy()
{
    if (image_)
        vkDestroyImage(device_, image_, nullptr);
    if (memory_)
        vkFreeMemory(device_, memory_, nullptr);
    if (buffer_)
        AHardwareBuffer_release(buffer_);
}
VulkanProgramTargetAllocation::~VulkanProgramTargetAllocation() { destroy(); }

void VulkanProgramTargetAllocation::encode(VkCommandBuffer command,
    VkImage source, std::uint32_t queue_family, bool inverted_vertical) const
{
    transfer(command, source, queue_family, inverted_vertical, false);
}

void VulkanProgramTargetAllocation::encode_publish(VkCommandBuffer command,
    VkImage destination, std::uint32_t queue_family,
    bool inverted_vertical) const
{
    transfer(command, destination, queue_family, inverted_vertical, true);
}

void VulkanProgramTargetAllocation::transfer(VkCommandBuffer command,
    VkImage canonical, std::uint32_t queue_family, bool inverted_vertical,
    bool publishing) const
{
    encode_program_transfer(command, canonical, image_, { width_, height_ },
        queue_family, VK_QUEUE_FAMILY_FOREIGN_EXT, true, inverted_vertical,
        publishing);
}

std::shared_ptr<GlesProgramTarget> make_android_program_target(
    std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
    std::shared_ptr<VulkanProgramTargetAllocation> allocation, int ready_fd,
    std::function<int(int)> publish)
{
    // Keep ownership through allocation. A fresh EGL-first AHB has no
    // producer dependency, represented by the valid -1 fence.
    ProgramTargetFence ready { ready_fd };
    return std::make_shared<SharedTarget>(std::move(owner),
        std::move(surface), std::move(allocation), ready, std::move(publish));
}
}
