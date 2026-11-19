// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#pragma once

#include "foundation/guest_copy_window.hpp"
#include "kernel/darwin_kqueue_abi.hpp"
#include <array>
#include <cassert>
#include <cstdint>
#include <optional>
#include <vector>

namespace ilemu {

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
        return qos() ? 72U : wide() ? 48U : 20U;
    }
    std::optional<KeventValue> read(
        AddressSpace& memory, std::uint32_t address) const
    {
        return read(GuestCopyWindow { memory }, address);
    }
    std::optional<KeventValue> read(
        const GuestCopyWindow& window, std::uint32_t address) const
    {
        std::array<std::byte, 72> bytes { };
        const auto record = std::span { bytes }.first(size());
        if (!window.read(address, record))
            return std::nullopt;
        return decode(record);
    }
    bool write(AddressSpace& memory, std::uint32_t address,
        const KeventValue& value) const
    {
        return write(GuestCopyWindow { memory }, address, value);
    }
    bool write(const GuestCopyWindow& window, std::uint32_t address,
        const KeventValue& value) const
    {
        std::array<std::byte, 72> bytes { };
        const auto record = std::span { bytes }.first(size());
        encode(record, value);
        return window.write(address, record);
    }
    std::optional<std::vector<KeventValue>> read_array(AddressSpace& memory,
        std::uint32_t address, std::uint32_t count) const
    {
        std::vector<std::byte> bytes(static_cast<std::size_t>(count) * size());
        if (!GuestCopyWindow { memory }.read(address, bytes))
            return std::nullopt;
        std::vector<KeventValue> values;
        values.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i)
            values.push_back(decode(std::span { bytes }.subspan(
                static_cast<std::size_t>(i) * size(), size())));
        return values;
    }
    bool write_array(AddressSpace& memory, std::uint32_t address,
        std::span<const KeventValue> values) const
    {
        std::vector<std::byte> bytes(values.size() * size());
        for (std::size_t i = 0; i < values.size(); ++i)
            encode(std::span { bytes }.subspan(i * size(), size()), values[i]);
        return GuestCopyWindow { memory }.write(address, bytes);
    }

private:
    template <typename T>
    static T load(std::span<const std::byte> bytes, std::size_t offset)
    {
        assert(offset + sizeof(T) <= bytes.size());
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < sizeof(T); ++i)
            value |= std::to_integer<std::uint64_t>(bytes[offset + i]) << (i * 8U);
        return static_cast<T>(value);
    }
    template <typename T>
    static void store(std::span<std::byte> bytes, std::size_t offset, T value)
    {
        assert(offset + sizeof(T) <= bytes.size());
        for (std::size_t i = 0; i < sizeof(T); ++i)
            bytes[offset + i] = static_cast<std::byte>(value >> (i * 8U));
    }
    KeventValue decode(std::span<const std::byte> bytes) const
    {
        assert(bytes.size() == size());
        KeventValue value;
        value.ident = wide() ? load<std::uint64_t>(bytes, 0U)
                             : load<std::uint32_t>(bytes, 0U);
        value.filter = static_cast<std::int16_t>(
            load<std::uint16_t>(bytes, filter_offset()));
        value.flags = load<std::uint16_t>(bytes, filter_offset() + 2U);
        value.filter_flags = load<std::uint32_t>(bytes, flags_offset());
        value.data = wide()
            ? static_cast<std::int64_t>(load<std::uint64_t>(bytes, data_offset()))
            : static_cast<std::int32_t>(load<std::uint32_t>(bytes, data_offset()));
        value.user_data = wide() ? load<std::uint64_t>(bytes, user_offset())
                                 : load<std::uint32_t>(bytes, user_offset());
        if (qos())
            value.qos = load<std::uint32_t>(bytes, 12U);
        for (std::uint32_t i = 0; i < extension_count(); ++i)
            value.extension[i] =
                load<std::uint64_t>(bytes, extension_offset() + i * 8U);
        return value;
    }
    void encode(std::span<std::byte> bytes, const KeventValue& value) const
    {
        assert(bytes.size() == size());
        if (wide()) {
            store(bytes, 0U, value.ident);
            store(bytes, data_offset(), static_cast<std::uint64_t>(value.data));
            store(bytes, user_offset(), value.user_data);
        } else {
            store(bytes, 0U, static_cast<std::uint32_t>(value.ident));
            store(bytes, data_offset(), static_cast<std::uint32_t>(value.data));
            store(bytes, user_offset(), static_cast<std::uint32_t>(value.user_data));
        }
        store(bytes, filter_offset(), static_cast<std::uint16_t>(value.filter));
        store(bytes, filter_offset() + 2U, value.flags);
        store(bytes, flags_offset(), value.filter_flags);
        for (std::uint32_t i = 0; i < extension_count(); ++i)
            store(bytes, extension_offset() + i * 8U, value.extension[i]);
        // kern_event.c: kevent_copyout exports the complete ABI record.
        if (qos()) {
            store(bytes, 12U, value.qos);
            store(bytes, 28U, std::uint32_t { 0U });
            store(bytes, 56U, std::uint64_t { 0U });
            store(bytes, 64U, std::uint64_t { 0U });
        }
    }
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
    constexpr std::uint32_t extension_count() const { return wide() ? 2U : 0U; }
    Format format_;
};

} // namespace ilemu
