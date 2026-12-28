// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "foundation/address_space.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <type_traits>

namespace ilemu {

class AddressSpace64;

struct KeventValue {
    std::uint64_t ident { };
    std::int16_t filter { };
    std::uint16_t flags { };
    std::uint32_t filter_flags { };
    std::int64_t data { };
    std::uint64_t user_data { };
    std::array<std::uint64_t, 2> extension { };
    std::uint32_t qos { };
};

// Event formats share knote state and readiness. XNU 3248's kevent_qos_s
// changes offsets as well as size; it is not a kevent64_s with a suffix.
class KeventWireFormat {
public:
    using Format = darwin::kqueue::WireFormat;
    explicit constexpr KeventWireFormat(Format format)
        : format_ { format }
    {
    }
    explicit constexpr KeventWireFormat(bool extended)
        : KeventWireFormat(extended ? Format::Extended64 : Format::Legacy32)
    {
    }

    constexpr std::uint32_t size() const
    {
        return qos() ? 72U : format_ == Format::Extended64 ? 48U : wide() ? 32U : 20U;
    }
    template <typename Memory, typename Address>
    std::optional<KeventValue> read(
        const Memory& memory, Address address) const
    {
        KeventValue value;
        if constexpr (std::is_same_v<Memory, AddressSpace64> && native_layout) {
            if (format_ == Format::Legacy64 || format_ == Format::Extended64) {
                auto bytes = std::as_writable_bytes(std::span { &value, 1 }).first(size());
                if (!memory.copy_out(address, bytes))
                    return std::nullopt;
                return value;
            }
        }
        if (!memory.accessible(address, size(), MemoryPermission::Read))
            return std::nullopt;
        // Permission preflight cannot guarantee a later page-in succeeds.
        const auto word = [&](Address at) -> std::optional<std::uint64_t> {
            if (wide())
                return memory.read64(at);
            return memory.read32(at);
        };
        const auto ident = word(address);
        const auto filter = memory.read16(address + filter_offset());
        const auto flags = memory.read16(address + filter_offset() + 2U);
        const auto filter_flags = memory.read32(address + flags_offset());
        const auto data = word(address + data_offset());
        const auto user = word(address + user_offset());
        if (!ident || !filter || !flags || !filter_flags || !data || !user)
            return std::nullopt;
        value.ident = *ident;
        value.filter = static_cast<std::int16_t>(*filter);
        value.flags = *flags;
        value.filter_flags = *filter_flags;
        value.data = wide() ? static_cast<std::int64_t>(*data) : static_cast<std::int32_t>(*data);
        value.user_data = *user;
        if (qos()) {
            const auto quality = memory.read32(address + 12U);
            if (!quality)
                return std::nullopt;
            value.qos = *quality;
        }
        for (std::uint32_t i = 0; i < extension_count(); ++i) {
            const auto extension = memory.read64(address + extension_offset() + i * 8U);
            if (!extension)
                return std::nullopt;
            value.extension[i] = *extension;
        }
        return value;
    }
    template <typename Memory, typename Address>
    bool write(Memory& memory, Address address,
        const KeventValue& value) const
    {
        if constexpr (std::is_same_v<Memory, AddressSpace64> && native_layout) {
            if (format_ == Format::Legacy64 || format_ == Format::Extended64)
                return memory.write(address, std::as_bytes(std::span { &value, 1 }).first(size()));
        }
        if (!memory.accessible(address, size(), MemoryPermission::Write))
            return false;
        if (wide()) {
            if (!memory.write64(address, value.ident) ||
                !memory.write64(address + data_offset(),
                    static_cast<std::uint64_t>(value.data)) ||
                !memory.write64(address + user_offset(), value.user_data))
                return false;
        } else if (!memory.write32(
                       address, static_cast<std::uint32_t>(value.ident)) ||
                   !memory.write32(address + data_offset(),
                       static_cast<std::uint32_t>(value.data)) ||
                   !memory.write32(address + user_offset(),
                       static_cast<std::uint32_t>(value.user_data))) {
            return false;
        }
        for (std::uint32_t i = 0; i < extension_count(); ++i) {
            if (!memory.write64(
                    address + extension_offset() + i * 8U, value.extension[i]))
                return false;
        }
        // Preserve the registered QoS class for workqueue delivery; xflags
        // and the unused extension words remain reserved and zeroed.
        if (qos() && (!memory.write32(address + 12U, value.qos) ||
                         !memory.write32(address + 28U, 0U) ||
                         !memory.write64(address + 56U, 0U) ||
                         !memory.write64(address + 64U, 0U)))
            return false;
        return memory.write16(address + filter_offset(),
                   static_cast<std::uint16_t>(value.filter)) &&
               memory.write16(address + filter_offset() + 2U, value.flags) &&
               memory.write32(address + flags_offset(), value.filter_flags);
    }

private:
    // Darwin 13 LP64 records are exactly the first 32 or 48 bytes. Use
    // one checked transfer per record only when no host padding is exposed.
    static constexpr bool native_layout = std::endian::native == std::endian::little &&
        std::is_trivially_copyable_v<KeventValue> && offsetof(KeventValue, ident) == 0 &&
        offsetof(KeventValue, filter) == 8 && offsetof(KeventValue, flags) == 10 &&
        offsetof(KeventValue, filter_flags) == 12 && offsetof(KeventValue, data) == 16 &&
        offsetof(KeventValue, user_data) == 24 && offsetof(KeventValue, extension) == 32 &&
        offsetof(KeventValue, qos) == 48;
    constexpr bool wide() const { return format_ != Format::Legacy32; }
    constexpr bool qos() const { return format_ == Format::QualityOfService; }
    constexpr std::uint32_t filter_offset() const { return wide() ? 8U : 4U; }
    constexpr std::uint32_t flags_offset() const
    {
        return qos() ? 24U : wide() ? 12U : 8U;
    }
    constexpr std::uint32_t data_offset() const
    {
        return qos() ? 32U : wide() ? 16U : 12U;
    }
    constexpr std::uint32_t user_offset() const
    {
        return qos() ? 16U : wide() ? 24U : 16U;
    }
    constexpr std::uint32_t extension_offset() const
    {
        return qos() ? 40U : 32U;
    }
    constexpr std::uint32_t extension_count() const
    {
        return qos() || format_ == Format::Extended64 ? 2U : 0U;
    }
    Format format_;
};

} // namespace ilemu
