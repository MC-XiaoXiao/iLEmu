/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once
#include "fd_program_target.hpp"
#include <optional>
#include <vector>
#include <vulkan/vulkan.h>
namespace ilemu {
[[nodiscard]] std::optional<GlesProgramTarget::DeviceIdentity>
configure_fd_program_target(VkPhysicalDevice physical,
    std::uint32_t instance_version, std::vector<const char*>& extensions);
class VulkanFdSemaphore final {
public:
    VulkanFdSemaphore(VkDevice device, PFN_vkGetSemaphoreFdKHR get_fd);
    ~VulkanFdSemaphore();
    VulkanFdSemaphore(const VulkanFdSemaphore&) = delete;
    VulkanFdSemaphore& operator=(const VulkanFdSemaphore&) = delete;
    [[nodiscard]] VkSemaphore handle() const { return semaphore_; }
    [[nodiscard]] int export_fd() const;

private:
    VkDevice device_;
    PFN_vkGetSemaphoreFdKHR get_fd_;
    VkSemaphore semaphore_ { };
};
class VulkanFdProgramAllocation final {
public:
    VulkanFdProgramAllocation(VkPhysicalDevice physical, VkDevice device,
        std::uint32_t width, std::uint32_t height,
        PFN_vkGetMemoryFdKHR get_memory_fd, PFN_vkGetSemaphoreFdKHR get_semaphore_fd);
    ~VulkanFdProgramAllocation();
    VulkanFdProgramAllocation(const VulkanFdProgramAllocation&) = delete;
    VulkanFdProgramAllocation& operator=(
        const VulkanFdProgramAllocation&) = delete;
    [[nodiscard]] std::uint64_t size() const { return size_; }
    [[nodiscard]] int export_fd() const;
    void prepare_publication();
    std::shared_ptr<VulkanFdSemaphore> ready, written;
    std::optional<std::uint32_t> initial_color;
    bool released {};
    void encode(VkCommandBuffer command, VkImage canonical,
        std::uint32_t queue_family, bool inverted_vertical,
        bool publishing) const;

private:
    void destroy();
    VkDevice device_;
    PFN_vkGetMemoryFdKHR get_memory_fd_;
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd_;
    std::vector<std::shared_ptr<VulkanFdSemaphore>> pending_waits_;
    VkImage image_ { };
    VkDeviceMemory memory_ { };
    VkDeviceSize size_ { };
    VkExtent2D extent_;
};
struct VulkanFdProgramPublication {
    std::shared_ptr<VulkanFdSemaphore> ready;
    std::uint64_t incarnation {}, revision {}, generation {};
};
// The target retains the owning renderer. Resolve the destination at
// publication time so a discarded GL allocation never pins the old surface.
class VulkanFdProgramOwner {
public:
    virtual ~VulkanFdProgramOwner() = default;
    virtual VulkanFdProgramPublication publish_program_target(HostSurface&,
        std::shared_ptr<VulkanFdProgramAllocation>, std::shared_ptr<VulkanFdSemaphore>, bool) = 0;
    virtual bool publication_current(const HostSurface&, const VulkanFdProgramPublication&) = 0;
    virtual std::optional<std::uint32_t> program_clear_color(const HostSurface&) = 0;
};

[[nodiscard]] std::shared_ptr<GlesProgramTarget> make_fd_program_target(
    std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
    GlesProgramTarget::DeviceIdentity device,
    std::shared_ptr<VulkanFdProgramAllocation> allocation,
    VulkanFdProgramOwner& publisher, bool inverted);
}
