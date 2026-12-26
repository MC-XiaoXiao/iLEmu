/* SPDX-License-Identifier: MPL-2.0 */
#pragma once
#include "egl_program_target.hpp"
#include "fd_program_target.hpp"
#include <GLES2/gl2.h>
#include <atomic>
#include <cstdint>
#include <memory>
#include <optional>
#include <unordered_map>
namespace ilemu {
class EglFdImportCache final {
public:
    struct Entry {
        GLuint texture { };
        GLuint memory { };
        GLuint vk_to_gl_sem { };
        GLuint gl_to_vk_sem { };
        std::shared_ptr<const std::atomic<bool>> alive;
    };

    EglFdImportCache() = default;
    ~EglFdImportCache() = default;
    EglFdImportCache(const EglFdImportCache&) = delete;
    EglFdImportCache& operator=(const EglFdImportCache&) = delete;

    // Must be called with the owning EGL context current.
    [[nodiscard]] const Entry& acquire(const FdProgramTarget& input);
    void prune_dead();
    void clear();
    [[nodiscard]] std::uint64_t texture_delete_generation() const noexcept
    {
        return texture_delete_generation_;
    }

private:
    void destroy_entry(const Entry& entry);
    std::unordered_map<std::uint64_t, Entry> entries_;
    std::uint64_t texture_delete_generation_ { };
};

class EglFdProgramTarget final : public EglProgramTarget {
public:
    [[nodiscard]] static std::optional<GlesProgramTarget::DeviceIdentity>
    supported();
    EglFdProgramTarget(
        EglFdImportCache& cache, std::shared_ptr<GlesProgramTarget> input);
    ~EglFdProgramTarget() override;
    bool publish(DisplayFrame& frame) override;
    bool immutable_storage() const override { return true; }
    std::uint32_t cached_texture() const override { return texture_; }
    bool queue_release() override;

private:
    GLuint texture_ { };
    GLuint vk_to_gl_sem_ { };
    GLuint gl_to_vk_sem_ { };
    bool release_queued_ { };
    bool failed_ { };
    std::shared_ptr<FdProgramTarget> input_;
};
}
