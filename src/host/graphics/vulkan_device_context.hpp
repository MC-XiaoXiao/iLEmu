// SPDX-License-Identifier: MPL-2.0

#pragma once
#include "graphics/host_graphics.hpp"
#include "vulkan_memory_allocator.hpp"
#include <map>
namespace ilemu {
struct VulkanSurfaceImage {
    std::shared_ptr<HostSurface> surface;
    VkImage image { };
    VkImageView view { };
    VkImageLayout layout { };
    bool written { };
};
using VulkanSurfaceBatch = std::map<HostSurfaceKey, VulkanSurfaceImage>;
class VulkanSurfaceAccess {
public:
    // The callback executes with GLES recording excluded. On success it has
    // completed submission and restored all images to COLOR_ATTACHMENT_OPTIMAL.
    virtual void with_images(
        VulkanSurfaceBatch&, const std::function<void()>&) = 0;
    virtual void present_image(const std::shared_ptr<HostSurface>&) = 0;

protected:
    ~VulkanSurfaceAccess() = default;
};
struct VulkanDeviceContext {
    VkInstance instance { };
    VkPhysicalDevice physical { };
    VkDevice device { };
    VmaAllocator allocator { };
    VkQueue queue { };
    uint32_t family { };
    VkQueueFlags flags { };
    VkPhysicalDeviceFeatures features { };
    std::mutex queue_mutex;
    // Also protects detachment when the renderer was created as a unique_ptr.
    std::mutex surface_mutex;
    VulkanSurfaceAccess* surfaces { };
    ~VulkanDeviceContext()
    {
        if (allocator)
            vmaDestroyAllocator(allocator);
        if (device)
            vkDestroyDevice(device, nullptr);
        if (instance)
            vkDestroyInstance(instance, nullptr);
    }
};
std::shared_ptr<HostMetalDevice> make_vulkan_metal_backend(
    std::shared_ptr<VulkanDeviceContext>, std::shared_ptr<HostGraphicsDevice>);
}
