/* SPDX-License-Identifier: MPL-2.0 */
#include "vulkan_fd_program_target.hpp"
#include "vulkan_program_transfer.hpp"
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
    std::atomic<std::uint64_t> next_allocation_id { 1U };
    class SharedTarget final : public FdProgramTarget {
    public:
        SharedTarget(std::shared_ptr<GlesRenderer> owner,
            std::shared_ptr<HostSurface> surface, DeviceIdentity device,
            std::shared_ptr<VulkanFdProgramAllocation> allocation,
            std::function<void()> publish)
            : FdProgramTarget { std::move(owner), std::move(surface), device }
            , allocation_ { std::move(allocation) }
            , publish_ { std::move(publish) }
        {
        }
        std::uint64_t allocation_id() const override
        {
            return allocation_->id();
        }
        std::shared_ptr<const std::atomic<bool>> allocation_alive() const override
        {
            return allocation_->alive_flag();
        }
        std::uint64_t allocation_size() const override
        {
            return allocation_->size();
        }
        int export_memory_fd() const override
        {
            return allocation_->export_fd();
        }
        int export_vk_to_gl_semaphore_fd() const override
        {
            return allocation_->export_vk_to_gl_fd();
        }
        int export_gl_to_vk_semaphore_fd() const override
        {
            return allocation_->export_gl_to_vk_fd();
        }
        void publish_ready() override { publish_(); }
        void complete_release() override
        {
            allocation_->arm_gl_to_vk();
            allocation_->set_reusable(true);
        }

    private:
        std::shared_ptr<VulkanFdProgramAllocation> allocation_;
        std::function<void()> publish_;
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
    VkPhysicalDeviceIDProperties id {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES
    };
    VkPhysicalDeviceProperties2 properties {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2
    };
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
    VkPhysicalDeviceExternalImageFormatInfo external {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO
    };
    external.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkPhysicalDeviceImageFormatInfo2 image {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_FORMAT_INFO_2
    };
    image.pNext = &external;
    image.format = VK_FORMAT_R8G8B8A8_UNORM;
    image.type = VK_IMAGE_TYPE_2D;
    image.tiling = VK_IMAGE_TILING_OPTIMAL;
    image.usage = usage;
    image.flags = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkExternalImageFormatProperties exported {
        VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES
    };
    VkImageFormatProperties2 format {
        VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2
    };
    format.pNext = &exported;
    const auto result =
        vkGetPhysicalDeviceImageFormatProperties2(physical, &image, &format);
    if (result == VK_ERROR_FORMAT_NOT_SUPPORTED)
        return std::nullopt;
    check(result, "query external target format");
    if (!(exported.externalMemoryProperties.externalMemoryFeatures &
            VK_EXTERNAL_MEMORY_FEATURE_EXPORTABLE_BIT))
        return std::nullopt;
    VkPhysicalDeviceExternalSemaphoreInfo semaphore {
        VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_SEMAPHORE_INFO
    };
    semaphore.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkExternalSemaphoreProperties sync {
        VK_STRUCTURE_TYPE_EXTERNAL_SEMAPHORE_PROPERTIES
    };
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
VulkanFdSemaphore::VulkanFdSemaphore(
    VkDevice device, PFN_vkGetSemaphoreFdKHR get_fd)
    : device_ { device }
    , get_fd_ { get_fd ? get_fd
                       : reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
                             vkGetDeviceProcAddr(device_, "vkGetSemaphoreFdKHR")) }
{
    VkExportSemaphoreCreateInfo external {
        VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO
    };
    external.handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    VkSemaphoreCreateInfo info { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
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
    VkSemaphoreGetFdInfoKHR info {
        VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR
    };
    info.semaphore = semaphore_;
    info.handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_OPAQUE_FD_BIT;
    int fd;
    check(get_fd_(device_, &info, &fd), "export program semaphore");
    return fd;
}
VulkanFdProgramAllocation::VulkanFdProgramAllocation(VkPhysicalDevice physical,
    VkDevice device, std::uint32_t width, std::uint32_t height,
    PFN_vkGetMemoryFdKHR get_memory_fd,
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd)
    : id_ { next_allocation_id.fetch_add(1U, std::memory_order_relaxed) }
    , alive_ { std::make_shared<std::atomic<bool>>(true) }
    , device_ { device }
    , get_fd_ { get_memory_fd ? get_memory_fd
                              : reinterpret_cast<PFN_vkGetMemoryFdKHR>(
                                    vkGetDeviceProcAddr(device_, "vkGetMemoryFdKHR")) }
    , extent_ { width, height }
    , vk_to_gl_ { device_, get_semaphore_fd }
    , gl_to_vk_ { device_, get_semaphore_fd }
{
    try {
        VkExternalMemoryImageCreateInfo external {
            VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO
        };
        external.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
        VkImageCreateInfo image { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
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
        VkExportMemoryAllocateInfo exported {
            VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO
        };
        exported.handleTypes = external.handleTypes;
        VkMemoryDedicatedAllocateInfo dedicated {
            VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO
        };
        dedicated.pNext = &exported;
        dedicated.image = image_;
        VkMemoryAllocateInfo memory { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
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
    if (alive_)
        alive_->store(false, std::memory_order_relaxed);
    if (image_)
        vkDestroyImage(device_, image_, nullptr);
    if (memory_)
        vkFreeMemory(device_, memory_, nullptr);
}
VulkanFdProgramAllocation::~VulkanFdProgramAllocation() { destroy(); }
int VulkanFdProgramAllocation::export_fd() const
{
    VkMemoryGetFdInfoKHR info { VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR };
    info.memory = memory_;
    info.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    int fd;
    check(get_fd_(device_, &info, &fd), "export program image memory");
    return fd;
}
void VulkanFdProgramAllocation::encode(VkCommandBuffer command,
    VkImage canonical, std::uint32_t queue_family, bool inverted_vertical,
    bool publishing)
{
    encode_program_transfer(command, canonical, image_, extent_, queue_family,
        VK_QUEUE_FAMILY_EXTERNAL, exported_once_, inverted_vertical, publishing);
    exported_once_ = true;
}
VulkanFdProgramAllocationPool::VulkanFdProgramAllocationPool(VkDevice device)
    : device_ { device }
    , get_memory_fd_ { reinterpret_cast<PFN_vkGetMemoryFdKHR>(
          vkGetDeviceProcAddr(device_, "vkGetMemoryFdKHR")) }
    , get_semaphore_fd_ { reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(
          vkGetDeviceProcAddr(device_, "vkGetSemaphoreFdKHR")) }
{
}
VulkanFdProgramAllocationPool::~VulkanFdProgramAllocationPool() { shutdown(); }
std::shared_ptr<VulkanFdProgramAllocation>
VulkanFdProgramAllocationPool::acquire(VkPhysicalDevice physical,
    std::uint32_t width, std::uint32_t height)
{
    std::unique_ptr<VulkanFdProgramAllocation> owned;
    {
        std::lock_guard lock { mutex_ };
        if (alive_) {
            for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
                const auto extent = (*it)->extent();
                if (extent.width == width && extent.height == height) {
                    owned = std::move(*it);
                    pooled_bytes_ -= owned->size();
                    entries_.erase(std::next(it).base());
                    break;
                }
            }
        }
    }
    if (owned) {
        owned->set_reusable(false);
    } else {
        owned = std::make_unique<VulkanFdProgramAllocation>(
            physical, device_, width, height, get_memory_fd_, get_semaphore_fd_);
    }
    auto pool = shared_from_this();
    return std::shared_ptr<VulkanFdProgramAllocation> {
        owned.release(),
        [pool = std::move(pool)](VulkanFdProgramAllocation* raw) {
            if (!raw)
                return;
            pool->recycle(std::unique_ptr<VulkanFdProgramAllocation> { raw });
        }
    };
}
void VulkanFdProgramAllocationPool::recycle(
    std::unique_ptr<VulkanFdProgramAllocation> allocation)
{
    std::lock_guard lock { mutex_ };
    if (!alive_ || !allocation->reusable() || allocation->size() > max_bytes)
        return;
    while (entries_.size() >= max_entries ||
           pooled_bytes_ + allocation->size() > max_bytes) {
        if (entries_.empty())
            return;
        pooled_bytes_ -= entries_.front()->size();
        entries_.erase(entries_.begin());
    }
    pooled_bytes_ += allocation->size();
    entries_.push_back(std::move(allocation));
}
void VulkanFdProgramAllocationPool::shutdown()
{
    std::vector<std::unique_ptr<VulkanFdProgramAllocation>> doomed;
    {
        std::lock_guard lock { mutex_ };
        alive_ = false;
        pooled_bytes_ = 0;
        doomed.swap(entries_);
    }
}
std::shared_ptr<GlesProgramTarget> make_fd_program_target(
    std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
    GlesProgramTarget::DeviceIdentity device,
    std::shared_ptr<VulkanFdProgramAllocation> allocation,
    std::function<void()> publish)
{
    return std::make_shared<SharedTarget>(std::move(owner), std::move(surface),
        device, std::move(allocation), std::move(publish));
}
}
