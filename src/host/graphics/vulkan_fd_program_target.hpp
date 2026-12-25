/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "fd_program_target.hpp"
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>
#include <vector>
#include <vulkan/vulkan.h>
namespace ilemu {
[[nodiscard]] std::optional<GlesProgramTarget::DeviceIdentity>
configure_fd_program_target(VkPhysicalDevice physical,
    std::uint32_t instance_version, std::vector<const char*>& extensions);
class VulkanFdSemaphore final {
public:
    explicit VulkanFdSemaphore(
        VkDevice device, PFN_vkGetSemaphoreFdKHR get_fd = nullptr);
    ~VulkanFdSemaphore();
    VulkanFdSemaphore(const VulkanFdSemaphore&) = delete;
    VulkanFdSemaphore& operator=(const VulkanFdSemaphore&) = delete;
    [[nodiscard]] VkSemaphore handle() const { return semaphore_; }
    [[nodiscard]] int export_fd() const;

private:
    VkDevice device_;
    PFN_vkGetSemaphoreFdKHR get_fd_ { };
    VkSemaphore semaphore_ { };
};
class VulkanFdProgramAllocation final {
public:
    VulkanFdProgramAllocation(VkPhysicalDevice physical, VkDevice device,
        std::uint32_t width, std::uint32_t height,
        PFN_vkGetMemoryFdKHR get_memory_fd = nullptr,
        PFN_vkGetSemaphoreFdKHR get_semaphore_fd = nullptr);
    ~VulkanFdProgramAllocation();
    VulkanFdProgramAllocation(const VulkanFdProgramAllocation&) = delete;
    VulkanFdProgramAllocation& operator=(
        const VulkanFdProgramAllocation&) = delete;
    [[nodiscard]] std::uint64_t id() const noexcept { return id_; }
    [[nodiscard]] std::shared_ptr<const std::atomic<bool>> alive_flag() const noexcept
    {
        return alive_;
    }
    [[nodiscard]] VkDevice device() const { return device_; }
    [[nodiscard]] VkExtent2D extent() const { return extent_; }
    [[nodiscard]] std::uint64_t size() const { return size_; }
    [[nodiscard]] int export_fd() const;
    [[nodiscard]] VkSemaphore vk_to_gl_handle() const { return vk_to_gl_.handle(); }
    [[nodiscard]] VkSemaphore gl_to_vk_handle() const { return gl_to_vk_.handle(); }
    [[nodiscard]] int export_vk_to_gl_fd() const { return vk_to_gl_.export_fd(); }
    [[nodiscard]] int export_gl_to_vk_fd() const { return gl_to_vk_.export_fd(); }
    void encode(VkCommandBuffer command, VkImage canonical,
        std::uint32_t queue_family, bool inverted_vertical,
        bool publishing);
    void arm_gl_to_vk() noexcept { gl_to_vk_armed_ = true; }
    [[nodiscard]] bool consume_gl_to_vk_armed() noexcept
    {
        return std::exchange(gl_to_vk_armed_, false);
    }
    void set_reusable(bool reusable) noexcept { reusable_ = reusable; }
    [[nodiscard]] bool reusable() const noexcept { return reusable_; }

private:
    void destroy();
    std::uint64_t id_ { };
    std::shared_ptr<std::atomic<bool>> alive_;
    VkDevice device_;
    PFN_vkGetMemoryFdKHR get_fd_ { };
    VkImage image_ { };
    VkDeviceMemory memory_ { };
    VkDeviceSize size_ { };
    VkExtent2D extent_;
    VulkanFdSemaphore vk_to_gl_;
    VulkanFdSemaphore gl_to_vk_;
    bool exported_once_ { };
    bool gl_to_vk_armed_ { };
    bool reusable_ { };
};
class VulkanFdProgramAllocationPool final
    : public std::enable_shared_from_this<VulkanFdProgramAllocationPool> {
public:
    explicit VulkanFdProgramAllocationPool(VkDevice device);
    ~VulkanFdProgramAllocationPool();
    VulkanFdProgramAllocationPool(const VulkanFdProgramAllocationPool&) = delete;
    VulkanFdProgramAllocationPool& operator=(
        const VulkanFdProgramAllocationPool&) = delete;
    [[nodiscard]] std::shared_ptr<VulkanFdProgramAllocation> acquire(
        VkPhysicalDevice physical, std::uint32_t width, std::uint32_t height);
    void shutdown();

private:
    void recycle(std::unique_ptr<VulkanFdProgramAllocation> allocation);
    static constexpr std::size_t max_entries = 32U;
    static constexpr std::uint64_t max_bytes = 64U * 1024U * 1024U;
    VkDevice device_;
    PFN_vkGetMemoryFdKHR get_memory_fd_ { };
    PFN_vkGetSemaphoreFdKHR get_semaphore_fd_ { };
    std::mutex mutex_;
    bool alive_ { true };
    std::uint64_t pooled_bytes_ { };
    std::vector<std::unique_ptr<VulkanFdProgramAllocation>> entries_;
};
[[nodiscard]] std::shared_ptr<GlesProgramTarget> make_fd_program_target(
    std::shared_ptr<GlesRenderer> owner, std::shared_ptr<HostSurface> surface,
    GlesProgramTarget::DeviceIdentity device,
    std::shared_ptr<VulkanFdProgramAllocation> allocation,
    std::function<void()> publish);
}
