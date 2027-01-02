// SPDX-License-Identifier: GPL-3.0-or-later

#include "vulkan_image_allocation.hpp"

namespace ilemu {

VulkanImageAllocation::~VulkanImageAllocation()
{
    if (sampler_ != VK_NULL_HANDLE)
        vkDestroySampler(device_, sampler_, nullptr);
    if (view_ != VK_NULL_HANDLE)
        vkDestroyImageView(device_, view_, nullptr);
    if (allocator_ != nullptr)
        vmaDestroyImage(allocator_, image_, allocation_);
}

} // namespace ilemu
