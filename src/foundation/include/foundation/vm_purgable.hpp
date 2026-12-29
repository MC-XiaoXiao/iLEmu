// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#pragma once

#include <cstdint>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

namespace ilemu {
struct GuestPageBacking;

namespace vm_purgable {
    inline constexpr std::uint32_t set_state = 0;
    inline constexpr std::uint32_t get_state = 1;
    inline constexpr std::uint32_t purge_all = 2;
    inline constexpr std::uint32_t nonvolatile = 0;
    inline constexpr std::uint32_t volatile_memory = 1;
    inline constexpr std::uint32_t empty = 2;
    inline constexpr std::uint32_t denied = 3;

    // Darwin 13 state, ordering, behavior, group, debugging and aging bits.
    inline constexpr std::uint32_t state_mask = 0x3;
    inline constexpr std::uint32_t debug_empty = 0x1000;
    inline constexpr std::uint32_t argument_mask = 0x1'3773;
}

class VmPurgableObject {
public:
    static std::uint64_t discard_epoch() noexcept
    {
        return discard_epoch_.load(std::memory_order_acquire);
    }
    void track_page(const std::shared_ptr<GuestPageBacking>& page);
    [[nodiscard]] std::optional<std::uint32_t> control(
        std::uint32_t command, std::uint32_t argument);
    void purge_if_volatile();

private:
    [[nodiscard]] bool discard_contents_locked();
    [[nodiscard]] std::optional<bool> refilled_since_discard_locked() const;

    std::mutex mutex_;
    std::map<std::weak_ptr<GuestPageBacking>, std::uint64_t, std::owner_less<>> pages_;
    std::uint32_t state_ { vm_purgable::nonvolatile };
    bool discard_when_volatile_ { };
    inline static std::atomic<std::uint64_t> discard_epoch_ { 1 };
};
} // namespace ilemu
