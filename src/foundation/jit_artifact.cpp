// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Store, identify and manage reusable portable and native JIT
// artifacts.

#include "foundation/jit_artifact.hpp"
#include "foundation/jit_native_cache.hpp"
#include "foundation/shared_immutable_code.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <fstream>
#include <functional>
#include <iterator>
#include <limits>
#include <new>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <sys/file.h>
#include <sys/resource.h>
#include <system_error>
#include <thread>
#include <unistd.h>
#include <unordered_set>
#include <utility>

#include <dynarmic/interface/A32/a32.h>
#include <dynarmic/interface/A32/native_code_template.h>

#include "dynarmic_ir_artifact.hpp"
#include "jit_backend_capabilities.hpp"

namespace ilemu {

bool SharedImmutableCodeCache::contains_block(std::uint64_t descriptor) const noexcept
{
    if (!slab)
        return false;
    try {
        Dynarmic::A32::NativeCodeSlab::BlockDescriptor block;
        return slab->find_block(descriptor, slab->generation_snapshot(), block);
    } catch (...) {
        // A failed cache probe must never discard a reusable template.
        return false;
    }
}

namespace {

    constexpr std::array<char, 8> artifact_magic { 'i', 'L', 'J', 'A', 'R', 'T',
        'F', '7' };
    constexpr std::array<char, 8> artifact_hotset_magic_v2 { 'i', 'L', 'J', 'H',
        'O', 'T', 'S', '2' };
    constexpr std::uint32_t artifact_hotset_schema_v2 = 2U;
    constexpr std::array<char, 8> artifact_append_magic_v2 { 'i', 'L', 'J', 'A',
        'P', 'P', 'F', '2' };
    constexpr std::array<char, 8> artifact_append_magic_v3 { 'i', 'L', 'J', 'A',
        'P', 'P', 'F', '3' };
    constexpr std::array<char, 8> artifact_segment_magic { 'i', 'L', 'J', 'S',
        'E', 'G', 'F', '1' };
    constexpr std::array<char, 8> artifact_segment_footer_magic { 'i', 'L', 'J',
        'E', 'N', 'D', 'F', '1' };
    constexpr std::array<char, 8> artifact_index_magic_v1 { 'i', 'L', 'J', 'I',
        'D', 'X', 'F', '1' };
    constexpr std::array<char, 8> artifact_index_magic_v2 { 'i', 'L', 'J', 'I',
        'D', 'X', 'F', '2' };
    constexpr std::array<char, 8> artifact_footer_magic { 'i', 'L', 'J', 'F',
        'O', 'O', 'T', '1' };
    constexpr std::size_t artifact_checksum_bytes = 32U;
    constexpr std::size_t serialized_key_bytes = 132U;
    constexpr std::size_t artifact_hotset_header_bytes =
        artifact_hotset_magic_v2.size() + sizeof(std::uint32_t) +
        artifact_checksum_bytes + sizeof(std::uint32_t);
    constexpr std::size_t artifact_header_bytes =
        artifact_magic.size() + sizeof(std::uint32_t);
    constexpr std::size_t artifact_index_v1_entry_bytes =
        serialized_key_bytes + sizeof(std::uint64_t) * 2U +
        artifact_checksum_bytes;
    constexpr std::size_t artifact_index_v1_header_bytes =
        artifact_index_magic_v1.size() + sizeof(std::uint32_t);
    constexpr std::size_t artifact_index_v2_header_bytes =
        artifact_index_magic_v2.size() + sizeof(std::uint32_t) * 3U;
    constexpr std::size_t artifact_index_image_bytes =
        artifact_checksum_bytes * 2U + sizeof(std::uint32_t);
    constexpr std::size_t artifact_index_profile_bytes = 52U;
    constexpr std::size_t artifact_index_v2_entry_bytes = 72U;
    constexpr std::size_t artifact_segment_header_bytes =
        artifact_segment_magic.size() + sizeof(std::uint64_t) * 3U +
        sizeof(std::uint32_t);
    constexpr std::size_t artifact_segment_footer_bytes =
        artifact_segment_footer_magic.size() + sizeof(std::uint64_t) +
        artifact_checksum_bytes;
    constexpr std::size_t artifact_footer_bytes =
        artifact_footer_magic.size() + sizeof(std::uint64_t) * 2U +
        sizeof(std::uint32_t) + artifact_checksum_bytes;
    constexpr std::uint32_t maximum_artifacts = 1'000'000;
    constexpr std::uint32_t maximum_ir_bytes = 16U * 1024U * 1024U;
    constexpr std::uint32_t maximum_metadata_entries = 1'000'000;
    constexpr std::uint32_t maximum_hotset_entries = 4096;
    constexpr std::size_t maximum_background_prepare_entries = 256U;
    constexpr std::size_t maximum_background_prepared_entries = 256U;
    constexpr std::uintmax_t maximum_persistence_bytes =
        std::uintmax_t { 4U } * 1024U * 1024U * 1024U;
    constexpr std::uint8_t lookup_state_consumed = 1U << 0U;
    constexpr std::uint8_t lookup_state_staged = 1U << 1U;
    constexpr std::uint8_t lookup_state_unused = 1U << 2U;
    constexpr std::uint8_t lookup_state_imported = 1U << 3U;
    std::atomic<std::uint64_t> next_context_id { 1 };

    std::shared_ptr<JitArtifactLookupToken> lookup_token(
        const std::shared_ptr<JitArtifactLookupToken>& receipt)
    {
        // Native imports and find() supply their own storage. Escaping
        // lookups need independent state shared by all copies of the result.
        if (!receipt)
            return std::make_shared<JitArtifactLookupToken>();
        receipt->state.store(0U, std::memory_order_relaxed);
        return receipt;
    }

    bool claim_native_import(const JitArtifactLookup& lookup) noexcept
    {
        if (!lookup.artifact || !lookup.token)
            return false;
        auto state = lookup.token->state.load(std::memory_order_relaxed);
        for (;;) {
            if ((state & lookup_state_imported) != 0U)
                return false;
            if (lookup.token->state.compare_exchange_weak(state,
                    static_cast<std::uint8_t>(state | lookup_state_imported),
                    std::memory_order_acq_rel, std::memory_order_relaxed))
                return true;
        }
    }

    template <typename T, typename Compare>
    [[nodiscard]] bool stable_sort_cancellable(std::vector<T>& values,
        Compare compare, const std::function<bool()>& cancelled)
    {
        if (values.size() < 2U)
            return !cancelled();
        std::vector<T> source = values;
        std::vector<T> output(values.size());
        for (std::size_t width = 1U; width < source.size();) {
            for (std::size_t left = 0U; left < source.size();
                left += width * 2U) {
                if (cancelled())
                    return false;
                const auto middle = std::min(left + width, source.size());
                const auto right = std::min(left + width * 2U, source.size());
                auto first = left;
                auto second = middle;
                auto destination = left;
                while (first < middle || second < right) {
                    if (cancelled())
                        return false;
                    if (first == middle) {
                        output[destination++] = source[second++];
                    } else if (second == right ||
                               !compare(source[second], source[first])) {
                        output[destination++] = source[first++];
                    } else {
                        output[destination++] = source[second++];
                    }
                }
            }
            source.swap(output);
            if (width > source.size() / 2U)
                break;
            width *= 2U;
        }
        values = std::move(source);
        return !cancelled();
    }

    [[nodiscard]] bool artifact_key_shape_valid(
        const JitArtifactKey& key) noexcept
    {
        const auto descriptor_pc =
            static_cast<std::uint32_t>(key.location_descriptor);
        const auto descriptor_thumb =
            ((key.location_descriptor >> 32U) & 1U) != 0U;
        return !key.content_identity.empty() && !key.layout_identity.empty() &&
               key.guest_pc == descriptor_pc && key.thumb == descriptor_thumb &&
               key.host_isa != JitHostIsa::Unknown &&
               key.architecture <= ArmArchitectureVersion::Armv8 &&
               key.cpu_model <= ArmCpuModelKind::AppleCyclone;
    }

    class ArtifactFileLock {
    public:
        enum class Mode { Shared, Exclusive };

        ArtifactFileLock(const ArtifactFileLock&) = delete;
        ArtifactFileLock& operator=(const ArtifactFileLock&) = delete;
        ArtifactFileLock(ArtifactFileLock&& other) noexcept
            : descriptor_ { std::exchange(other.descriptor_, -1) }
        {
        }
        ArtifactFileLock& operator=(ArtifactFileLock&& other) noexcept
        {
            if (this == &other)
                return *this;
            if (descriptor_ >= 0) {
                static_cast<void>(::flock(descriptor_, LOCK_UN));
                static_cast<void>(::close(descriptor_));
            }
            descriptor_ = std::exchange(other.descriptor_, -1);
            return *this;
        }
        ~ArtifactFileLock()
        {
            if (descriptor_ < 0)
                return;
            static_cast<void>(::flock(descriptor_, LOCK_UN));
            static_cast<void>(::close(descriptor_));
        }

        [[nodiscard]] static std::optional<ArtifactFileLock> acquire(
            const std::filesystem::path& persistence_path, Mode mode,
            bool nonblocking = false) noexcept
        {
            try {
                const auto lock_path = std::filesystem::path {
                    persistence_path.string() + ".writer.lock"
                };
                const auto parent = lock_path.parent_path();
                if (!parent.empty()) {
                    std::error_code directory_error;
                    std::filesystem::create_directories(
                        parent, directory_error);
                    if (directory_error)
                        return std::nullopt;
                }
                const auto descriptor = ::open(
                    lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
                if (descriptor < 0)
                    return std::nullopt;
                auto operation = mode == Mode::Exclusive ? LOCK_EX : LOCK_SH;
                if (nonblocking)
                    operation |= LOCK_NB;
                if (::flock(descriptor, operation) != 0) {
                    static_cast<void>(::close(descriptor));
                    return std::nullopt;
                }
                return ArtifactFileLock { descriptor };
            } catch (...) {
                return std::nullopt;
            }
        }

        [[nodiscard]] std::optional<std::uint64_t> generation() const noexcept
        {
            std::array<std::byte, sizeof(std::uint64_t)> bytes { };
            const auto count =
                ::pread(descriptor_, bytes.data(), bytes.size(), 0);
            if (count == 0)
                return 0U;
            if (count != static_cast<ssize_t>(bytes.size()))
                return std::nullopt;
            std::uint64_t result = 0;
            for (unsigned index = 0; index < bytes.size(); ++index) {
                result |= static_cast<std::uint64_t>(
                              std::to_integer<std::uint8_t>(bytes[index]))
                          << (index * 8U);
            }
            return result;
        }

        [[nodiscard]] std::optional<std::uint64_t> begin_write() const noexcept
        {
            const auto current = generation();
            if (!current ||
                *current == std::numeric_limits<std::uint64_t>::max()) {
                return std::nullopt;
            }
            const auto next = *current + 1U;
            std::array<std::byte, sizeof(next)> bytes { };
            for (unsigned index = 0; index < bytes.size(); ++index) {
                bytes[index] = static_cast<std::byte>(next >> (index * 8U));
            }
            if (::pwrite(descriptor_, bytes.data(), bytes.size(), 0) !=
                    static_cast<ssize_t>(bytes.size()) ||
                ::ftruncate(descriptor_, static_cast<off_t>(bytes.size())) !=
                    0 ||
                ::fsync(descriptor_) != 0) {
                return std::nullopt;
            }
            return next;
        }

    private:
        explicit ArtifactFileLock(int descriptor)
            : descriptor_ { descriptor }
        {
        }
        int descriptor_ { -1 };
    };

    // The caller holds the persistence mutex and exclusive file lock. Keep
    // the generation fsync outside the mutex used by guest lookups.
    [[nodiscard]] bool begin_coordinated_write(const ArtifactFileLock& file,
        std::shared_mutex& mutex, std::uint64_t& generation)
    {
        const auto next = file.begin_write();
        if (!next)
            return false;
        const std::lock_guard lock { mutex };
        generation = *next;
        return true;
    }

    class ArtifactReadHandle {
    public:
        ArtifactReadHandle(const ArtifactReadHandle&) = delete;
        ArtifactReadHandle& operator=(const ArtifactReadHandle&) = delete;
        ArtifactReadHandle(ArtifactReadHandle&& other) noexcept
            : descriptor_ { std::exchange(other.descriptor_, -1) }
        {
        }
        ArtifactReadHandle& operator=(ArtifactReadHandle&&) = delete;
        ~ArtifactReadHandle()
        {
            if (descriptor_ >= 0)
                static_cast<void>(::close(descriptor_));
        }

        [[nodiscard]] static std::optional<ArtifactReadHandle> open(
            const std::filesystem::path& path) noexcept
        {
            const auto descriptor = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
            if (descriptor < 0)
                return std::nullopt;
            return ArtifactReadHandle { descriptor };
        }

        [[nodiscard]] int descriptor() const noexcept { return descriptor_; }

        [[nodiscard]] std::ifstream stream() const
        {
            // Reopening the descriptor link retains the inode selected above
            // even if another process atomically replaces the cache path
            // between checksum and deserialization.
            std::ifstream result { std::filesystem::path {
                                       "/proc/self/fd/" +
                                       std::to_string(descriptor_) },
                std::ios::binary };
            if (result)
                return result;
            return std::ifstream { std::filesystem::path {
                                       "/dev/fd/" +
                                       std::to_string(descriptor_) },
                std::ios::binary };
        }

    private:
        explicit ArtifactReadHandle(int descriptor)
            : descriptor_ { descriptor }
        {
        }
        int descriptor_ { -1 };
    };

    void hash_bytes(
        std::size_t& hash, const void* data, std::size_t size) noexcept
    {
        const auto* bytes = static_cast<const std::byte*>(data);
        for (std::size_t index = 0; index < size; ++index) {
            hash ^= std::to_integer<std::uint8_t>(bytes[index]) +
                    static_cast<std::size_t>(0x9e3779b9U) + (hash << 6U) +
                    (hash >> 2U);
        }
    }

    template <typename T> void hash_scalar(std::size_t& hash, T value) noexcept
    {
        hash_bytes(hash, &value, sizeof(value));
    }

    void hash_identity(
        std::size_t& hash, const ContentIdentity& identity) noexcept
    {
        hash_bytes(hash, identity.digest.data(), identity.digest.size());
    }

    void write_u32(std::ostream& stream, std::uint32_t value)
    {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            stream.put(static_cast<char>(value >> shift));
        }
    }

    void write_u64(std::ostream& stream, std::uint64_t value)
    {
        for (unsigned shift = 0; shift < 64U; shift += 8U) {
            stream.put(static_cast<char>(value >> shift));
        }
    }

    void append_u32(std::vector<std::byte>& bytes, std::uint32_t value)
    {
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            bytes.push_back(static_cast<std::byte>(value >> shift));
        }
    }

    void append_u64(std::vector<std::byte>& bytes, std::uint64_t value)
    {
        for (unsigned shift = 0; shift < 64U; shift += 8U) {
            bytes.push_back(static_cast<std::byte>(value >> shift));
        }
    }

    [[nodiscard]] std::optional<std::uint32_t> read_u32(std::istream& stream)
    {
        std::uint32_t value = 0;
        for (unsigned shift = 0; shift < 32U; shift += 8U) {
            const auto byte = stream.get();
            if (byte == std::char_traits<char>::eof())
                return std::nullopt;
            value |=
                static_cast<std::uint32_t>(static_cast<unsigned char>(byte))
                << shift;
        }
        return value;
    }

    [[nodiscard]] std::optional<std::uint64_t> read_u64(std::istream& stream)
    {
        std::uint64_t value = 0;
        for (unsigned shift = 0; shift < 64U; shift += 8U) {
            const auto byte = stream.get();
            if (byte == std::char_traits<char>::eof())
                return std::nullopt;
            value |=
                static_cast<std::uint64_t>(static_cast<unsigned char>(byte))
                << shift;
        }
        return value;
    }

    [[nodiscard]] std::optional<std::uint8_t> read_u8(std::istream& stream)
    {
        const auto byte = stream.get();
        if (byte == std::char_traits<char>::eof())
            return std::nullopt;
        return static_cast<std::uint8_t>(static_cast<unsigned char>(byte));
    }

    [[nodiscard]] bool read_zeroes(std::istream& stream, std::size_t count)
    {
        for (std::size_t index = 0; index < count; ++index) {
            const auto byte = read_u8(stream);
            if (!byte || *byte != 0U)
                return false;
        }
        return true;
    }

    void write_identity(std::ostream& stream, const ContentIdentity& identity)
    {
        stream.write(reinterpret_cast<const char*>(identity.digest.data()),
            static_cast<std::streamsize>(identity.digest.size()));
    }

    void append_identity(
        std::vector<std::byte>& bytes, const ContentIdentity& identity)
    {
        bytes.insert(
            bytes.end(), identity.digest.begin(), identity.digest.end());
    }

    [[nodiscard]] bool read_identity(
        std::istream& stream, ContentIdentity& identity)
    {
        stream.read(reinterpret_cast<char*>(identity.digest.data()),
            static_cast<std::streamsize>(identity.digest.size()));
        return static_cast<bool>(stream);
    }

    void write_key(std::ostream& stream, const JitArtifactKey& key)
    {
        write_identity(stream, key.content_identity);
        write_identity(stream, key.layout_identity);
        write_u32(stream, key.guest_pc);
        stream.put(static_cast<char>(key.thumb));
        write_u64(stream, key.location_descriptor);
        stream.put(static_cast<char>(key.architecture));
        stream.put(static_cast<char>(key.cpu_model));
        stream.put('\0');
        write_u32(stream, key.timing_model_version);
        write_u32(stream, key.guest_ticks_per_second);
        write_u32(stream, key.image_slide);
        write_u32(stream, key.hle_abi_version);
        write_u32(stream, key.backend_abi_version);
        write_u64(stream, key.dynarmic_build_fingerprint);
        write_u64(stream, key.codegen_options);
        stream.put(static_cast<char>(key.host_isa));
        stream.put('\0');
        stream.put('\0');
        stream.put('\0');
        write_u64(stream, key.host_feature_mask);
        write_u32(stream, key.artifact_format_version);
    }

    [[nodiscard]] std::string key_order_token(const JitArtifactKey& key)
    {
        std::ostringstream stream { std::ios::out | std::ios::binary };
        write_key(stream, key);
        return stream.str();
    }

    [[nodiscard]] std::optional<JitArtifactKey> read_key(std::istream& stream)
    {
        JitArtifactKey key;
        if (!read_identity(stream, key.content_identity) ||
            !read_identity(stream, key.layout_identity)) {
            return std::nullopt;
        }
        const auto guest_pc = read_u32(stream);
        if (!guest_pc)
            return std::nullopt;
        key.guest_pc = *guest_pc;
        const auto thumb = stream.get();
        if (thumb == std::char_traits<char>::eof())
            return std::nullopt;
        key.thumb = thumb != 0;
        const auto location_descriptor = read_u64(stream);
        if (!location_descriptor)
            return std::nullopt;
        key.location_descriptor = *location_descriptor;
        const auto architecture = stream.get();
        const auto cpu_model = stream.get();
        if (thumb == std::char_traits<char>::eof() ||
            architecture == std::char_traits<char>::eof() ||
            cpu_model == std::char_traits<char>::eof() ||
            stream.get() == std::char_traits<char>::eof()) {
            return std::nullopt;
        }
        key.architecture = static_cast<ArmArchitectureVersion>(architecture);
        key.cpu_model = static_cast<ArmCpuModelKind>(cpu_model);
        const auto timing = read_u32(stream);
        const auto ticks = read_u32(stream);
        const auto slide = read_u32(stream);
        const auto hle = read_u32(stream);
        const auto backend = read_u32(stream);
        const auto dynarmic = read_u64(stream);
        const auto options = read_u64(stream);
        if (!timing || !ticks || !slide || !hle || !backend || !dynarmic ||
            !options) {
            return std::nullopt;
        }
        key.timing_model_version = *timing;
        key.guest_ticks_per_second = *ticks;
        key.image_slide = *slide;
        key.hle_abi_version = *hle;
        key.backend_abi_version = *backend;
        key.dynarmic_build_fingerprint = *dynarmic;
        key.codegen_options = *options;
        const auto host_isa = stream.get();
        if (host_isa == std::char_traits<char>::eof() ||
            stream.get() == std::char_traits<char>::eof() ||
            stream.get() == std::char_traits<char>::eof() ||
            stream.get() == std::char_traits<char>::eof()) {
            return std::nullopt;
        }
        key.host_isa = static_cast<JitHostIsa>(host_isa);
        const auto host_features = read_u64(stream);
        const auto format = read_u32(stream);
        if (!host_features || !format)
            return std::nullopt;
        key.host_feature_mask = *host_features;
        key.artifact_format_version = *format;
        if (!artifact_key_shape_valid(key)) {
            return std::nullopt;
        }
        return key;
    }

    struct SnapshotArtifactEntry {
        JitArtifactKey key;
        std::uint64_t offset { };
        std::uint64_t serialized_bytes { };
        ContentIdentity checksum;
    };

    struct SnapshotArtifactWriteEntry {
        const JitArtifactKey* key { };
        std::uint64_t offset { };
        std::uint64_t serialized_bytes { };
        ContentIdentity checksum;
    };

    struct SnapshotIndexRead {
        std::vector<SnapshotArtifactEntry> entries;
        std::uint64_t index_bytes { };
        ContentIdentity snapshot_id;
    };

    [[nodiscard]] const JitArtifactKey* snapshot_artifact_key(
        const SnapshotArtifactEntry& entry) noexcept
    {
        return &entry.key;
    }

    [[nodiscard]] const JitArtifactKey* snapshot_artifact_key(
        const SnapshotArtifactWriteEntry& entry) noexcept
    {
        return entry.key;
    }

    struct ArtifactIndexImage {
        ContentIdentity content_identity;
        ContentIdentity layout_identity;
        std::uint32_t image_slide { };

        friend bool operator==(
            const ArtifactIndexImage&, const ArtifactIndexImage&) = default;
    };

    struct ArtifactIndexImageHash {
        [[nodiscard]] std::size_t operator()(
            const ArtifactIndexImage& image) const noexcept
        {
            std::size_t hash = 0;
            hash_identity(hash, image.content_identity);
            hash_identity(hash, image.layout_identity);
            hash_scalar(hash, image.image_slide);
            return hash;
        }
    };

    struct ArtifactIndexProfile {
        ArmArchitectureVersion architecture { ArmArchitectureVersion::Armv6K };
        ArmCpuModelKind cpu_model { ArmCpuModelKind::Arm1176JzfS };
        std::uint32_t timing_model_version { };
        std::uint32_t guest_ticks_per_second { };
        std::uint32_t hle_abi_version { };
        std::uint32_t backend_abi_version { };
        std::uint64_t dynarmic_build_fingerprint { };
        std::uint64_t codegen_options { };
        JitHostIsa host_isa { JitHostIsa::Unknown };
        std::uint64_t host_feature_mask { };
        std::uint32_t artifact_format_version { };

        friend bool operator==(
            const ArtifactIndexProfile&, const ArtifactIndexProfile&) = default;
    };

    struct ArtifactIndexProfileHash {
        [[nodiscard]] std::size_t operator()(
            const ArtifactIndexProfile& profile) const noexcept
        {
            std::size_t hash = 0;
            hash_scalar(hash, profile.architecture);
            hash_scalar(hash, profile.cpu_model);
            hash_scalar(hash, profile.timing_model_version);
            hash_scalar(hash, profile.guest_ticks_per_second);
            hash_scalar(hash, profile.hle_abi_version);
            hash_scalar(hash, profile.backend_abi_version);
            hash_scalar(hash, profile.dynarmic_build_fingerprint);
            hash_scalar(hash, profile.codegen_options);
            hash_scalar(hash, profile.host_isa);
            hash_scalar(hash, profile.host_feature_mask);
            hash_scalar(hash, profile.artifact_format_version);
            return hash;
        }
    };

    struct CompactIndexReference {
        std::uint32_t image { };
        std::uint32_t profile { };
        std::uint32_t guest_pc { };
        bool thumb { };
        std::uint64_t location_descriptor { };
    };

    struct CompactIndexLayout {
        std::vector<ArtifactIndexImage> images;
        std::vector<ArtifactIndexProfile> profiles;
        std::vector<CompactIndexReference> references;

        [[nodiscard]] std::optional<std::size_t>
        serialized_bytes() const noexcept
        {
            if (images.size() > maximum_artifacts ||
                profiles.size() > maximum_artifacts ||
                references.size() > maximum_artifacts) {
                return std::nullopt;
            }
            auto result = artifact_index_v2_header_bytes;
            const auto add = [&result](std::size_t count, std::size_t bytes) {
                if (count > (std::numeric_limits<std::size_t>::max() - result) /
                                bytes) {
                    return false;
                }
                result += count * bytes;
                return true;
            };
            if (!add(images.size(), artifact_index_image_bytes) ||
                !add(profiles.size(), artifact_index_profile_bytes) ||
                !add(references.size(), artifact_index_v2_entry_bytes)) {
                return std::nullopt;
            }
            return result;
        }
    };

    [[nodiscard]] ArtifactIndexImage index_image_for(const JitArtifactKey& key)
    {
        return ArtifactIndexImage { key.content_identity, key.layout_identity,
            key.image_slide };
    }

    [[nodiscard]] ArtifactIndexProfile index_profile_for(
        const JitArtifactKey& key)
    {
        return ArtifactIndexProfile { key.architecture, key.cpu_model,
            key.timing_model_version, key.guest_ticks_per_second,
            key.hle_abi_version, key.backend_abi_version,
            key.dynarmic_build_fingerprint, key.codegen_options, key.host_isa,
            key.host_feature_mask, key.artifact_format_version };
    }

    [[nodiscard]] std::optional<CompactIndexLayout> build_compact_index_layout(
        std::span<const JitArtifactKey* const> keys,
        const std::function<bool()>& cancellation_check = { })
    {
        if (keys.size() > maximum_artifacts)
            return std::nullopt;
        CompactIndexLayout result;
        result.images.reserve(std::min<std::size_t>(keys.size(), 1024U));
        result.profiles.reserve(std::min<std::size_t>(keys.size(), 16U));
        result.references.reserve(keys.size());
        std::unordered_map<ArtifactIndexImage, std::uint32_t,
            ArtifactIndexImageHash>
            images;
        std::unordered_map<ArtifactIndexProfile, std::uint32_t,
            ArtifactIndexProfileHash>
            profiles;
        images.reserve(std::min<std::size_t>(keys.size(), 1024U));
        profiles.reserve(std::min<std::size_t>(keys.size(), 16U));
        for (std::size_t key_index = 0; key_index < keys.size(); ++key_index) {
            if ((key_index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return std::nullopt;
            }
            const auto* key = keys[key_index];
            if (key == nullptr)
                return std::nullopt;
            const auto image = index_image_for(*key);
            auto image_index = images.find(image);
            if (image_index == images.end()) {
                if (result.images.size() >= maximum_artifacts)
                    return std::nullopt;
                const auto index =
                    static_cast<std::uint32_t>(result.images.size());
                result.images.push_back(image);
                image_index = images.emplace(image, index).first;
            }
            const auto profile = index_profile_for(*key);
            auto profile_index = profiles.find(profile);
            if (profile_index == profiles.end()) {
                if (result.profiles.size() >= maximum_artifacts)
                    return std::nullopt;
                const auto index =
                    static_cast<std::uint32_t>(result.profiles.size());
                result.profiles.push_back(profile);
                profile_index = profiles.emplace(profile, index).first;
            }
            result.references.push_back(CompactIndexReference {
                image_index->second, profile_index->second, key->guest_pc,
                key->thumb, key->location_descriptor });
        }
        if (!result.serialized_bytes())
            return std::nullopt;
        return result;
    }

    template <typename Entry>
    [[nodiscard]] std::optional<std::vector<std::byte>>
    encode_compact_index_impl(const CompactIndexLayout& layout,
        std::span<const Entry> entries,
        const std::function<bool()>& cancellation_check = { })
    {
        const auto serialized_bytes = layout.serialized_bytes();
        if (!serialized_bytes || entries.size() != layout.references.size()) {
            return std::nullopt;
        }
        std::vector<std::byte> result;
        result.reserve(*serialized_bytes);
        for (const auto byte : artifact_index_magic_v2) {
            result.push_back(static_cast<std::byte>(byte));
        }
        append_u32(result, static_cast<std::uint32_t>(entries.size()));
        append_u32(result, static_cast<std::uint32_t>(layout.images.size()));
        append_u32(result, static_cast<std::uint32_t>(layout.profiles.size()));
        for (std::size_t image_index = 0; image_index < layout.images.size();
            ++image_index) {
            if ((image_index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return std::nullopt;
            }
            const auto& image = layout.images[image_index];
            append_identity(result, image.content_identity);
            append_identity(result, image.layout_identity);
            append_u32(result, image.image_slide);
        }
        for (std::size_t profile_index = 0;
            profile_index < layout.profiles.size(); ++profile_index) {
            if ((profile_index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return std::nullopt;
            }
            const auto& profile = layout.profiles[profile_index];
            result.push_back(static_cast<std::byte>(profile.architecture));
            result.push_back(static_cast<std::byte>(profile.cpu_model));
            result.insert(result.end(), 2U, std::byte { });
            append_u32(result, profile.timing_model_version);
            append_u32(result, profile.guest_ticks_per_second);
            append_u32(result, profile.hle_abi_version);
            append_u32(result, profile.backend_abi_version);
            append_u64(result, profile.dynarmic_build_fingerprint);
            append_u64(result, profile.codegen_options);
            result.push_back(static_cast<std::byte>(profile.host_isa));
            result.insert(result.end(), 3U, std::byte { });
            append_u64(result, profile.host_feature_mask);
            append_u32(result, profile.artifact_format_version);
        }
        for (std::size_t index = 0; index < entries.size(); ++index) {
            if ((index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return std::nullopt;
            }
            const auto& reference = layout.references[index];
            const auto& entry = entries[index];
            const auto* key = snapshot_artifact_key(entry);
            if (key == nullptr || reference.image >= layout.images.size() ||
                reference.profile >= layout.profiles.size() ||
                index_image_for(*key) != layout.images[reference.image] ||
                index_profile_for(*key) != layout.profiles[reference.profile] ||
                key->guest_pc != reference.guest_pc ||
                key->thumb != reference.thumb ||
                key->location_descriptor != reference.location_descriptor) {
                return std::nullopt;
            }
            append_u32(result, reference.image);
            append_u32(result, reference.guest_pc);
            result.push_back(static_cast<std::byte>(reference.thumb));
            result.insert(result.end(), 3U, std::byte { });
            append_u64(result, reference.location_descriptor);
            append_u32(result, reference.profile);
            append_u64(result, entry.offset);
            append_u64(result, entry.serialized_bytes);
            append_identity(result, entry.checksum);
        }
        if (result.size() != *serialized_bytes)
            return std::nullopt;
        return result;
    }

    [[nodiscard]] std::optional<std::vector<std::byte>> encode_compact_index(
        const CompactIndexLayout& layout,
        std::span<const SnapshotArtifactEntry> entries,
        const std::function<bool()>& cancellation_check = { })
    {
        return encode_compact_index_impl(layout, entries, cancellation_check);
    }

    [[nodiscard]] std::optional<std::vector<std::byte>> encode_compact_index(
        const CompactIndexLayout& layout,
        std::span<const SnapshotArtifactWriteEntry> entries,
        const std::function<bool()>& cancellation_check = { })
    {
        return encode_compact_index_impl(layout, entries, cancellation_check);
    }

    [[nodiscard]] std::optional<std::vector<std::byte>> read_bytes(
        std::istream& stream, std::uint32_t count)
    {
        if (count > maximum_ir_bytes)
            return std::nullopt;
        std::vector<std::byte> bytes(count);
        stream.read(reinterpret_cast<char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
        if (!stream)
            return std::nullopt;
        return bytes;
    }

    [[nodiscard]] std::optional<std::size_t> serialized_artifact_bytes(
        std::size_t normalized_ir_bytes, std::size_t relocation_count,
        std::size_t exit_count, std::size_t dependency_count,
        std::size_t constant_dependency_count)
    {
        if (normalized_ir_bytes > maximum_ir_bytes ||
            relocation_count > maximum_metadata_entries ||
            exit_count > maximum_metadata_entries) {
            return std::nullopt;
        }
        constexpr std::size_t serialized_data_header_bytes = 32U;
        constexpr std::size_t serialized_dependency_bytes = 72U;
        constexpr std::size_t serialized_constant_dependency_bytes = 80U;
        if (dependency_count > maximum_metadata_entries ||
            dependency_count > std::numeric_limits<std::size_t>::max() /
                                   serialized_dependency_bytes ||
            constant_dependency_count > maximum_metadata_entries ||
            constant_dependency_count >
                std::numeric_limits<std::size_t>::max() /
                    serialized_constant_dependency_bytes) {
            return std::nullopt;
        }
        std::size_t size = serialized_key_bytes + serialized_data_header_bytes;
        const auto add = [&size](std::size_t value) {
            if (value > std::numeric_limits<std::size_t>::max() - size) {
                return false;
            }
            size += value;
            return true;
        };
        return add(normalized_ir_bytes) &&
                       add(relocation_count * sizeof(std::uint64_t)) &&
                       add(exit_count * sizeof(std::uint64_t)) &&
                       add(dependency_count * serialized_dependency_bytes) &&
                       add(constant_dependency_count *
                           serialized_constant_dependency_bytes)
                   ? std::optional<std::size_t> { size }
                   : std::nullopt;
    }

    [[nodiscard]] std::optional<std::size_t> serialized_artifact_bytes(
        const JitArtifactData& data)
    {
        if (data.implicit_native_page_dependency &&
            (!data.native_only() || !data.code_dependencies.empty() ||
                !data.constant_dependencies.empty()))
            return std::nullopt;
        return serialized_artifact_bytes(data.normalized_ir.size(),
            data.relocation_targets.size(), data.exit_locations.size(),
            data.code_dependencies.size(), data.constant_dependencies.size());
    }

    [[nodiscard]] bool skip_bytes(
        std::istream& stream, std::uint64_t count, std::uint64_t payload_size)
    {
        const auto current = stream.tellg();
        if (current < 0)
            return false;
        const auto current_offset = static_cast<std::uint64_t>(current);
        if (current_offset > payload_size ||
            count > payload_size - current_offset ||
            count > static_cast<std::uint64_t>(
                        std::numeric_limits<std::streamoff>::max())) {
            return false;
        }
        stream.seekg(static_cast<std::streamoff>(count), std::ios::cur);
        return stream && stream.tellg() == static_cast<std::streamoff>(
                                               current_offset + count);
    }

    struct ArtifactMetadata {
        JitArtifactKey key;
        std::uint64_t serialized_bytes { };
    };

    [[nodiscard]] std::optional<ArtifactMetadata> read_artifact_metadata(
        std::istream& stream, std::uint64_t record_offset,
        std::uint64_t payload_size)
    {
        const auto key = read_key(stream);
        const auto ir_size = read_u32(stream);
        const auto relocation_count = read_u32(stream);
        const auto exit_count = read_u32(stream);
        const auto dependency_count = read_u32(stream);
        const auto constant_dependency_count = read_u32(stream);
        const auto instruction_count = read_u32(stream);
        const auto translation_nanoseconds = read_u64(stream);
        if (!key || !ir_size || !relocation_count || !exit_count ||
            !dependency_count || !constant_dependency_count ||
            !instruction_count || !translation_nanoseconds ||
            *relocation_count > maximum_metadata_entries ||
            *exit_count > maximum_metadata_entries ||
            *dependency_count > maximum_metadata_entries ||
            *constant_dependency_count > maximum_metadata_entries) {
            return std::nullopt;
        }
        const auto record_bytes =
            serialized_artifact_bytes(*ir_size, *relocation_count, *exit_count,
                *dependency_count, *constant_dependency_count);
        if (!record_bytes ||
            *record_bytes > std::numeric_limits<std::uint64_t>::max() ||
            record_offset >
                std::numeric_limits<std::uint64_t>::max() - *record_bytes) {
            return std::nullopt;
        }
        if (!skip_bytes(stream, *ir_size, payload_size) ||
            !skip_bytes(stream,
                static_cast<std::uint64_t>(*relocation_count) *
                    sizeof(std::uint64_t),
                payload_size) ||
            !skip_bytes(stream,
                static_cast<std::uint64_t>(*exit_count) * sizeof(std::uint64_t),
                payload_size)) {
            return std::nullopt;
        }
        for (std::uint32_t index = 0; index < *dependency_count; ++index) {
            const auto address = read_u32(stream);
            const auto size = read_u32(stream);
            if (!address || !size || *size == 0 ||
                !skip_bytes(
                    stream, ContentIdentity { }.digest.size(), payload_size) ||
                !skip_bytes(
                    stream, ContentIdentity { }.digest.size(), payload_size)) {
                return std::nullopt;
            }
        }
        for (std::uint32_t index = 0; index < *constant_dependency_count;
            ++index) {
            const auto address = read_u32(stream);
            const auto size = read_u32(stream);
            const auto value = read_u64(stream);
            if (!address || !size || *size == 0 || !value ||
                !skip_bytes(
                    stream, ContentIdentity { }.digest.size(), payload_size) ||
                !skip_bytes(
                    stream, ContentIdentity { }.digest.size(), payload_size)) {
                return std::nullopt;
            }
        }
        const auto end = stream.tellg();
        if (end < 0 || static_cast<std::uint64_t>(end) < record_offset ||
            static_cast<std::uint64_t>(end) - record_offset != *record_bytes) {
            return std::nullopt;
        }
        return ArtifactMetadata { *key,
            static_cast<std::uint64_t>(*record_bytes) };
    }

    [[nodiscard]] std::optional<std::vector<SnapshotArtifactEntry>>
    read_artifact_index(std::istream& stream, std::uint64_t index_offset,
        std::uint64_t index_bytes, std::uint32_t expected_count,
        std::uint64_t records_begin, std::uint64_t records_end)
    {
        if (index_offset > static_cast<std::uint64_t>(
                               std::numeric_limits<std::streamoff>::max()) ||
            index_bytes > static_cast<std::uint64_t>(
                              std::numeric_limits<std::streamoff>::max()) ||
            index_offset >
                std::numeric_limits<std::uint64_t>::max() - index_bytes) {
            return std::nullopt;
        }
        stream.clear();
        stream.seekg(static_cast<std::streamoff>(index_offset));
        std::array<char, artifact_index_magic_v1.size()> index_magic { };
        stream.read(index_magic.data(),
            static_cast<std::streamsize>(index_magic.size()));
        if (!stream)
            return std::nullopt;

        const auto maximum_record_bytes =
            serialized_artifact_bytes(maximum_ir_bytes,
                maximum_metadata_entries, maximum_metadata_entries,
                maximum_metadata_entries, maximum_metadata_entries);
        if (!maximum_record_bytes)
            return std::nullopt;
        std::vector<SnapshotArtifactEntry> entries;
        entries.reserve(expected_count);
        std::uint64_t expected_record_offset = records_begin;
        const auto append_entry = [&](JitArtifactKey key,
                                      std::uint64_t record_offset,
                                      std::uint64_t record_bytes,
                                      ContentIdentity checksum) {
            if (record_bytes == 0U || record_bytes > *maximum_record_bytes ||
                record_offset != expected_record_offset ||
                record_offset > records_end ||
                record_bytes > records_end - record_offset) {
                return false;
            }
            expected_record_offset += record_bytes;
            entries.push_back(SnapshotArtifactEntry {
                std::move(key), record_offset, record_bytes, checksum });
            return true;
        };

        if (index_magic == artifact_index_magic_v1) {
            const auto index_count = read_u32(stream);
            const auto expected_bytes =
                static_cast<std::uint64_t>(artifact_index_v1_header_bytes) +
                static_cast<std::uint64_t>(expected_count) *
                    artifact_index_v1_entry_bytes;
            if (!index_count || *index_count != expected_count ||
                index_bytes != expected_bytes) {
                return std::nullopt;
            }
            for (std::uint32_t index = 0; index < *index_count; ++index) {
                const auto key = read_key(stream);
                const auto record_offset = read_u64(stream);
                const auto record_bytes = read_u64(stream);
                ContentIdentity checksum;
                if (!key || !record_offset || !record_bytes ||
                    !read_identity(stream, checksum) ||
                    !append_entry(
                        *key, *record_offset, *record_bytes, checksum)) {
                    return std::nullopt;
                }
            }
        } else if (index_magic == artifact_index_magic_v2) {
            const auto index_count = read_u32(stream);
            const auto image_count = read_u32(stream);
            const auto profile_count = read_u32(stream);
            if (!index_count || !image_count || !profile_count ||
                *index_count != expected_count ||
                *image_count > expected_count ||
                *profile_count > expected_count ||
                (expected_count != 0U &&
                    (*image_count == 0U || *profile_count == 0U))) {
                return std::nullopt;
            }
            const auto expected_bytes =
                static_cast<std::uint64_t>(artifact_index_v2_header_bytes) +
                static_cast<std::uint64_t>(*image_count) *
                    artifact_index_image_bytes +
                static_cast<std::uint64_t>(*profile_count) *
                    artifact_index_profile_bytes +
                static_cast<std::uint64_t>(*index_count) *
                    artifact_index_v2_entry_bytes;
            if (index_bytes != expected_bytes)
                return std::nullopt;

            std::vector<ArtifactIndexImage> images;
            images.reserve(*image_count);
            for (std::uint32_t index = 0; index < *image_count; ++index) {
                ArtifactIndexImage image;
                const auto slide = [&] {
                    if (!read_identity(stream, image.content_identity) ||
                        !read_identity(stream, image.layout_identity)) {
                        return std::optional<std::uint32_t> { };
                    }
                    return read_u32(stream);
                }();
                if (!slide)
                    return std::nullopt;
                image.image_slide = *slide;
                images.push_back(std::move(image));
            }
            std::vector<ArtifactIndexProfile> profiles;
            profiles.reserve(*profile_count);
            for (std::uint32_t index = 0; index < *profile_count; ++index) {
                const auto architecture = read_u8(stream);
                const auto cpu_model = read_u8(stream);
                if (!architecture || !cpu_model || !read_zeroes(stream, 2U)) {
                    return std::nullopt;
                }
                const auto timing = read_u32(stream);
                const auto ticks = read_u32(stream);
                const auto hle = read_u32(stream);
                const auto backend = read_u32(stream);
                const auto dynarmic = read_u64(stream);
                const auto options = read_u64(stream);
                const auto host_isa = read_u8(stream);
                if (!timing || !ticks || !hle || !backend || !dynarmic ||
                    !options || !host_isa || !read_zeroes(stream, 3U)) {
                    return std::nullopt;
                }
                const auto host_features = read_u64(stream);
                const auto format = read_u32(stream);
                if (!host_features || !format ||
                    *architecture > static_cast<std::uint8_t>(
                                        ArmArchitectureVersion::Armv8) ||
                    *cpu_model > static_cast<std::uint8_t>(
                                     ArmCpuModelKind::AppleCyclone) ||
                    *host_isa > static_cast<std::uint8_t>(JitHostIsa::Arm64)) {
                    return std::nullopt;
                }
                profiles.push_back(ArtifactIndexProfile {
                    static_cast<ArmArchitectureVersion>(*architecture),
                    static_cast<ArmCpuModelKind>(*cpu_model), *timing, *ticks,
                    *hle, *backend, *dynarmic, *options,
                    static_cast<JitHostIsa>(*host_isa), *host_features,
                    *format });
            }
            for (std::uint32_t index = 0; index < *index_count; ++index) {
                const auto image_index = read_u32(stream);
                const auto guest_pc = read_u32(stream);
                const auto thumb = read_u8(stream);
                if (!image_index || !guest_pc || !thumb || *thumb > 1U ||
                    !read_zeroes(stream, 3U)) {
                    return std::nullopt;
                }
                const auto location_descriptor = read_u64(stream);
                const auto profile_index = read_u32(stream);
                const auto record_offset = read_u64(stream);
                const auto record_bytes = read_u64(stream);
                ContentIdentity checksum;
                if (!location_descriptor || !profile_index || !record_offset ||
                    !record_bytes || !read_identity(stream, checksum) ||
                    *image_index >= images.size() ||
                    *profile_index >= profiles.size()) {
                    return std::nullopt;
                }
                const auto& image = images[*image_index];
                const auto& profile = profiles[*profile_index];
                JitArtifactKey key;
                key.content_identity = image.content_identity;
                key.layout_identity = image.layout_identity;
                key.guest_pc = *guest_pc;
                key.thumb = *thumb != 0U;
                key.location_descriptor = *location_descriptor;
                key.architecture = profile.architecture;
                key.cpu_model = profile.cpu_model;
                key.timing_model_version = profile.timing_model_version;
                key.guest_ticks_per_second = profile.guest_ticks_per_second;
                key.image_slide = image.image_slide;
                key.hle_abi_version = profile.hle_abi_version;
                key.backend_abi_version = profile.backend_abi_version;
                key.dynarmic_build_fingerprint =
                    profile.dynarmic_build_fingerprint;
                key.codegen_options = profile.codegen_options;
                key.host_isa = profile.host_isa;
                key.host_feature_mask = profile.host_feature_mask;
                key.artifact_format_version = profile.artifact_format_version;
                if (!append_entry(std::move(key), *record_offset, *record_bytes,
                        checksum)) {
                    return std::nullopt;
                }
            }
        } else {
            return std::nullopt;
        }

        if (entries.size() != expected_count ||
            expected_record_offset != records_end ||
            stream.tellg() !=
                static_cast<std::streamoff>(index_offset + index_bytes)) {
            return std::nullopt;
        }
        return entries;
    }

    [[nodiscard]] std::optional<SnapshotIndexRead> read_snapshot_index(
        const std::filesystem::path& path, std::uint64_t file_size)
    {
        if (file_size < artifact_header_bytes + artifact_index_v1_header_bytes +
                            artifact_footer_bytes) {
            return std::nullopt;
        }
        auto source = ArtifactReadHandle::open(path);
        if (!source)
            return std::nullopt;
        auto stream = source->stream();
        if (!stream)
            return std::nullopt;
        std::array<char, artifact_magic.size()> magic { };
        stream.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        const auto header_count = read_u32(stream);
        if (!stream || magic != artifact_magic || !header_count ||
            *header_count > maximum_artifacts) {
            return std::nullopt;
        }

        const auto footer_offset = file_size - artifact_footer_bytes;
        if (footer_offset > static_cast<std::uint64_t>(
                                std::numeric_limits<std::streamoff>::max())) {
            return std::nullopt;
        }
        stream.seekg(static_cast<std::streamoff>(footer_offset));
        std::array<char, artifact_footer_magic.size()> footer_magic { };
        stream.read(footer_magic.data(),
            static_cast<std::streamsize>(footer_magic.size()));
        const auto index_offset = read_u64(stream);
        const auto index_bytes = read_u64(stream);
        const auto footer_count = read_u32(stream);
        ContentIdentity expected_index_checksum;
        if (!index_offset || !index_bytes || !footer_count ||
            !read_identity(stream, expected_index_checksum) ||
            footer_magic != artifact_footer_magic ||
            *footer_count != *header_count) {
            return std::nullopt;
        }
        if (*index_offset < artifact_header_bytes ||
            *index_offset > footer_offset ||
            *index_bytes != footer_offset - *index_offset) {
            return std::nullopt;
        }
        const auto actual_index_checksum =
            sha256_file(source->descriptor(), *index_offset, *index_bytes);
        if (!actual_index_checksum ||
            *actual_index_checksum != expected_index_checksum ||
            *index_offset > static_cast<std::uint64_t>(
                                std::numeric_limits<std::streamoff>::max())) {
            return std::nullopt;
        }

        const auto entries = read_artifact_index(stream, *index_offset,
            *index_bytes, *header_count, artifact_header_bytes, *index_offset);
        if (!entries)
            return std::nullopt;
        return SnapshotIndexRead { std::move(*entries), *index_bytes,
            *actual_index_checksum };
    }

    [[nodiscard]] std::filesystem::path current_snapshot_path(
        const std::filesystem::path& path)
    {
        // F7 is intentionally not layout-compatible with prior snapshots. Keep
        // an unrecognized user cache and its journal intact while all current
        // writers converge on the same versioned sibling.
        std::error_code error;
        if (!std::filesystem::exists(path, error) || error)
            return path;
        std::ifstream stream { path, std::ios::binary };
        std::array<char, artifact_magic.size()> magic { };
        if (stream) {
            stream.read(
                magic.data(), static_cast<std::streamsize>(magic.size()));
            if (stream && magic == artifact_magic)
                return path;
        }
        return std::filesystem::path { path.string() + ".indexed-v1" };
    }

    [[nodiscard]] std::filesystem::path append_path_for(
        const std::filesystem::path& path)
    {
        return std::filesystem::path { path.string() + ".append" };
    }

    [[nodiscard]] std::filesystem::path hotset_path_for(
        const std::filesystem::path& path)
    {
        return std::filesystem::path { path.string() + ".hotset" };
    }

    [[nodiscard]] std::optional<std::vector<JitArtifactKey>> read_hotset(
        const std::filesystem::path& path,
        const ContentIdentity& expected_snapshot_id)
    {
        std::error_code error;
        const auto file_size = std::filesystem::file_size(path, error);
        if (error || expected_snapshot_id.empty() ||
            file_size <
                artifact_hotset_header_bytes + artifact_checksum_bytes ||
            file_size >
                artifact_hotset_header_bytes +
                    static_cast<std::uintmax_t>(maximum_hotset_entries) *
                        serialized_key_bytes +
                    artifact_checksum_bytes ||
            file_size > std::numeric_limits<std::size_t>::max()) {
            return std::nullopt;
        }
        std::ifstream input { path, std::ios::binary };
        if (!input)
            return std::nullopt;
        std::vector<std::byte> bytes(static_cast<std::size_t>(file_size));
        input.read(reinterpret_cast<char*>(bytes.data()),
            static_cast<std::streamsize>(bytes.size()));
        if (!input ||
            input.gcount() != static_cast<std::streamsize>(bytes.size())) {
            return std::nullopt;
        }

        const auto payload_size = bytes.size() - artifact_checksum_bytes;
        ContentIdentity expected_checksum;
        std::copy_n(bytes.begin() + static_cast<std::ptrdiff_t>(payload_size),
            expected_checksum.digest.size(), expected_checksum.digest.begin());
        const auto actual_checksum =
            sha256(std::span<const std::byte> { bytes.data(), payload_size });
        if (actual_checksum != expected_checksum)
            return std::nullopt;

        const std::string encoded_payload {
            reinterpret_cast<const char*>(bytes.data()), payload_size
        };
        std::istringstream stream { encoded_payload,
            std::ios::in | std::ios::binary };
        std::array<char, artifact_hotset_magic_v2.size()> magic { };
        stream.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        const auto schema = read_u32(stream);
        ContentIdentity snapshot_id;
        const auto snapshot_read = read_identity(stream, snapshot_id);
        const auto count = read_u32(stream);
        if (!stream || magic != artifact_hotset_magic_v2 || !schema ||
            *schema != artifact_hotset_schema_v2 || !snapshot_read || !count ||
            *count > maximum_hotset_entries ||
            snapshot_id != expected_snapshot_id) {
            return std::nullopt;
        }
        const auto expected_size =
            artifact_hotset_header_bytes +
            static_cast<std::uint64_t>(*count) * serialized_key_bytes;
        if (expected_size != payload_size)
            return std::nullopt;
        std::vector<JitArtifactKey> result;
        result.reserve(*count);
        std::unordered_set<JitArtifactKey, JitArtifactKeyHash> seen;
        seen.reserve(*count);
        for (std::uint32_t index = 0; index < *count; ++index) {
            const auto key = read_key(stream);
            if (!key || !seen.insert(*key).second)
                return std::nullopt;
            result.push_back(*key);
        }
        if (stream.tellg() != static_cast<std::streamoff>(payload_size)) {
            return std::nullopt;
        }
        return result;
    }

    [[nodiscard]] bool has_storage_headroom(const std::filesystem::path& path,
        std::uintmax_t minimum_free_bytes, std::uintmax_t additional_bytes)
    {
        if (minimum_free_bytes == 0U)
            return true;
        std::error_code error;
        auto candidate = std::filesystem::absolute(path, error);
        if (error || candidate.empty())
            candidate = path;
        for (;;) {
            const auto status = std::filesystem::status(candidate, error);
            if (!error &&
                status.type() != std::filesystem::file_type::not_found) {
                break;
            }
            const auto parent = candidate.parent_path();
            if (parent.empty() || parent == candidate)
                return false;
            candidate = parent;
            error.clear();
        }
        const auto space = std::filesystem::space(candidate, error);
        if (error || space.available < minimum_free_bytes)
            return false;
        return additional_bytes <= space.available - minimum_free_bytes;
    }

    struct JournalArtifactEntry {
        JitArtifactKey key;
        std::uint64_t offset { };
        std::uint64_t serialized_bytes { };
        ContentIdentity checksum;
        bool checksum_valid { };
    };

    struct ArtifactJournalScan {
        bool exists { };
        bool header_valid { };
        bool indexed { };
        std::uint64_t file_size { };
        std::uint64_t valid_bytes { };
        std::uint64_t index_bytes { };
        std::vector<JournalArtifactEntry> entries;
    };

    [[nodiscard]] ArtifactJournalScan scan_artifact_journal(
        const std::filesystem::path& path)
    {
        ArtifactJournalScan result;
        std::error_code error;
        const auto file_size = std::filesystem::file_size(path, error);
        if (error) {
            result.exists = error != std::errc::no_such_file_or_directory;
            return result;
        }
        result.exists = true;
        if (file_size > std::numeric_limits<std::uint64_t>::max() ||
            file_size < artifact_append_magic_v2.size()) {
            return result;
        }
        result.file_size = static_cast<std::uint64_t>(file_size);
        auto source = ArtifactReadHandle::open(path);
        if (!source)
            return result;
        auto stream = source->stream();
        if (!stream)
            return result;
        std::array<char, artifact_append_magic_v2.size()> magic { };
        stream.read(magic.data(), static_cast<std::streamsize>(magic.size()));
        if (!stream)
            return result;
        if (magic == artifact_append_magic_v3) {
            result.header_valid = true;
            result.indexed = true;
            result.valid_bytes = artifact_append_magic_v3.size();
            while (result.valid_bytes < result.file_size) {
                const auto segment_offset = result.valid_bytes;
                if (segment_offset >
                    static_cast<std::uint64_t>(
                        std::numeric_limits<std::streamoff>::max())) {
                    break;
                }
                stream.clear();
                stream.seekg(static_cast<std::streamoff>(segment_offset));
                std::array<char, artifact_segment_magic.size()>
                    segment_magic { };
                stream.read(segment_magic.data(),
                    static_cast<std::streamsize>(segment_magic.size()));
                const auto segment_bytes = read_u64(stream);
                const auto index_offset = read_u64(stream);
                const auto index_bytes = read_u64(stream);
                const auto count = read_u32(stream);
                if (!stream || segment_magic != artifact_segment_magic ||
                    !segment_bytes || !index_offset || !index_bytes || !count ||
                    *count == 0U || *count > maximum_artifacts ||
                    result.entries.size() > maximum_artifacts - *count ||
                    *segment_bytes < artifact_segment_header_bytes +
                                         artifact_index_v1_header_bytes +
                                         artifact_segment_footer_bytes ||
                    *segment_bytes > result.file_size - segment_offset ||
                    *index_offset < artifact_segment_header_bytes ||
                    *index_offset >
                        *segment_bytes - artifact_segment_footer_bytes ||
                    *index_bytes != *segment_bytes -
                                        artifact_segment_footer_bytes -
                                        *index_offset) {
                    break;
                }
                const auto absolute_index_offset =
                    segment_offset + *index_offset;
                const auto footer_offset = segment_offset + *segment_bytes -
                                           artifact_segment_footer_bytes;
                if (footer_offset >
                    static_cast<std::uint64_t>(
                        std::numeric_limits<std::streamoff>::max())) {
                    break;
                }
                stream.clear();
                stream.seekg(static_cast<std::streamoff>(footer_offset));
                std::array<char, artifact_segment_footer_magic.size()>
                    footer_magic { };
                stream.read(footer_magic.data(),
                    static_cast<std::streamsize>(footer_magic.size()));
                const auto footer_segment_bytes = read_u64(stream);
                ContentIdentity expected_index_checksum;
                if (!footer_segment_bytes ||
                    !read_identity(stream, expected_index_checksum) ||
                    footer_magic != artifact_segment_footer_magic ||
                    *footer_segment_bytes != *segment_bytes) {
                    break;
                }
                const auto index_checksum = sha256_file(
                    source->descriptor(), absolute_index_offset, *index_bytes);
                if (!index_checksum ||
                    *index_checksum != expected_index_checksum) {
                    break;
                }
                const auto entries = read_artifact_index(stream,
                    absolute_index_offset, *index_bytes, *count,
                    segment_offset + artifact_segment_header_bytes,
                    absolute_index_offset);
                if (!entries)
                    break;
                if (*index_bytes > std::numeric_limits<std::uint64_t>::max() -
                                       result.index_bytes) {
                    break;
                }
                result.index_bytes += *index_bytes;
                for (const auto& entry : *entries) {
                    result.entries.push_back(
                        JournalArtifactEntry { entry.key, entry.offset,
                            entry.serialized_bytes, entry.checksum, true });
                }
                result.valid_bytes = segment_offset + *segment_bytes;
            }
            return result;
        }
        if (magic != artifact_append_magic_v2)
            return result;
        result.header_valid = true;
        result.valid_bytes = artifact_append_magic_v2.size();

        while (result.valid_bytes < result.file_size) {
            const auto segment_offset_position = stream.tellg();
            if (segment_offset_position < 0)
                break;
            const auto segment_offset =
                static_cast<std::uint64_t>(segment_offset_position);
            const auto count = read_u32(stream);
            if (!count || *count > maximum_artifacts)
                break;
            std::vector<JournalArtifactEntry> segment_entries;
            segment_entries.reserve(*count);
            bool complete = true;
            for (std::uint32_t index = 0; index < *count; ++index) {
                const auto record_offset_position = stream.tellg();
                if (record_offset_position < 0) {
                    complete = false;
                    break;
                }
                const auto record_offset =
                    static_cast<std::uint64_t>(record_offset_position);
                const auto metadata = read_artifact_metadata(
                    stream, record_offset, result.file_size);
                if (!metadata) {
                    complete = false;
                    break;
                }
                segment_entries.push_back(JournalArtifactEntry { metadata->key,
                    record_offset, metadata->serialized_bytes, { }, false });
            }
            if (!complete)
                break;
            const auto checksum_offset_position = stream.tellg();
            if (checksum_offset_position < 0)
                break;
            const auto checksum_offset =
                static_cast<std::uint64_t>(checksum_offset_position);
            if (result.file_size < artifact_checksum_bytes ||
                checksum_offset > result.file_size - artifact_checksum_bytes) {
                break;
            }
            ContentIdentity expected_checksum;
            stream.read(
                reinterpret_cast<char*>(expected_checksum.digest.data()),
                static_cast<std::streamsize>(expected_checksum.digest.size()));
            if (!stream)
                break;
            const auto checksum = sha256_file(source->descriptor(),
                segment_offset, checksum_offset - segment_offset);
            if (!checksum || *checksum != expected_checksum)
                break;
            result.entries.insert(result.entries.end(), segment_entries.begin(),
                segment_entries.end());
            result.valid_bytes = checksum_offset + artifact_checksum_bytes;
        }
        return result;
    }

    [[nodiscard]] std::optional<std::shared_ptr<const BlockArtifact>>
    read_artifact_at(const std::filesystem::path& path, std::uint64_t offset,
        std::uint64_t expected_bytes,
        const ContentIdentity* expected_checksum = nullptr)
    {
        if (offset > static_cast<std::uint64_t>(
                         std::numeric_limits<std::streamoff>::max()) ||
            expected_bytes >
                std::numeric_limits<std::uint64_t>::max() - offset) {
            return std::nullopt;
        }
        auto source = ArtifactReadHandle::open(path);
        if (!source)
            return std::nullopt;
        if (expected_checksum != nullptr) {
            const auto actual_checksum =
                sha256_file(source->descriptor(), offset, expected_bytes);
            if (!actual_checksum || *actual_checksum != *expected_checksum) {
                return std::nullopt;
            }
        }
        auto stream = source->stream();
        if (!stream)
            return std::nullopt;
        stream.seekg(static_cast<std::streamoff>(offset));
        if (!stream)
            return std::nullopt;

        const auto key = read_key(stream);
        const auto ir_size = read_u32(stream);
        const auto relocation_count = read_u32(stream);
        const auto exit_count = read_u32(stream);
        const auto dependency_count = read_u32(stream);
        const auto constant_dependency_count = read_u32(stream);
        const auto instruction_count = read_u32(stream);
        const auto translation_nanoseconds = read_u64(stream);
        if (!key || !ir_size || !relocation_count || !exit_count ||
            !dependency_count || !constant_dependency_count ||
            !instruction_count || !translation_nanoseconds ||
            *relocation_count > maximum_metadata_entries ||
            *exit_count > maximum_metadata_entries ||
            *dependency_count > maximum_metadata_entries ||
            *constant_dependency_count > maximum_metadata_entries) {
            return std::nullopt;
        }

        const auto ir = read_bytes(stream, *ir_size);
        if (!ir)
            return std::nullopt;
        JitArtifactData data;
        data.normalized_ir = *ir;
        data.instruction_count = *instruction_count;
        data.translation_nanoseconds = *translation_nanoseconds;
        data.relocation_targets.reserve(*relocation_count);
        for (std::uint32_t index = 0; index < *relocation_count; ++index) {
            const auto target = read_u64(stream);
            if (!target)
                return std::nullopt;
            data.relocation_targets.push_back(*target);
        }
        data.exit_locations.reserve(*exit_count);
        for (std::uint32_t index = 0; index < *exit_count; ++index) {
            const auto location = read_u64(stream);
            if (!location)
                return std::nullopt;
            data.exit_locations.push_back(*location);
        }
        data.code_dependencies.reserve(*dependency_count);
        for (std::uint32_t index = 0; index < *dependency_count; ++index) {
            const auto address = read_u32(stream);
            const auto size = read_u32(stream);
            JitCodeDependency dependency;
            if (!address || !size || *size == 0 ||
                !read_identity(stream, dependency.content_identity) ||
                !read_identity(stream, dependency.layout_identity)) {
                return std::nullopt;
            }
            dependency.address = *address;
            dependency.size = *size;
            data.code_dependencies.push_back(std::move(dependency));
        }
        data.constant_dependencies.reserve(*constant_dependency_count);
        for (std::uint32_t index = 0; index < *constant_dependency_count;
            ++index) {
            const auto address = read_u32(stream);
            const auto size = read_u32(stream);
            const auto value = read_u64(stream);
            JitConstantDependency dependency;
            if (!address || !size || *size == 0 || !value ||
                !read_identity(stream, dependency.content_identity) ||
                !read_identity(stream, dependency.layout_identity)) {
                return std::nullopt;
            }
            dependency.address = *address;
            dependency.size = *size;
            dependency.value = *value;
            data.constant_dependencies.push_back(std::move(dependency));
        }
        const auto actual_bytes = serialized_artifact_bytes(data);
        const auto end = stream.tellg();
        if (!actual_bytes || *actual_bytes != expected_bytes || end < 0 ||
            static_cast<std::uint64_t>(end) != offset + expected_bytes) {
            return std::nullopt;
        }
        return std::make_shared<const BlockArtifact>(
            *key, std::move(data));
    }

    struct CompactionProgress {
        JitArtifactCompactionResult* result { };
        std::uint64_t bytes_written { };
        std::uint64_t records_written { };
    };

    struct CompactionPhaseTimer {
        JitArtifactCompactionResult* result { };
        std::uint64_t JitArtifactCompactionResult::* field { };
        std::chrono::steady_clock::time_point started {
            std::chrono::steady_clock::now()
        };

        ~CompactionPhaseTimer()
        {
            if (result == nullptr || field == nullptr)
                return;
            result->*field = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - started)
                    .count());
        }
    };

    template <typename Mutex>
    [[nodiscard]] std::optional<std::unique_lock<Mutex>>
    try_lock_cancellable(
        Mutex& mutex, const std::function<bool()>& cancellation_check)
    {
        if (!cancellation_check) {
            return std::unique_lock<Mutex> { mutex };
        }
        std::unique_lock lock { mutex, std::defer_lock };
        while (!lock.owns_lock()) {
            if (cancellation_check())
                return std::nullopt;
            if (lock.try_lock())
                break;
            std::this_thread::sleep_for(std::chrono::milliseconds { 1 });
        }
        return lock.owns_lock()
                   ? std::optional<std::unique_lock<Mutex>> { std::move(
                         lock) }
                   : std::nullopt;
    }

    bool write_bytes_cancellable(std::ostream& stream, const std::byte* data,
        std::size_t size, const std::function<bool()>& cancellation_check,
        CompactionProgress* progress)
    {
        std::size_t offset = 0;
        while (offset < size) {
            if (cancellation_check && cancellation_check())
                return false;
            const auto chunk =
                std::min<std::size_t>(64U * 1024U, size - offset);
            stream.write(reinterpret_cast<const char*>(data + offset),
                static_cast<std::streamsize>(chunk));
            if (!stream)
                return false;
            if (progress != nullptr) {
                if (progress->bytes_written <=
                    std::numeric_limits<std::uint64_t>::max() - chunk) {
                    progress->bytes_written += chunk;
                } else {
                    progress->bytes_written =
                        std::numeric_limits<std::uint64_t>::max();
                }
            }
            offset += chunk;
        }
        return true;
    }

    bool write_artifact(std::ostream& stream, const BlockArtifact& artifact,
        const std::function<bool()>& cancellation_check = { },
        CompactionProgress* progress = nullptr)
    {
        if (!serialized_artifact_bytes(artifact.data))
            return false;
        write_key(stream, artifact.key);
        write_u32(stream,
            static_cast<std::uint32_t>(artifact.data.normalized_ir.size()));
        write_u32(stream, static_cast<std::uint32_t>(
                              artifact.data.relocation_targets.size()));
        write_u32(stream,
            static_cast<std::uint32_t>(artifact.data.exit_locations.size()));
        write_u32(stream,
            static_cast<std::uint32_t>(artifact.data.code_dependencies.size()));
        write_u32(stream, static_cast<std::uint32_t>(
                              artifact.data.constant_dependencies.size()));
        write_u32(stream, artifact.data.instruction_count);
        write_u64(stream, artifact.data.translation_nanoseconds);
        if (!write_bytes_cancellable(stream, artifact.data.normalized_ir.data(),
                artifact.data.normalized_ir.size(), cancellation_check,
                progress)) {
            return false;
        }
        for (std::size_t index = 0;
            index < artifact.data.relocation_targets.size(); ++index) {
            if ((index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return false;
            }
            const auto target = artifact.data.relocation_targets[index];
            write_u64(stream, target);
        }
        for (std::size_t index = 0; index < artifact.data.exit_locations.size();
            ++index) {
            if ((index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return false;
            }
            const auto location = artifact.data.exit_locations[index];
            write_u64(stream, location);
        }
        for (std::size_t index = 0;
            index < artifact.data.code_dependencies.size(); ++index) {
            if ((index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return false;
            }
            const auto& dependency = artifact.data.code_dependencies[index];
            write_u32(stream, dependency.address);
            write_u32(stream, dependency.size);
            write_identity(stream, dependency.content_identity);
            write_identity(stream, dependency.layout_identity);
        }
        for (std::size_t index = 0;
            index < artifact.data.constant_dependencies.size(); ++index) {
            if ((index % 64U) == 0U && cancellation_check &&
                cancellation_check()) {
                return false;
            }
            const auto& dependency = artifact.data.constant_dependencies[index];
            write_u32(stream, dependency.address);
            write_u32(stream, dependency.size);
            write_u64(stream, dependency.value);
            write_identity(stream, dependency.content_identity);
            write_identity(stream, dependency.layout_identity);
        }
        return static_cast<bool>(stream);
    }

    struct IndexedSegmentPlan {
        CompactIndexLayout index_layout;
        std::vector<std::uint64_t> record_bytes;
        std::uint64_t index_offset { };
        std::uint64_t index_bytes { };
        std::uint64_t segment_bytes { };
    };

    [[nodiscard]] std::optional<IndexedSegmentPlan> prepare_indexed_segment(
        std::span<const std::shared_ptr<const BlockArtifact>> artifacts)
    {
        if (artifacts.empty() || artifacts.size() > maximum_artifacts) {
            return std::nullopt;
        }
        std::vector<const JitArtifactKey*> keys;
        keys.reserve(artifacts.size());
        for (const auto& artifact : artifacts) {
            if (!artifact)
                return std::nullopt;
            keys.push_back(&artifact->key);
        }
        auto layout = build_compact_index_layout(keys);
        if (!layout)
            return std::nullopt;
        const auto encoded_bytes = layout->serialized_bytes();
        if (!encoded_bytes ||
            *encoded_bytes > std::numeric_limits<std::uint64_t>::max()) {
            return std::nullopt;
        }

        IndexedSegmentPlan result;
        result.index_layout = std::move(*layout);
        result.record_bytes.reserve(artifacts.size());
        result.index_offset = artifact_segment_header_bytes;
        for (const auto& artifact : artifacts) {
            const auto serialized = serialized_artifact_bytes(artifact->data);
            if (!serialized ||
                *serialized > std::numeric_limits<std::uint64_t>::max()) {
                return std::nullopt;
            }
            const auto bytes = static_cast<std::uint64_t>(*serialized);
            if (bytes > std::numeric_limits<std::uint64_t>::max() -
                            result.index_offset) {
                return std::nullopt;
            }
            result.index_offset += bytes;
            result.record_bytes.push_back(bytes);
        }
        result.index_bytes = static_cast<std::uint64_t>(*encoded_bytes);
        if (result.index_bytes > std::numeric_limits<std::uint64_t>::max() -
                                     result.index_offset ||
            artifact_segment_footer_bytes >
                std::numeric_limits<std::uint64_t>::max() -
                    result.index_offset - result.index_bytes) {
            return std::nullopt;
        }
        result.segment_bytes = result.index_offset + result.index_bytes +
                               artifact_segment_footer_bytes;
        return result;
    }

    struct IndexedSegmentWrite {
        std::uint64_t end { };
        std::vector<SnapshotArtifactEntry> entries;
    };

    [[nodiscard]] std::optional<IndexedSegmentWrite> append_indexed_segment(
        const std::filesystem::path& path, std::uint64_t segment_offset,
        std::span<const std::shared_ptr<const BlockArtifact>> artifacts,
        const IndexedSegmentPlan& plan, bool initialize,
        const std::atomic<bool>* cancel)
    {
        const auto cancelled = [cancel] {
            return cancel != nullptr && cancel->load(std::memory_order_acquire);
        };
        if (cancelled() || artifacts.empty() ||
            artifacts.size() != plan.record_bytes.size() ||
            plan.index_layout.references.size() != artifacts.size() ||
            segment_offset > std::numeric_limits<std::uint64_t>::max() -
                                 plan.segment_bytes) {
            return std::nullopt;
        }
        const auto journal_end = segment_offset + plan.segment_bytes;
        if (journal_end > static_cast<std::uint64_t>(
                              std::numeric_limits<std::streamoff>::max())) {
            return std::nullopt;
        }

        std::ofstream stream { path, std::ios::binary |
            (initialize ? std::ios::trunc : std::ios::app) };
        if (!stream)
            return std::nullopt;
        if (initialize)
            stream.write(artifact_append_magic_v3.data(),
                static_cast<std::streamsize>(artifact_append_magic_v3.size()));
        const auto position = stream.tellp();
        if (position < 0 ||
            static_cast<std::uint64_t>(position) != segment_offset) {
            return std::nullopt;
        }
        stream.write(artifact_segment_magic.data(),
            static_cast<std::streamsize>(artifact_segment_magic.size()));
        write_u64(stream, plan.segment_bytes);
        write_u64(stream, plan.index_offset);
        write_u64(stream, plan.index_bytes);
        write_u32(stream, static_cast<std::uint32_t>(artifacts.size()));

        IndexedSegmentWrite result;
        result.end = journal_end;
        result.entries.reserve(artifacts.size());
        std::uint64_t record_offset =
            segment_offset + artifact_segment_header_bytes;
        for (std::size_t index = 0; index < artifacts.size(); ++index) {
            if (cancelled() || !write_artifact(stream, *artifacts[index])) {
                return std::nullopt;
            }
            result.entries.push_back(
                SnapshotArtifactEntry { artifacts[index]->key, record_offset,
                    plan.record_bytes[index], { } });
            record_offset += plan.record_bytes[index];
        }
        const auto absolute_index_offset = segment_offset + plan.index_offset;
        stream.flush();
        if (!stream || record_offset != absolute_index_offset ||
            stream.tellp() !=
                static_cast<std::streamoff>(absolute_index_offset)) {
            return std::nullopt;
        }

        for (auto& entry : result.entries) {
            if (cancelled())
                return std::nullopt;
            const auto checksum =
                sha256_file(path, entry.offset, entry.serialized_bytes);
            if (!checksum)
                return std::nullopt;
            entry.checksum = *checksum;
        }
        if (cancelled())
            return std::nullopt;
        const auto encoded_index =
            encode_compact_index(plan.index_layout, result.entries);
        if (!encoded_index || encoded_index->size() != plan.index_bytes) {
            return std::nullopt;
        }
        stream.write(reinterpret_cast<const char*>(encoded_index->data()),
            static_cast<std::streamsize>(encoded_index->size()));
        stream.write(artifact_segment_footer_magic.data(),
            static_cast<std::streamsize>(artifact_segment_footer_magic.size()));
        write_u64(stream, plan.segment_bytes);
        write_identity(stream, sha256(*encoded_index));
        stream.flush();
        if (!stream ||
            stream.tellp() != static_cast<std::streamoff>(journal_end)) {
            return std::nullopt;
        }
        stream.close();
        if (!stream)
            return std::nullopt;
        return result;
    }

    bool copy_disk_record(std::istream& source, std::ostream& destination,
        std::uint64_t offset, std::uint64_t byte_count,
        const std::function<bool()>& cancellation_check = { },
        CompactionProgress* progress = nullptr)
    {
        if (offset > static_cast<std::uint64_t>(
                         std::numeric_limits<std::streamoff>::max()) ||
            byte_count > static_cast<std::uint64_t>(
                             std::numeric_limits<std::streamsize>::max())) {
            return false;
        }
        source.clear();
        source.seekg(static_cast<std::streamoff>(offset));
        if (!source)
            return false;
        std::array<char, 64U * 1024U> buffer { };
        auto remaining = byte_count;
        while (remaining != 0U) {
            if (cancellation_check && cancellation_check())
                return false;
            const auto requested =
                std::min<std::uint64_t>(remaining, buffer.size());
            source.read(buffer.data(), static_cast<std::streamsize>(requested));
            if (source.gcount() != static_cast<std::streamsize>(requested)) {
                return false;
            }
            destination.write(
                buffer.data(), static_cast<std::streamsize>(requested));
            if (!destination)
                return false;
            if (progress != nullptr) {
                if (progress->bytes_written <=
                    std::numeric_limits<std::uint64_t>::max() - requested) {
                    progress->bytes_written += requested;
                } else {
                    progress->bytes_written =
                        std::numeric_limits<std::uint64_t>::max();
                }
            }
            remaining -= requested;
        }
        return true;
    }

    class TemporaryPathCleanup {
    public:
        explicit TemporaryPathCleanup(
            JitArtifactCompactionResult* result = nullptr)
            : result_ { result }
        {
        }
        TemporaryPathCleanup(const TemporaryPathCleanup&) = delete;
        TemporaryPathCleanup& operator=(const TemporaryPathCleanup&) = delete;
        ~TemporaryPathCleanup()
        {
            if (path_.empty())
                return;
            const auto cleanup_started = std::chrono::steady_clock::now();
            if (result_ != nullptr) {
                result_->temporary_cleanup_attempted = true;
                ++result_->temporary_cleanup_attempts;
            }
            std::error_code error;
            std::filesystem::remove(path_, error);
            if (result_ == nullptr)
                return;
            const auto cleanup_elapsed = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - cleanup_started)
                    .count());
            result_->cleanup_nanoseconds =
                result_->cleanup_nanoseconds >
                        std::numeric_limits<std::uint64_t>::max() -
                            cleanup_elapsed
                    ? std::numeric_limits<std::uint64_t>::max()
                    : result_->cleanup_nanoseconds + cleanup_elapsed;
            if (error) {
                result_->temporary_cleanup_failed = true;
                ++result_->temporary_cleanup_failures;
                result_->temporary_cleanup = false;
                return;
            }
            std::error_code residue_error;
            const auto residue = std::filesystem::exists(path_, residue_error);
            if (residue_error || residue) {
                result_->temporary_residue_found = true;
                result_->temporary_cleanup_failed = true;
                ++result_->temporary_residues;
                ++result_->temporary_cleanup_failures;
                result_->temporary_cleanup = false;
                return;
            }
            result_->temporary_cleanup_succeeded = true;
            ++result_->temporary_cleanup_successes;
            result_->temporary_cleanup = true;
        }

        void set(std::filesystem::path path) { path_ = std::move(path); }
        void release() noexcept { path_.clear(); }

    private:
        std::filesystem::path path_;
        JitArtifactCompactionResult* result_ { };
    };

    bool write_hotset_contents(const std::filesystem::path& path,
        const std::vector<const JitArtifactKey*>& keys,
        const ContentIdentity& snapshot_id,
        const std::function<bool()>& cancellation_check = { },
        CompactionProgress* progress = nullptr) noexcept
    {
        try {
            if (keys.size() > maximum_hotset_entries || snapshot_id.empty()) {
                return false;
            }
            const auto parent = path.parent_path();
            if (!parent.empty())
                std::filesystem::create_directories(parent);

            std::ostringstream body { std::ios::out | std::ios::binary };
            body.write(artifact_hotset_magic_v2.data(),
                static_cast<std::streamsize>(artifact_hotset_magic_v2.size()));
            write_u32(body, artifact_hotset_schema_v2);
            write_identity(body, snapshot_id);
            write_u32(body, static_cast<std::uint32_t>(keys.size()));
            for (std::size_t index = 0; index < keys.size(); ++index) {
                if ((index % 256U) == 0U && cancellation_check &&
                    cancellation_check()) {
                    return false;
                }
                const auto* key = keys[index];
                if (key == nullptr)
                    return false;
                write_key(body, *key);
            }
            if (!body)
                return false;
            const auto encoded = body.view();

            std::ofstream stream { path, std::ios::binary | std::ios::trunc };
            if (!stream)
                return false;
            if (!write_bytes_cancellable(stream,
                    reinterpret_cast<const std::byte*>(encoded.data()),
                    encoded.size(), cancellation_check, progress)) {
                return false;
            }
            if (cancellation_check && cancellation_check())
                return false;
            const auto checksum = sha256(std::as_bytes(std::span { encoded }));
            if (cancellation_check && cancellation_check())
                return false;
            write_identity(stream, checksum);
            stream.flush();
            stream.close();
            return static_cast<bool>(stream);
        } catch (...) {
            return false;
        }
    }

    bool write_hotset_file(const std::filesystem::path& path,
        const std::vector<const JitArtifactKey*>& keys,
        const ContentIdentity& snapshot_id)
    {
        const auto temporary = std::filesystem::path {
            path.string() + ".tmp-" +
            std::to_string(std::hash<std::thread::id> { }(
                std::this_thread::get_id())) +
            "-" +
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count())
        };
        TemporaryPathCleanup cleanup;
        cleanup.set(temporary);
        if (!write_hotset_contents(temporary, keys, snapshot_id))
            return false;
        std::error_code error;
        std::filesystem::rename(temporary, path, error);
        if (error)
            return false;
        cleanup.release();
        return true;
    }

} // namespace

std::size_t JitArtifactKeyHash::prefix(const JitArtifactKey& key) noexcept
{
    auto invariant = key;
    invariant.location_descriptor = 0;
    invariant.guest_pc = 0;
    invariant.thumb = false;
    // Fold all invariant words in parallel. with_location supplies the
    // final avalanche. Collisions still compare the entire original key.
    using Words = std::array<std::uint64_t, sizeof(invariant) / sizeof(std::uint64_t)>;
    const auto words = std::bit_cast<Words>(invariant);
    static_assert(words.size() % 4 == 0);
    constexpr std::uint64_t multiplier = 0x9e3779b97f4a7c15ULL;
    std::array<std::uint64_t, 4> lanes {};
    for (std::size_t i = 0; i < words.size(); i += lanes.size()) {
        for (std::size_t j = 0; j < lanes.size(); ++j)
            lanes[j] = (lanes[j] ^ words[i + j]) * multiplier;
    }
    return static_cast<std::size_t>(lanes[0] ^ std::rotl(lanes[1], 13) ^
        std::rotl(lanes[2], 31) ^ std::rotl(lanes[3], 47));
}

std::size_t JitArtifactKeyHash::operator()(
    const JitArtifactKey& key) const noexcept
{
    return with_location(prefix(key), key.location_descriptor);
}

#if defined(__ANDROID__)
// Only immutable import inputs survive a session. The normal resident table
// owns active recency/admission; this pool is consulted only after its miss.
class JitNativeSessionPool {
public:
    static constexpr std::size_t maximum_bytes = 128U * 1024U * 1024U;

    static void begin() noexcept
    {
        auto& generation = registry().generation;
        auto current = generation.load(std::memory_order_relaxed);
        while ((current & 1U) != 0U &&
               !generation.compare_exchange_weak(current, current + 1U,
                   std::memory_order_release, std::memory_order_relaxed)) { }
    }

    static void suspend() noexcept
    {
        auto& generation = registry().generation;
        auto current = generation.load(std::memory_order_relaxed);
        while ((current & 1U) == 0U &&
               !generation.compare_exchange_weak(current, current + 1U,
                   std::memory_order_release, std::memory_order_relaxed)) { }
    }

    static void reclaim() noexcept
    {
        auto& state = registry();
        std::shared_ptr<JitNativeSessionPool> retired;
        {
            const std::lock_guard lock { state.mutex };
            if (state.pool && !state.pool->current())
                retired = std::move(state.pool);
        }
        if (retired)
            retired->release();
    }

    static std::shared_ptr<JitNativeSessionPool> acquire(
        const std::filesystem::path& container, std::size_t requested_bytes) noexcept
    {
        auto& state = registry();
        const auto budget = std::min(requested_bytes, maximum_bytes);
        try {
            for (;;) {
                std::shared_ptr<JitNativeSessionPool> retired;
                std::unique_lock lock { state.mutex };
                if (state.owner_active)
                    return {};
                const auto generation = state.generation.load(std::memory_order_acquire);
                if (state.pool && (budget == 0U || !state.pool->current() ||
                        state.container != container ||
                        state.pool->budget_ > budget || !state.pool->available())) {
                    retired = std::move(state.pool);
                    lock.unlock();
                    retired->release();
                    continue;
                }
                if (budget == 0U || (generation & 1U) != 0U || container.empty())
                    return {};
                if (!state.pool) {
                    auto pool = std::make_shared<JitNativeSessionPool>(generation, budget);
                    if (pool->bytes_ > budget)
                        return {};
                    if (!pool->current())
                        return {};
                    state.container = container;
                    state.pool = std::move(pool);
                }
                state.owner_active = true;
                return state.pool;
            }
        } catch (const std::bad_alloc&) {
            // Failure to allocate optional retention leaves ordinary JIT intact.
            return {};
        }
    }

    JitNativeSessionPool(std::uint64_t generation, std::size_t budget)
        : generation_ { generation }, budget_ { budget }
    {
        auto count = maximum_slots;
        const auto metadata_bytes = [](std::size_t value) {
            return sizeof(JitNativeSessionPool) + 2U * sizeof(void*) +
                   value * (sizeof(Slot) + 2U * sizeof(std::uint32_t));
        };
        while (count > 1024U && metadata_bytes(count) > budget / 16U)
            count /= 2U;
        slots_.resize(count);
        index_.resize(count * 2U, no_slot);
        bytes_ = sizeof(JitNativeSessionPool) + 2U * sizeof(void*) +
                 slots_.capacity() * sizeof(Slot) +
                 index_.capacity() * sizeof(std::uint32_t);
    }

    [[nodiscard]] bool capturing() const noexcept
    {
        return capture_open_.load(std::memory_order_acquire) && current();
    }

    void offer(const std::shared_ptr<const BlockArtifact>& artifact,
        std::size_t hash) noexcept
    {
        if (!capturing() || !eligible(*artifact))
            return;
        const std::lock_guard lock { mutex_ };
        if (!capturing() || find(artifact->key, hash) != no_slot)
            return;
        const auto charge = footprint(*artifact);
        if (entries_ == slots_.size() || charge > budget_ - bytes_) {
            capture_open_.store(false, std::memory_order_release);
            return;
        }
        const auto id = static_cast<std::uint32_t>(entries_);
        slots_[id] = Slot { artifact, hash };
        auto bucket = hash & (index_.size() - 1U);
        while (index_[bucket] != no_slot)
            bucket = (bucket + 1U) & (index_.size() - 1U);
        index_[bucket] = id;
        bytes_ += charge;
        ++entries_;
        // An eviction can be needed by another VM in this very boot. The
        // slot already owns the complete immutable template under this lock.
        if (entries_ == 1U)
            has_entries_.store(true, std::memory_order_release);
    }

    [[nodiscard]] std::shared_ptr<const BlockArtifact> lookup(
        const JitArtifactKey& key, std::size_t hash) const
    {
        if (!available())
            return {};
        const std::lock_guard lock { mutex_ };
        if (!available())
            return {};
        const auto id = find(key, hash);
        return id == no_slot ? nullptr : slots_[id].artifact;
    }

    [[nodiscard]] bool available() const noexcept
    {
        return has_entries_.load(std::memory_order_acquire) && current();
    }

    void finish() noexcept
    {
        {
            const std::lock_guard lock { mutex_ };
            capture_open_.store(false, std::memory_order_release);
        }
        auto& state = registry();
        const std::lock_guard lock { state.mutex };
        state.owner_active = false;
    }

private:
    static constexpr std::uint32_t no_slot = UINT32_MAX;
    static constexpr std::size_t maximum_slots = 524288U;
    struct Slot {
        std::shared_ptr<const BlockArtifact> artifact;
        std::size_t hash {};
    };
    struct Registry {
        std::mutex mutex;
        // Odd epochs suspend retention, even epochs belong to a foreground
        // reservation. A normal completed session leaves the epoch unchanged.
        std::atomic<std::uint64_t> generation { 1U };
        std::filesystem::path container;
        std::shared_ptr<JitNativeSessionPool> pool;
        bool owner_active {};
    };
    static Registry& registry() noexcept
    {
        static Registry state;
        return state;
    }
    [[nodiscard]] bool current() const noexcept
    {
        return generation_ == registry().generation.load(std::memory_order_acquire);
    }
    [[nodiscard]] std::size_t retained_bytes() const
    {
        const std::lock_guard lock { mutex_ };
        return bytes_;
    }
    [[nodiscard]] static bool eligible(const BlockArtifact& artifact) noexcept
    {
        return artifact.data.native_only() &&
               artifact.data.constant_dependencies.empty() &&
               artifact.data.code_dependency_count() == 1U;
    }
    [[nodiscard]] static std::size_t footprint(const BlockArtifact& artifact) noexcept
    {
        const auto& data = artifact.data;
        // Explicit object/control-block allowances and buffer capacities.
        // Native MemoryFootprint also conservatively charges shared link maps.
        return sizeof(BlockArtifact) + 2U * sizeof(void*) +
               data.normalized_ir.capacity() * sizeof(std::byte) +
               data.relocation_targets.capacity() * sizeof(std::uint64_t) +
               data.exit_locations.capacity() * sizeof(std::uint64_t) +
               data.code_dependencies.capacity() * sizeof(JitCodeDependency) +
               data.constant_dependencies.capacity() * sizeof(JitConstantDependency) +
               data.native_template->MemoryFootprint() + 4U * sizeof(void*);
    }
    [[nodiscard]] std::uint32_t find(
        const JitArtifactKey& key, std::size_t hash) const noexcept
    {
        auto bucket = hash & (index_.size() - 1U);
        for (;;) {
            const auto id = index_[bucket];
            if (id == no_slot)
                return no_slot;
            if (slots_[id].hash == hash && slots_[id].artifact->key == key)
                return id;
            bucket = (bucket + 1U) & (index_.size() - 1U);
        }
    }
    void release() noexcept
    {
        std::vector<Slot> retired_slots;
        std::vector<std::uint32_t> retired_index;
        {
            const std::lock_guard lock { mutex_ };
            capture_open_.store(false, std::memory_order_release);
            has_entries_.store(false, std::memory_order_release);
            slots_.swap(retired_slots);
            index_.swap(retired_index);
            bytes_ = entries_ = 0U;
        }
        // Native payload destructors can release hundreds of MiB. Never run
        // them while holding either the pool mutex or the registry mutex.
    }

    const std::uint64_t generation_;
    const std::size_t budget_;
    mutable std::mutex mutex_;
    std::vector<Slot> slots_;
    std::vector<std::uint32_t> index_;
    std::size_t bytes_ {}, entries_ {};
    std::atomic<bool> capture_open_ { true };
    std::atomic<bool> has_entries_ {};
};
#endif

void JitArtifactStore::begin_native_session_retention() noexcept
{
#if defined(__ANDROID__)
    JitNativeSessionPool::begin();
#endif
}

void JitArtifactStore::suspend_native_session_retention() noexcept
{
#if defined(__ANDROID__)
    JitNativeSessionPool::suspend();
#endif
}

void JitArtifactStore::reclaim_native_session_retention() noexcept
{
#if defined(__ANDROID__)
    JitNativeSessionPool::reclaim();
#endif
}

void JitArtifactLimits::bound_native_residency(std::size_t indexed_records) noexcept
{
    // Once the indexed working set would exceed the hot LRU even without
    // payloads, rely on authenticated group reads for colder templates.
    // Keeping evictions in the session pool would defeat the resident cap.
    constexpr std::size_t hot_bytes = 16U * 1024U * 1024U;
    if (indexed_records <= hot_bytes / sizeof(BlockArtifact))
        return;
    if (!resident_bytes || resident_bytes > hot_bytes)
        resident_bytes = hot_bytes;
    native_session_bytes = 0;
}

JitArtifactStore::JitArtifactStore(
    std::filesystem::path persistence_path, JitArtifactLimits limits)
    : limits_ { std::move(limits) }
    , persistence_path_ { std::move(persistence_path) }
{
    const auto initialization_started = std::chrono::steady_clock::now();
#if defined(__ANDROID__) || defined(ILEMU_NATIVE_CACHE_TESTING)
    native_cache_namespace_ = persistence_path_;
#endif
#if defined(__ANDROID__)
    const auto native_session_container = persistence_path_;
#endif
    bool persistence_ready = false;
    if (!persistence_path_.empty() && limits_.persistence_enabled) {
        persistence_path_ = current_snapshot_path(persistence_path_);
        persistence_ready = load(persistence_path_);
        if (!persistence_ready) {
            persistence_ready = save(persistence_path_);
        }
    }
#if defined(__ANDROID__) || defined(ILEMU_NATIVE_CACHE_TESTING)
    if (limits_.persistence_enabled) {
        auto native_budget = limits_.persistence_bytes;
        bool available = true;
        if (native_budget != 0U) {
            std::uintmax_t portable_bytes{};
            for (const auto& path : {persistence_path_, append_path_for(persistence_path_), hotset_path_for(persistence_path_),
                     std::filesystem::path{persistence_path_.string() + ".writer.lock"}}) {
                if (persistence_path_.empty()) break;
                std::error_code error;
                const auto bytes = std::filesystem::file_size(path, error);
                if (error == std::errc::no_such_file_or_directory) continue;
                if (error || bytes > native_budget - portable_bytes) {
                    available = false; break;
                }
                portable_bytes += bytes;
            }
            // The native cache partitions its entire allowance, including
            // both manifests and temporary publication files.
            if (!available || portable_bytes >= native_budget) {
                available = false;
            } else {
                native_budget -= static_cast<std::size_t>(portable_bytes);
                available = native_budget >= JitNativeCache::minimum_quota_bytes;
            }
        }
        if (available)
            native_persistent_cache_ = JitNativeCache::open(
                native_cache_namespace_, native_budget, limits_.resident_bytes);
        else
            native_portable_reservation_ = JitNativeCache::reserve_portable_namespace(native_cache_namespace_);
        if (native_persistent_cache_) {
            const auto records = native_persistent_cache_->indexed_records();
            has_native_pack_records_ = records != 0;
            limits_.bound_native_residency(records);
            std::fprintf(stderr, "[jit-native-cache] resident-budget=%zu session-budget=%zu\n",
                limits_.resident_bytes, limits_.native_session_bytes);
        }
    }
#endif
    stats_.initialization_nanoseconds = static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now() - initialization_started)
            .count());
    writeback_disabled_ = !persistence_ready || limits_.writeback_bytes == 0U;
    background_worker_started_ = true;
    writeback_thread_ = std::thread { [this] { writeback_loop(); } };
#if defined(__ANDROID__)
    // Bind only after throwing initialization has completed, so a failed store
    // constructor cannot leave a live session owner in the process registry.
    native_session_pool_ = JitNativeSessionPool::acquire(
        native_session_container, limits_.native_session_bytes);
#endif
}

JitArtifactStore::~JitArtifactStore()
{
    {
        const std::lock_guard lock { mutex_ };
        writeback_stopping_ = true;
        stats_.background_prepare_unused += background_prepared_.size();
        background_prepare_queue_.clear();
        background_prepare_pending_.clear();
        background_prepared_.clear();
        background_prepared_order_.clear();
        stats_.background_prepare_queue_entries = 0U;
        stats_.background_prepared_entries = 0U;
    }
    writeback_condition_.notify_all();
    if (writeback_thread_.joinable())
        writeback_thread_.join();
    static_cast<void>(save());
#if defined(__ANDROID__)
    if (native_session_pool_) {
        const std::lock_guard lock { mutex_ };
        if (native_session_pool_->capturing()) {
            for (auto* slot = artifacts_.front(); slot; slot = artifacts_.next(slot))
                native_session_pool_->offer(slot->second.artifact, slot->hash);
        }
        native_session_pool_->finish();
    }
#endif
}

void JitArtifactStore::note_artifact_pc_locked(std::uint32_t pc) const noexcept
{
    const auto index = pc_index(pc);
    auto& word = artifact_pcs_[index / 64U];
    const auto bits = word.load(std::memory_order_relaxed);
    const auto bit = std::uint64_t { 1 } << (index % 64U);
    if (!(bits & bit))
        word.store(bits | bit, std::memory_order_release);
}

bool JitArtifactStore::has_external_native_records() const noexcept
{
    // The pack's startup index is immutable. An open writer alone cannot
    // supply a template, but a retained session can gain entries on eviction.
#if defined(__ANDROID__)
    if (native_session_pool_ && native_session_pool_->available())
        return true;
#endif
    return has_native_pack_records_;
}

JitArtifactLookup JitArtifactStore::lookup(const JitArtifactKey& key,
    JitArtifactRetention retention, bool allow_disk_payload) const
{
    return lookup(key, retention, allow_disk_payload, {});
}

JitArtifactLookup JitArtifactStore::lookup(const JitArtifactKey& key,
    JitArtifactRetention retention, bool allow_disk_payload,
    const std::shared_ptr<JitArtifactLookupToken>& receipt,
    bool admit_native_pack_to_resident) const
{
    if (reject_absent_pc(key.guest_pc))
        return {};
    return lookup_hashed(key, JitArtifactKeyHash {}(key), retention, allow_disk_payload,
        receipt, admit_native_pack_to_resident);
}

JitArtifactLookup JitArtifactStore::lookup_hashed(const JitArtifactKey& key,
    std::size_t hash, JitArtifactRetention retention, bool allow_disk_payload,
    const std::shared_ptr<JitArtifactLookupToken>& receipt, bool admit_native_pack) const
{
    const ResidentKey resident_key { &key, hash };
    auto& shard = artifacts_.shard(resident_key);
    const bool boot = retention == JitArtifactRetention::BootWorkingSet;
    auto fallback = LookupFallback::Catalog;
    if (shard.may_contain(hash)) {
        std::shared_lock lock { shard.mutex };
        if (const auto* resident = shard.find(resident_key)) {
            const auto& entry = resident->second;
            if (!entry.disk_import_pending() && (!boot || entry.retention_ready())) {
                {
                    // A recency credit publishes no payload or metadata.
                    const std::atomic_ref recent { entry.recently_used };
                    if (!recent.load(std::memory_order_relaxed))
                        recent.store(true, std::memory_order_relaxed);
                }
                // Pin only the immutable payload. Counters and the caller's
                // receipt are independent of the slot's lifetime.
                auto artifact = entry.artifact;
                lock.unlock();
                artifacts_.local_counters().hits.fetch_add(1, std::memory_order_relaxed);
                return { std::move(artifact), JitArtifactLookupProvenance::MemoryPublished,
                    lookup_token(receipt) };
            }
            fallback = LookupFallback::Resident;
        }
    }
    // A clear group or an exact miss under the shard lock rules out RAM.
    // Check queued ownership before disk membership across writeback handoff,
    // and re-check the shard mask after observing clear disk/writeback flags
    // so a concurrent promotion into RAM cannot slip through.
    if (fallback == LookupFallback::Catalog && !allow_disk_payload &&
        !has_pending_writebacks_.load(std::memory_order_acquire) &&
        (!boot || !has_disk_records_.load(std::memory_order_acquire)) &&
        !shard.may_contain(hash)) {
        if (has_external_native_records()) {
            fallback = LookupFallback::Native;
        } else {
            artifacts_.local_counters().misses.fetch_add(1, std::memory_order_relaxed);
            return {};
        }
    }
    return lookup_slow(resident_key, retention, allow_disk_payload, receipt,
        admit_native_pack, fallback);
}

JitArtifactLookup JitArtifactStore::lookup_slow(const ResidentKey& resident_key,
    JitArtifactRetention retention, bool allow_disk_payload,
    const std::shared_ptr<JitArtifactLookupToken>& receipt,
    bool admit_native_pack_to_resident, LookupFallback fallback) const
{
    const auto& key = *static_cast<const JitArtifactKey*>(resident_key);
    const auto record_disk_hit = [this, &resident_key] {
        ++stats_.disk_hits;
        if (stats_.disk_hit_key_fingerprint_count <
            stats_.disk_hit_key_fingerprints.size()) {
            stats_.disk_hit_key_fingerprints[stats_
                    .disk_hit_key_fingerprint_count++] =
                static_cast<std::uint64_t>(resident_key.hash());
        }
    };
    const auto record_matches = [](const DiskArtifactRecord& left,
                                    const DiskArtifactRecord& right) {
        return left.generation == right.generation &&
               left.offset == right.offset &&
               left.serialized_bytes == right.serialized_bytes &&
               left.append_log == right.append_log &&
               left.checksum_valid == right.checksum_valid &&
               (!left.checksum_valid || left.checksum == right.checksum);
    };
    constexpr unsigned maximum_record_attempts = 3U;
    using Provenance = JitArtifactLookupProvenance;
    const auto make_lookup = [this, &receipt](
                                 std::shared_ptr<const BlockArtifact> artifact,
                                 Provenance source,
                                 bool transient_failure = false) {
        JitArtifactLookup result;
        result.artifact = std::move(artifact);
        result.transient_failure = transient_failure;
        if (!result.artifact)
            return result;
        result.provenance = source;
        switch (result.provenance) {
        case Provenance::MemoryPublished:
            other_memory_hits_.fetch_add(1, std::memory_order_relaxed);
            break;
        case Provenance::NativePack:
            native_pack_lookups_.fetch_add(1, std::memory_order_relaxed);
            break;
        case Provenance::DiskDemand:
            ++stats_.disk_demand_lookups;
            break;
        case Provenance::DiskPrefetched:
            ++stats_.disk_prefetched_lookups;
            break;
        }
        result.token = lookup_token(receipt);
        return result;
    };
    const auto provenance = [](bool disk_hit, bool prefetched) {
        if (!disk_hit)
            return Provenance::MemoryPublished;
        return prefetched ? Provenance::DiskPrefetched : Provenance::DiskDemand;
    };
    // A RAM miss needs no exclusive store access unless we must promote
    // retention or actually admit a decoded template. Both cache owners are
    // fixed for the store lifetime. Never hold the store lock across pack I/O.
    const auto lookup_native = [&]() -> JitArtifactLookup {
#if defined(__ANDROID__)
        if (native_session_pool_) {
            if (auto artifact = native_session_pool_->lookup(key, resident_key.hash())) {
                return make_lookup(std::move(artifact), Provenance::MemoryPublished);
            }
        }
#endif
        if (has_native_pack_records_) {
            auto artifact = native_persistent_cache_->lookup(key, resident_key.hash());
            if (artifact) {
                const std::unique_lock admission { mutex_ };
                if (const auto resident = promote_retention_locked(resident_key, retention);
                    resident != artifacts_.end()) {
                    touch_locked(resident);
                    return make_lookup(resident->second.artifact, Provenance::MemoryPublished);
                }
                if (!admit_native_pack_to_resident) {
                    auto result = make_lookup(std::move(artifact), Provenance::NativePack);
                    result.transient_native_pack = true;
                    return result;
                }
                if (const auto bytes = serialized_artifact_bytes(artifact->data))
                    insert_absent_locked(artifact, resident_key.hash(), *bytes,
                        disk_artifacts_.end(), false, false, retention);
                return make_lookup(std::move(artifact), Provenance::NativePack);
            }
        }
        misses_.fetch_add(1, std::memory_order_relaxed);
        return {};
    };
    other_lookups_.fetch_add(1, std::memory_order_relaxed);
    if (fallback == LookupFallback::Native)
        return lookup_native();
    if (!allow_disk_payload && fallback == LookupFallback::Catalog) {
        // A queued payload wins over a native pack. Recheck residency
        // after changing locks, including concurrent publication/promotion.
        std::shared_lock lock { mutex_ };
        if (!artifacts_.contains(resident_key) &&
            (retention != JitArtifactRetention::BootWorkingSet ||
                (!disk_artifacts_.contains(resident_key) && !pending_writebacks_.contains(resident_key)))) {
            if (const auto pending = pending_writebacks_.find(resident_key);
                pending != pending_writebacks_.end())
                return make_lookup(pending->second.artifact, Provenance::MemoryPublished);
            lock.unlock();
            return lookup_native();
        }
    }
    DiskArtifactRecord record;
    std::filesystem::path source_path;
    std::shared_ptr<DiskReadFlight> flight;
    {
        std::unique_lock lock { mutex_ };
        if (auto artifact = promote_retention_locked(resident_key, retention);
            artifact != artifacts_.end()) {
            const auto disk_hit = artifact->second.disk_import_pending();
            if (disk_hit) {
                record_disk_hit();
            }
            touch_locked(artifact);
            return make_lookup(artifact->second.artifact,
                provenance(disk_hit, artifact->second.startup_prefetched));
        }
        if (const auto pending = pending_writebacks_.find(resident_key);
            pending != pending_writebacks_.end()) {
            return make_lookup(pending->second.artifact, Provenance::MemoryPublished);
        }
        if (!allow_disk_payload) {
            lock.unlock();
            return lookup_native();
        }
        const auto disk_artifact = disk_artifacts_.find(resident_key);
        if (disk_artifact == disk_artifacts_.end() ||
            disk_artifact->second.serialized_bytes >
                std::numeric_limits<std::size_t>::max()) {
            misses_.fetch_add(1, std::memory_order_relaxed);
            return { };
        }
        if (const auto active = disk_read_flights_.find(key);
            active != disk_read_flights_.end()) {
            flight = active->second;
            ++stats_.disk_read_waits;
            flight->condition.wait(
                lock, [&flight] { return flight->complete; });
            auto result = flight->artifact;
            if (!result) {
                misses_.fetch_add(1, std::memory_order_relaxed);
                JitArtifactLookup missed;
                missed.transient_failure = flight->transient_failure;
                return missed;
            }
            if (flight->disk_hit) {
                record_disk_hit();
            }
            bool prefetched = false;
            if (auto resident = promote_retention_locked(resident_key, retention);
                resident != artifacts_.end()) {
                prefetched = resident->second.startup_prefetched;
                touch_locked(resident);
            }
            return make_lookup(std::move(result), provenance(flight->disk_hit, prefetched));
        }
        record = disk_artifact->second;
        source_path = record.append_log ? disk_append_path_ : disk_source_path_;
        flight = std::make_shared<DiskReadFlight>();
        disk_read_flights_.emplace(key, flight);
    }

    const auto finish_locked =
        [this, &key, &flight, &make_lookup, &provenance](
            std::unique_lock<std::shared_mutex>& lock,
            std::shared_ptr<const BlockArtifact> artifact, bool disk_hit,
            bool transient_failure = false, bool prefetched = false) {
            flight->artifact = artifact;
            flight->disk_hit = disk_hit;
            flight->transient_failure = transient_failure;
            flight->complete = true;
            if (const auto active = disk_read_flights_.find(key);
                active != disk_read_flights_.end() &&
                active->second == flight) {
                disk_read_flights_.erase(active);
            }
            auto result = make_lookup(std::move(artifact),
                provenance(disk_hit, prefetched), transient_failure);
            lock.unlock();
            flight->condition.notify_all();
            return result;
        };

    try {
        for (unsigned attempt = 0;; ++attempt) {
            // The per-key flight owns retries while disk latency and
            // deserialization remain outside the global store mutex.
            const auto demand_started = std::chrono::steady_clock::now();
            const auto loaded = read_artifact_at(source_path, record.offset,
                record.serialized_bytes,
                record.checksum_valid ? &record.checksum : nullptr);
            const auto demand_elapsed = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - demand_started)
                    .count());

            std::unique_lock lock { mutex_ };
            ++stats_.demand_payload_disk_loads;
            if (demand_elapsed <=
                std::numeric_limits<std::uint64_t>::max() -
                    stats_.demand_deserialization_nanoseconds) {
                stats_.demand_deserialization_nanoseconds += demand_elapsed;
            } else {
                stats_.demand_deserialization_nanoseconds =
                    std::numeric_limits<std::uint64_t>::max();
            }
            if (auto artifact = promote_retention_locked(resident_key, retention);
                artifact != artifacts_.end()) {
                const auto disk_hit = artifact->second.disk_import_pending();
                if (disk_hit) {
                    record_disk_hit();
                }
                touch_locked(artifact);
                return finish_locked(lock, artifact->second.artifact, disk_hit,
                    false, artifact->second.startup_prefetched);
            }
            if (const auto pending = pending_writebacks_.find(resident_key);
                pending != pending_writebacks_.end()) {
                return finish_locked(lock, pending->second.artifact, false);
            }
            const auto current = disk_artifacts_.find(resident_key);
            if (current == disk_artifacts_.end() ||
                current->second.serialized_bytes >
                    std::numeric_limits<std::size_t>::max()) {
                if (attempt + 1U < maximum_record_attempts)
                    ++stats_.disk_read_retries;
                misses_.fetch_add(1, std::memory_order_relaxed);
                return finish_locked(lock, nullptr, false,
                    attempt + 1U == maximum_record_attempts);
            }
            const auto& current_path = current->second.append_log
                ? disk_append_path_ : disk_source_path_;
            if (!record_matches(current->second, record) ||
                current_path != source_path) {
                if (attempt + 1U < maximum_record_attempts) {
                    ++stats_.disk_read_retries;
                    record = current->second;
                    source_path = current_path;
                    continue;
                }
                misses_.fetch_add(1, std::memory_order_relaxed);
                return finish_locked(lock, nullptr, false, true);
            }
            if (!loaded || (*loaded)->key != key) {
                misses_.fetch_add(1, std::memory_order_relaxed);
                return finish_locked(lock, nullptr, false, true);
            }
            auto artifact = insert_absent_locked(*loaded, resident_key.hash(),
                static_cast<std::size_t>(record.serialized_bytes), current,
                true, false,
                current->second.boot_working_set
                    ? JitArtifactRetention::BootWorkingSet
                    : retention);
            if (artifact == artifacts_.end()) {
                misses_.fetch_add(1, std::memory_order_relaxed);
                return finish_locked(lock, nullptr, false, true);
            }
            record_disk_hit();
            touch_locked(artifact);
            return finish_locked(lock, artifact->second.artifact, true);
        }
    } catch (...) {
        std::unique_lock lock { mutex_ };
        misses_.fetch_add(1, std::memory_order_relaxed);
        return finish_locked(lock, nullptr, false, true);
    }
}

bool JitArtifactStore::queue_background_prepare_locked(
    const JitArtifactKey& key, JitArtifactRetention retention) const
{
    try {
        const auto [pending, inserted] =
            background_prepare_pending_.emplace(key, retention);
        if (!inserted)
            return false;
        try {
            background_prepare_queue_.push_back(key);
        } catch (const std::bad_alloc&) {
            background_prepare_pending_.erase(pending);
            return false;
        }
    } catch (const std::bad_alloc&) {
        return false;
    }
    stats_.background_prepare_queue_entries = background_prepare_pending_.size();
    stats_.background_prepare_queue_peak_entries =
        std::max(stats_.background_prepare_queue_peak_entries,
            stats_.background_prepare_queue_entries);
    return true;
}

JitArtifactBackgroundPrepareResult JitArtifactStore::request_background_prepare(
    const JitArtifactKey& key, JitArtifactRetention retention) const noexcept
{
    try {
        std::unique_lock lock { mutex_, std::try_to_lock };
        if (!lock.owns_lock()) {
            return JitArtifactBackgroundPrepareResult::Unavailable;
        }
        ++stats_.background_prepare_requests;
        if (background_prepared_.contains(key)) {
            return JitArtifactBackgroundPrepareResult::Ready;
        }
        if (background_prepare_pending_.contains(key)) {
            ++stats_.background_prepare_deduplicated;
            return JitArtifactBackgroundPrepareResult::Pending;
        }
        // Native-only entries are consumed directly at a native miss. They
        // have no portable payload for the background deserializer to prepare.
        const ResidentKey resident_key { &key };
        const auto resident = artifacts_.find(resident_key);
        if ((resident == artifacts_.end() ||
                resident->second.artifact->data.native_only()) &&
            !pending_writebacks_.contains(resident_key) && !disk_artifacts_.contains(resident_key)) {
            return resident == artifacts_.end()
                ? JitArtifactBackgroundPrepareResult::ExactMiss
                : JitArtifactBackgroundPrepareResult::Unavailable;
        }
        if (!background_worker_started_ || writeback_stopping_ ||
            background_prepare_pending_.size() >=
                maximum_background_prepare_entries) {
            ++stats_.background_prepare_rejected;
            return JitArtifactBackgroundPrepareResult::Unavailable;
        }
        if (!queue_background_prepare_locked(key, retention))
            return JitArtifactBackgroundPrepareResult::Unavailable;
        lock.unlock();
        writeback_condition_.notify_one();
        return JitArtifactBackgroundPrepareResult::Queued;
    } catch (...) {
        return JitArtifactBackgroundPrepareResult::Unavailable;
    }
}

std::optional<JitArtifactPreparedLookup>
JitArtifactStore::take_background_prepared(
    const JitArtifactKey& key) const noexcept
{
    try {
        std::unique_lock lock { mutex_, std::try_to_lock };
        if (!lock.owns_lock())
            return std::nullopt;
        const auto prepared = background_prepared_.find(key);
        if (prepared == background_prepared_.end())
            return std::nullopt;
        auto result = std::move(prepared->second.prepared);
        background_prepared_order_.erase(prepared->second.order_position);
        background_prepared_.erase(prepared);
        stats_.background_prepared_entries = background_prepared_.size();
        const auto disk = disk_artifacts_.find(key);
        const bool replenish =
            static_cast<bool>(result) && disk != disk_artifacts_.end() &&
            disk->second.boot_working_set && !writeback_stopping_ &&
            background_prepare_pending_.size() <
                maximum_background_prepare_entries;
        if (replenish &&
            queue_background_prepare_locked(key, JitArtifactRetention::BootWorkingSet)) {
            ++stats_.background_prepare_requests;
            lock.unlock();
            writeback_condition_.notify_one();
        }
        return result;
    } catch (...) {
        return std::nullopt;
    }
}

std::shared_ptr<const BlockArtifact> JitArtifactStore::find(
    const JitArtifactKey& key, JitArtifactRetention retention) const
{
    // No completion receipt escapes find(). Keep it on the caller's stack.
    JitArtifactLookupToken token;
    return lookup(key, retention, true, { std::shared_ptr<void> {}, &token }).artifact;
}

JitArtifactStore::ArtifactMap::ArtifactMap()
{
    for (auto& stripe : shards) {
        stripe.buckets.resize(8192U / shard_count);
        stripe.slots.reserve(stripe.buckets.size() / 2U);
    }
}

void JitArtifactStore::ArtifactMap::Shard::update_group(std::size_t hash, bool present) noexcept
{
    const auto group = tag(hash) % group_count;
    if (!present) {
        // After closing the hole, keep the bit if another key in this
        // group remains. Usually the group has just one possible home.
        const auto mask = buckets.size() - 1U;
        for (auto home = group & mask; home < buckets.size(); home += group_count) {
            for (auto i = home; buckets[i].id != none; i = (i + 1U) & mask) {
                if (buckets[i].tag % group_count == group)
                    return;
            }
        }
    }
    auto& word = groups[group / 64];
    const auto bits = word.load(std::memory_order_relaxed);
    const auto bit = std::uint64_t { 1 } << (group % 64);
    word.store(present ? bits | bit : bits & ~bit, std::memory_order_release);
}

void JitArtifactStore::ArtifactMap::Shard::insert_index(Index id) noexcept
{
    const auto key = slots[id].key();
    const auto wanted = tag(key.hash());
    const auto mask = buckets.size() - 1U;
    auto i = wanted & mask;
    while (buckets[i].id != none)
        i = (i + 1U) & mask;
    buckets[i] = { key, wanted, id };
}

void JitArtifactStore::ArtifactMap::Shard::erase_index(std::size_t hash, Index id) noexcept
{
    const auto mask = buckets.size() - 1U;
    auto hole = tag(hash) & mask;
    while (buckets[hole].id != id)
        hole = (hole + 1U) & mask;
    // Close the gap only for probes that cross it, including wraparound.
    // At most half the buckets are occupied, so an empty bucket ends the run.
    for (auto i = (hole + 1U) & mask; buckets[i].id != none; i = (i + 1U) & mask) {
        const auto home = buckets[i].tag & mask;
        if (((hole - home) & mask) < ((i - home) & mask)) {
            buckets[hole] = buckets[i];
            hole = i;
        }
    }
    buckets[hole] = {};
}

void JitArtifactStore::ArtifactMap::unlink(iterator entry) noexcept
{
    const auto older = entry->older;
    const auto newer = entry->newer;
    if (older == none)
        oldest_ = newer;
    else
        slot(older).newer = newer;
    if (newer == none)
        newest_ = older;
    else
        slot(newer).older = older;
    if (first_boot_ == index(entry))
        first_boot_ = newer;
}

void JitArtifactStore::ArtifactMap::append(iterator entry) noexcept
{
    const auto id = index(entry);
    const auto after = entry->second.boot_working_set ? none : first_boot_;
    const auto before = after == none ? newest_ : slot(after).older;
    entry->older = before;
    entry->newer = after;
    if (before == none)
        oldest_ = id;
    else
        slot(before).newer = id;
    if (after == none)
        newest_ = id;
    else
        slot(after).older = id;
    if (entry->second.boot_working_set && first_boot_ == none)
        first_boot_ = id;
}

JitArtifactStore::ArtifactMap::iterator
JitArtifactStore::ArtifactMap::insert_absent(ResidentKey key, ArtifactRecord record)
{
    auto& stripe = shard(key);
    const std::unique_lock lock { stripe.mutex };
    auto& slots = stripe.slots;
    Index id;
    if (stripe.free == none) {
        if (slots.size() == stripe.buckets.size() / 2U) [[unlikely]] {
            // No free slots, so every slot is live. Global LRU IDs stay valid.
            if (slots.size() >= none / (2U * shard_count))
                throw std::bad_alloc {};
            std::vector<Bucket> expanded(stripe.buckets.size() * 2U);
            slots.reserve(stripe.buckets.size());
            stripe.buckets.swap(expanded);
            for (Index live = 0; live < slots.size(); ++live)
                stripe.insert_index(live);
        }
        id = static_cast<Index>(slots.size());
        slots.push_back(Entry { key.hash(), std::move(record) });
    } else {
        id = stripe.free;
        stripe.free = slots[id].newer;
        slots[id] = Entry { key.hash(), std::move(record) };
    }
    auto& entry = slots[id];
    stripe.insert_index(id);
    append(&entry);
    ++size_;
    stripe.update_group(key.hash(), true);
    return &entry;
}

void JitArtifactStore::ArtifactMap::erase(iterator entry) noexcept
{
    // Caller holds both mutex_ and the victim shard exclusively.
    auto& stripe = shards[entry->hash % shard_count];
    const auto id = static_cast<Index>(entry - stripe.slots.data());
    stripe.erase_index(entry->hash, id);
    unlink(entry);
    set_unpersisted(entry, false);
    entry->second.artifact.reset();
    entry->newer = std::exchange(stripe.free, id);
    --size_;
    stripe.update_group(entry->hash, false);
}

void JitArtifactStore::ArtifactMap::touch(iterator entry) noexcept
{
    // The two newest entries in each partition are already hot.
    const auto end = entry->second.boot_working_set ? none : first_boot_;
    if (entry->newer != end && slot(entry->newer).newer != end)
        rotate(entry);
}

bool JitArtifactStore::ArtifactMap::rotate(iterator entry) noexcept
{
    if (entry->newer == (entry->second.boot_working_set ? none : first_boot_))
        return false;
    unlink(entry);
    append(entry);
    return true;
}

void JitArtifactStore::ArtifactMap::set_unpersisted(iterator entry, bool value) noexcept
{
    if (entry->second.unpersisted == value)
        return;
    entry->second.unpersisted = value;
    if (value) {
        ++unpersisted_;
        unpersisted_boot_ += entry->second.boot_working_set;
    } else {
        --unpersisted_;
        unpersisted_boot_ -= entry->second.boot_working_set;
    }
}

void JitArtifactStore::ArtifactMap::promote(iterator entry) noexcept
{
    unpersisted_boot_ += entry->second.unpersisted;
    unlink(entry);
    entry->second.boot_working_set = true;
    append(entry);
}

void JitArtifactStore::touch_locked(ArtifactMap::iterator iterator) const
{
    artifacts_.touch(iterator);
}

std::uint64_t JitArtifactStore::next_disk_generation_locked() const noexcept
{
    return ++disk_index_generation_;
}

std::uint64_t JitArtifactStore::next_benefit_generation_locked() const noexcept
{
    if (benefit_generation_ != std::numeric_limits<std::uint64_t>::max()) {
        ++benefit_generation_;
    }
    return benefit_generation_;
}

void JitArtifactStore::note_artifact_consumed_locked(
    const JitArtifactLookup& lookup) const noexcept
{
    if (!lookup.artifact)
        return;
    const ResidentKey key { &lookup.artifact->key };
    const auto disk = disk_artifacts_.find(key);
    const auto resident = artifacts_.find(key);
    const auto pending = pending_writebacks_.find(key);
    const auto benefit_generation = next_benefit_generation_locked();
    const auto increment_benefit = [benefit_generation](auto& record) {
        record.benefit_generation = benefit_generation;
        if (record.benefit_hits != std::numeric_limits<std::uint64_t>::max()) {
            ++record.benefit_hits;
        }
    };
    if (disk != disk_artifacts_.end()) {
        increment_benefit(disk->second);
        disk->second.translation_nanoseconds =
            std::max(disk->second.translation_nanoseconds,
                lookup.artifact->data.translation_nanoseconds);
    }
    if (resident != artifacts_.end()) {
        increment_benefit(resident->second);
    }
    if (pending != pending_writebacks_.end()) {
        increment_benefit(pending->second);
    }
    mark_hotset_dirty_locked();
    const auto translation_nanoseconds =
        disk == disk_artifacts_.end()
            ? lookup.artifact->data.translation_nanoseconds
            : std::max(disk->second.translation_nanoseconds,
                  lookup.artifact->data.translation_nanoseconds);
    if (stats_.saved_translation_nanoseconds <=
        std::numeric_limits<std::uint64_t>::max() - translation_nanoseconds) {
        stats_.saved_translation_nanoseconds += translation_nanoseconds;
    } else {
        stats_.saved_translation_nanoseconds =
            std::numeric_limits<std::uint64_t>::max();
    }
    if (disk != disk_artifacts_.end() && disk->second.boot_working_set &&
        stats_.prefetched_useful < stats_.hotset_selected) {
        ++stats_.prefetched_useful;
    }
    if (lookup.provenance == JitArtifactLookupProvenance::DiskPrefetched) {
        if (resident != artifacts_.end() &&
            resident->second.startup_prefetched &&
            !resident->second.startup_prefetch_used) {
            if (stats_.prefetched_useful !=
                std::numeric_limits<std::uint64_t>::max()) {
                ++stats_.prefetched_useful;
            }
            resident->second.startup_prefetch_used = true;
            resident->second.finish_disk_import();
        }
    }
    if (resident != artifacts_.end() &&
        resident->second.artifact == lookup.artifact) {
        resident->second.finish_disk_import();
    }
}

void JitArtifactStore::mark_hotset_dirty_locked() const noexcept
{
    hotset_dirty_ = true;
    if (hotset_mutation_generation_ !=
        std::numeric_limits<std::uint64_t>::max()) {
        ++hotset_mutation_generation_;
    }
}

std::optional<JitArtifactStore::HotsetSnapshot>
JitArtifactStore::hotset_snapshot_locked() const
{
    if (!hotset_dirty_ || disk_snapshot_id_.empty())
        return std::nullopt;
    HotsetSnapshot snapshot;
    snapshot.snapshot_id = disk_snapshot_id_;
    snapshot.disk_index_generation = disk_index_generation_;
    snapshot.benefit_generation = benefit_generation_;
    snapshot.mutation_generation = hotset_mutation_generation_;
    snapshot.candidates.reserve(disk_artifacts_.size());
    for (const auto& [key, record] : disk_artifacts_) {
        if (!record.boot_working_set)
            continue;
        auto benefit_generation = record.benefit_generation;
        auto benefit_hits = record.benefit_hits;
        auto translation_nanoseconds = record.translation_nanoseconds;
        if (const auto resident = artifacts_.find(key);
            resident != artifacts_.end()) {
            benefit_generation = std::max(
                benefit_generation, resident->second.benefit_generation);
            benefit_hits =
                std::max(benefit_hits, resident->second.benefit_hits);
            translation_nanoseconds = std::max(translation_nanoseconds,
                resident->second.artifact->data.translation_nanoseconds);
        }
        if (const auto pending = pending_writebacks_.find(key);
            pending != pending_writebacks_.end()) {
            benefit_generation = std::max(
                benefit_generation, pending->second.benefit_generation);
            benefit_hits = std::max(benefit_hits, pending->second.benefit_hits);
            translation_nanoseconds = std::max(translation_nanoseconds,
                pending->second.artifact->data.translation_nanoseconds);
        }
        snapshot.candidates.push_back(HotsetCandidate {
            key, benefit_generation, benefit_hits, translation_nanoseconds });
    }
    return snapshot;
}

JitArtifactStore::ArtifactMap::iterator JitArtifactStore::promote_retention_locked(
    const ResidentKey& resident_key, JitArtifactRetention retention) const
{
    const auto resident = artifacts_.find(resident_key);
    if (retention != JitArtifactRetention::BootWorkingSet ||
        (resident != artifacts_.end() && resident->second.retention_ready()) ||
        (resident == artifacts_.end() && disk_artifacts_.empty() && pending_writebacks_.empty()))
        return resident;
    bool changed = false;
    std::uint64_t membership_generation = 0U;
    const auto generation = [this, &membership_generation] {
        if (membership_generation == 0U) {
            membership_generation = next_benefit_generation_locked();
        }
        return membership_generation;
    };
    if (!disk_artifacts_.empty()) {
        if (const auto disk = disk_artifacts_.find(resident_key);
            disk != disk_artifacts_.end() && !disk->second.boot_working_set) {
            disk->second.boot_working_set = true;
            ++stats_.boot_working_set_artifacts;
            disk->second.benefit_generation = generation();
            changed = true;
        }
    }
    if (resident != artifacts_.end()) {
        if (!resident->second.boot_working_set &&
            !resident->second.artifact->data.native_only()) {
            promote_resident_retention_locked(resident);
            resident->second.benefit_generation = generation();
            changed = true;
        }
    }
    if (!pending_writebacks_.empty()) {
        if (const auto pending = pending_writebacks_.find(resident_key);
            pending != pending_writebacks_.end() &&
                !pending->second.boot_working_set) {
            pending->second.boot_working_set = true;
            pending->second.benefit_generation = generation();
            changed = true;
        }
    }
    if (resident != artifacts_.end())
        resident->second.set_retention_ready(true);
    if (changed)
        mark_hotset_dirty_locked();
    return resident;
}

void JitArtifactStore::promote_resident_retention_locked(
    ArtifactMap::iterator iterator) const
{
    if (iterator->second.boot_working_set ||
        iterator->second.artifact->data.native_only())
        return;
    artifacts_.promote(iterator);
}

std::shared_ptr<const BlockArtifact> JitArtifactStore::erase_resident_locked(
    ArtifactMap::iterator iterator) const
{
    // Release the payload after dropping the shard lock. Its key anchors
    // the bucket entry until unlink completes.
    std::shared_ptr<const BlockArtifact> retired;
    const std::unique_lock lock { artifacts_.shard(iterator->key()).mutex };
    resident_bytes_ -= iterator->second.resident_bytes;
    retired = std::move(iterator->second.artifact);
    artifacts_.erase(iterator);
    return retired;
}

std::shared_ptr<const BlockArtifact> JitArtifactStore::evict_until_fit_locked(
    std::size_t required_bytes) const
{
    std::shared_ptr<const BlockArtifact> retired;
    if (limits_.resident_bytes == 0U)
        return {};
    // A successful native import earns one extra turn after the lookup
    // credit. Bound each admission even when imports keep renewing credits.
    auto rotations = std::min<std::size_t>(artifacts_.size(), 16U);
    const auto target = limits_.resident_bytes - std::min(limits_.resident_bytes, required_bytes);
    while (resident_bytes_ > target) {
        auto* victim = artifacts_.front();
        auto& record = victim->second;
        // Avoid a write to a cold payload's control line. A concurrent
        // lookup may renew either credit, even while the LRU rotates.
        const auto consume = [](auto&& credit) {
            return credit.load(std::memory_order_acquire) &&
                credit.exchange(false, std::memory_order_acq_rel);
        };
        if (rotations && (consume(std::atomic_ref { record.recently_used }) ||
                consume(record.artifact->native_reused))) {
            --rotations;
            if (artifacts_.rotate(victim))
                continue;
        }
        ++stats_.evictions;
        ++stats_.payload_evictions;
#if defined(__ANDROID__)
        if (native_session_pool_)
            native_session_pool_->offer(record.artifact, victim->hash);
#endif
        retired = erase_resident_locked(victim);
    }
    return retired;
}

JitArtifactStore::ArtifactMap::iterator JitArtifactStore::insert_absent_locked(
    std::shared_ptr<const BlockArtifact> artifact, std::size_t key_hash,
    std::size_t serialized_bytes, DiskArtifactMap::const_iterator disk,
    bool loaded_from_disk, bool startup_prefetched,
    JitArtifactRetention retention, std::shared_ptr<const BlockArtifact>* deferred_release) const
{
    // Native templates are transient reuse across runtimes, not persisted
    // startup seeds. Keep them in the common recency queue so old boot code
    // cannot crowd out reused shared code in other runtimes.
    const bool native_only = artifact->data.native_only();
    if (native_only)
        retention = JitArtifactRetention::Normal;
    // Keep the existing per-entry budget charge for the cached hash,
    // recency links and spare bucket capacity across storage formats.
    auto resident_bytes = serialized_bytes +
        2U * (sizeof(ResidentKey) - sizeof(const JitArtifactKey*)) +
        2U * sizeof(void*);
    if (artifact->data.native_template) {
        const auto native_bytes =
            artifact->data.native_template->MemoryFootprint();
        if (native_bytes >
            std::numeric_limits<std::size_t>::max() - resident_bytes)
            return artifacts_.end();
        resident_bytes += native_bytes;
    }
    const auto& key = artifact->key;
    const auto* key_pointer = &key;
    if (limits_.resident_bytes != 0U &&
        resident_bytes > limits_.resident_bytes) {
        return artifacts_.end();
    }
    auto retired = evict_until_fit_locked(resident_bytes);
    if (deferred_release)
        *deferred_release = std::move(retired);
    if (limits_.resident_bytes != 0U &&
        resident_bytes_ > limits_.resident_bytes - resident_bytes) {
        return artifacts_.end();
    }
    if (resident_bytes >
        std::numeric_limits<std::size_t>::max() - resident_bytes_) {
        return artifacts_.end();
    }
    const bool boot_working_set = !native_only &&
        (retention == JitArtifactRetention::BootWorkingSet ||
            (disk != disk_artifacts_.end() && disk->second.boot_working_set));
    const bool membership_added =
        retention == JitArtifactRetention::BootWorkingSet &&
        (disk == disk_artifacts_.end() || !disk->second.boot_working_set);
    if (membership_added)
        mark_hotset_dirty_locked();
    const auto benefit_generation =
        disk != disk_artifacts_.end()
            ? disk->second.benefit_generation
            : (membership_added ? next_benefit_generation_locked() : 0U);
    const auto benefit_hits =
        disk != disk_artifacts_.end() ? disk->second.benefit_hits : 0U;
    const ResidentKey resident_key { key_pointer, key_hash };
    // Pack admission can pass end() without probing the portable index.
    const bool retention_checked = retention == JitArtifactRetention::BootWorkingSet ||
        (native_only && (disk_artifacts_.empty() || !disk_artifacts_.contains(resident_key)) &&
            (pending_writebacks_.empty() || !pending_writebacks_.contains(resident_key)));
    note_artifact_pc_locked(key.guest_pc);
    auto* iterator = artifacts_.insert_absent(resident_key,
        ArtifactRecord { std::move(artifact), loaded_from_disk, startup_prefetched, false,
            boot_working_set, retention_checked, false, false, resident_bytes, benefit_generation,
            benefit_hits });
    if (!native_only && disk == disk_artifacts_.end())
        artifacts_.set_unpersisted(iterator, true);
    resident_bytes_ += resident_bytes;
    if (loaded_from_disk)
        ++stats_.disk_loaded_entries;
    if (!iterator->second.artifact->data.normalized_ir.empty())
        portable_artifacts_available_.store(true, std::memory_order_release);
    return iterator;
}

bool JitArtifactStore::enqueue_absent_writeback_locked(
    const std::shared_ptr<const BlockArtifact>& artifact,
    std::size_t serialized_bytes, JitArtifactRetention retention) const
{
    if (serialized_bytes > limits_.writeback_bytes ||
        pending_writeback_bytes_ > limits_.writeback_bytes - serialized_bytes) {
        ++stats_.writeback_dropped;
        return false;
    }
    writeback_order_.push_back(&artifact->key);
    const auto queue_position = std::prev(writeback_order_.end());
    const bool boot_working_set =
        retention == JitArtifactRetention::BootWorkingSet;
    const auto benefit_generation =
        boot_working_set ? next_benefit_generation_locked() : 0U;
    try {
        if (!pending_writebacks_.try_emplace(&artifact->key,
                PendingWriteback { artifact, serialized_bytes, queue_position,
                    benefit_generation, 0U, boot_working_set }).second) {
            writeback_order_.erase(queue_position);
            return false;
        }
    } catch (const std::bad_alloc&) {
        writeback_order_.erase(queue_position);
        throw;
    }
    note_artifact_pc_locked(artifact->key.guest_pc);
    if (pending_writebacks_.size() == 1U)
        has_pending_writebacks_.store(true, std::memory_order_release);
    pending_writeback_bytes_ += serialized_bytes;
    if (boot_working_set) {
        mark_hotset_dirty_locked();
    } else if (const auto resident = artifacts_.find(artifact->key); resident != artifacts_.end()) {
        resident->second.set_retention_ready(false);
    }
    ++stats_.writeback_enqueued;
    if (!artifact->data.normalized_ir.empty())
        portable_artifacts_available_.store(true, std::memory_order_release);
    return true;
}

void JitArtifactStore::retire_writeback_locked(const JitArtifactKey& key) const
{
    const auto pending = pending_writebacks_.find(key);
    if (pending == pending_writebacks_.end())
        return;
    pending_writeback_bytes_ -= pending->second.serialized_bytes;
    writeback_order_.erase(pending->second.queue_position);
    pending_writebacks_.erase(pending);
    if (pending_writebacks_.empty())
        has_pending_writebacks_.store(false, std::memory_order_release);
}

std::shared_ptr<const BlockArtifact> JitArtifactStore::publish(
    JitArtifactKey key, JitArtifactData data, JitArtifactRetention retention)
{
    if (!artifact_key_shape_valid(key))
        return nullptr;
    const auto artifact_bytes = serialized_artifact_bytes(data);
    if (!artifact_bytes)
        return nullptr;
    const ResidentKey resident_key { &key };
    std::shared_ptr<const BlockArtifact> result;
    // A typical publish evicts one entry. Release its payload outside both
    // locks without allocating a retirement queue under eviction pressure.
    std::shared_ptr<const BlockArtifact> retired;
    bool notify_writeback = false;
    std::shared_ptr<const BlockArtifact> native_offer;
    {
        const std::lock_guard lock { mutex_ };
        ++stats_.publish_calls;
        if (const auto existing = promote_retention_locked(resident_key, retention);
            existing != artifacts_.end()) {
            // Portable publication may replace an earlier transient template.
            // The template never prevents explicit portable artifact creation.
            if (!existing->second.artifact->data.native_only() ||
                data.native_only()) {
                ++stats_.deduplicated_publishes;
                touch_locked(existing);
                return existing->second.artifact;
            }
            if (existing->second.boot_working_set)
                retention = JitArtifactRetention::BootWorkingSet;
            erase_resident_locked(existing);
        }
        if (const auto pending = pending_writebacks_.find(resident_key);
            pending != pending_writebacks_.end()) {
            ++stats_.deduplicated_publishes;
            return pending->second.artifact;
        }
        auto artifact = std::make_shared<const BlockArtifact>(
            std::move(key), std::move(data));
#if (defined(__x86_64__) || defined(_M_X64)) && !defined(__ANDROID__)
        // Publish before making a fallback template visible to shard readers.
        // All publishers hold mutex_, so setting a new bit needs no atomic RMW.
        if (artifact->data.native_template && !has_persistent_native_cache()) {
            const auto region = artifact->key.guest_pc >> 20U;
            auto& word = native_regions_[region / 64U];
            const auto bits = word.load(std::memory_order_relaxed);
            const auto bit = std::uint64_t { 1 } << (region % 64U);
            if (!(bits & bit))
                word.store(bits | bit, std::memory_order_release);
        }
#endif
        const ResidentKey published_key { &artifact->key, resident_key.hash() };
        const auto disk = disk_artifacts_.empty()
                              ? disk_artifacts_.end()
                              : disk_artifacts_.find(published_key);
        // The queue owns the immutable artifact before insertion can evict
        // a resident entry to make room for it.
        const auto requires_writeback =
            !artifact->data.native_only() && !writeback_disabled_ &&
            !writeback_pressure_.load(std::memory_order_relaxed) &&
            !persistence_path_.empty() &&
            limits_.persistence_enabled && limits_.writeback_bytes != 0U &&
            disk == disk_artifacts_.end();
        notify_writeback = requires_writeback &&
            enqueue_absent_writeback_locked(artifact, *artifact_bytes, retention);
        // Under ordinary queue pressure, decline the optional publication
        // rather than evicting a retained artifact for an unqueued newcomer.
        // Boot-set translations are the exception: keep them resident so the
        // next full save can persist them after the bounded writer catches up.
        auto inserted = artifacts_.end();
        if (!requires_writeback || notify_writeback ||
            retention == JitArtifactRetention::BootWorkingSet) {
            try {
                inserted = insert_absent_locked(artifact, resident_key.hash(),
                    *artifact_bytes, disk, false, false, retention, &retired);
            } catch (const std::bad_alloc&) {
                if (!notify_writeback)
                    throw;
                // The queue already owns the publication. Resident admission is optional.
            }
        }
        const bool published = inserted != artifacts_.end() || notify_writeback;
        if (published)
            publication_generation_.fetch_add(1, std::memory_order_release);
        // Interactive demand has a separately bounded queue. A pinned
        // resident LRU or suppressed portable writer must not veto it.
        if (native_persistent_cache_ && artifact->data.native_only() &&
            (published || retention != JitArtifactRetention::Background))
            native_offer = artifact;
        if (published)
            result = std::move(artifact);
    }
    if (notify_writeback)
        writeback_condition_.notify_one();
    if (native_offer && !writeback_pressure_.load(std::memory_order_relaxed))
        native_persistent_cache_->offer(
            std::move(native_offer), retention != JitArtifactRetention::Background);
    return result;
}

bool JitArtifactStore::empty() const
{
    const std::lock_guard lock { mutex_ };
    return disk_artifacts_.empty() && artifacts_.empty() &&
           pending_writebacks_.empty()
#if defined(__ANDROID__)
           && (!native_session_pool_ || !native_session_pool_->available())
#endif
        ;
}

std::size_t JitArtifactStore::size() const
{
    const std::lock_guard lock { mutex_ };
    if (disk_artifacts_.empty() && pending_writebacks_.empty())
        return artifacts_.size();
    std::size_t result = disk_artifacts_.size();
    for (auto* slot = artifacts_.front(); slot; slot = artifacts_.next(slot)) {
        if (!disk_artifacts_.contains(slot->key())) {
            ++result;
        }
    }
    for (const auto& pending : pending_writebacks_) {
        if (disk_artifacts_.find(*pending.first) == disk_artifacts_.end() &&
            artifacts_.find(pending.first) == artifacts_.end()) {
            ++result;
        }
    }
    return result;
}

JitArtifactStoreStats JitArtifactStore::stats() const
{
    JitArtifactStoreStats result;
    std::filesystem::path disk_path;
    std::filesystem::path append_path;
    {
        const std::shared_lock lock { mutex_ };
        result = stats_;
        // The persistent count excludes portable residents still awaiting
        // their first save. A queued payload may outlive its resident slot.
        result.boot_working_set_artifacts += artifacts_.unpersisted_boot();
        for (const auto& [key, record] : pending_writebacks_) {
            if (record.boot_working_set && !disk_artifacts_.contains(*key) &&
                !artifacts_.contains(key)) {
                ++result.boot_working_set_artifacts;
            }
        }
        result.resident_bytes = resident_bytes_;
        result.writeback_pending_bytes = pending_writeback_bytes_;
        // Each completion publishes its validation before its outcome.
        result.native_imported = native_imported_.load(std::memory_order_acquire);
        result.already_present = already_present_.load(std::memory_order_acquire);
        result.validation_successes = validation_successes_.load(std::memory_order_acquire);
        result.demand_native_emitted = demand_native_emitted_.load(std::memory_order_acquire);
        result.demand_emit_failed = demand_emit_failed_.load(std::memory_order_acquire);
        if (limits_.persistence_enabled) {
            disk_path = !persistence_path_.empty() ? persistence_path_ : disk_source_path_;
            append_path = !disk_append_path_.empty() ? disk_append_path_ : append_path_for(disk_path);
        }
    }
    // Count each immediate outcome once, even if other lanes are
    // probing while this snapshot is assembled.
    result.misses = misses_.load(std::memory_order_relaxed);
    result.memory_hits = other_memory_hits_.load(std::memory_order_relaxed);
    result.native_pack_lookups = native_pack_lookups_.load(std::memory_order_relaxed);
    result.lookups = other_lookups_.load(std::memory_order_relaxed);
    for (const auto& counters : artifacts_.counters) {
        const auto hits = counters.hits.load(std::memory_order_relaxed);
        const auto misses = counters.misses.load(std::memory_order_relaxed);
        result.lookups += hits + misses;
        result.memory_hits += hits;
        result.misses += misses;
    }
    result.memory_published_lookups = result.memory_hits;
    result.unique_stage_attempts =
        unique_stage_attempts_.load(std::memory_order_relaxed);
    result.negative_probe_hits =
        negative_probe_hits_.load(std::memory_order_relaxed);
    result.generation_retries =
        generation_retries_.load(std::memory_order_relaxed);
    result.transient_retries =
        transient_retries_.load(std::memory_order_relaxed);
    result.prefetched_unused =
        result.hotset_selected >= result.prefetched_useful
            ? result.hotset_selected - result.prefetched_useful
            : 0U;
    const auto disk_and_ir_cost =
        result.demand_deserialization_nanoseconds <=
                std::numeric_limits<std::uint64_t>::max() -
                    result.background_ir_deserialization_nanoseconds
            ? result.demand_deserialization_nanoseconds +
                  result.background_ir_deserialization_nanoseconds
            : std::numeric_limits<std::uint64_t>::max();
    result.load_cost_nanoseconds =
        result.initialization_nanoseconds <=
                std::numeric_limits<std::uint64_t>::max() - disk_and_ir_cost
            ? result.initialization_nanoseconds + disk_and_ir_cost
            : std::numeric_limits<std::uint64_t>::max();
    const auto signed_limit = static_cast<std::uint64_t>(
        std::numeric_limits<std::int64_t>::max());
    const auto saved_signed =
        std::min(result.saved_translation_nanoseconds, signed_limit);
    const auto cost_signed =
        std::min(result.load_cost_nanoseconds, signed_limit);
    result.net_benefit_nanoseconds =
        saved_signed >= cost_signed
            ? static_cast<std::int64_t>(saved_signed - cost_signed)
            : -static_cast<std::int64_t>(cost_signed - saved_signed);
    if (!disk_path.empty()) {
        std::error_code error;
        result.disk_bytes = std::filesystem::file_size(disk_path, error);
        if (error)
            result.disk_bytes = 0;
        error.clear();
        const auto append_bytes =
            std::filesystem::file_size(append_path, error);
        if (!error &&
            append_bytes <= std::numeric_limits<std::uintmax_t>::max() -
                                result.disk_bytes) {
            result.disk_bytes += append_bytes;
        } else if (!error) {
            result.disk_bytes = std::numeric_limits<std::uintmax_t>::max();
        }
        error.clear();
        const auto hotset_bytes =
            std::filesystem::file_size(hotset_path_for(disk_path), error);
        if (!error &&
            hotset_bytes <= std::numeric_limits<std::uintmax_t>::max() -
                                result.disk_bytes) {
            result.disk_bytes += hotset_bytes;
        } else if (!error) {
            result.disk_bytes = std::numeric_limits<std::uintmax_t>::max();
        }
    }
    return result;
}

std::uint64_t JitArtifactStore::publication_generation() const noexcept
{
    return publication_generation_.load(std::memory_order_acquire);
}

void JitArtifactStore::record_validation_rejection(
    JitArtifactValidationRejection rejection) const noexcept
{
    const auto index = static_cast<std::size_t>(rejection);
    if (index >= jit_artifact_validation_rejection_count)
        return;
    const std::lock_guard lock { mutex_ };
    ++stats_.validation_rejections[index];
}

void JitArtifactStore::record_validation_success() const noexcept
{
    validation_successes_.fetch_add(1, std::memory_order_release);
}

void JitArtifactStore::record_staged(
    const JitArtifactLookup& lookup) const noexcept
{
    if (!lookup.artifact || !lookup.token)
        return;
    auto state = lookup.token->state.load(std::memory_order_relaxed);
    for (;;) {
        if ((state & lookup_state_staged) != 0U)
            return;
        if (lookup.token->state.compare_exchange_weak(state,
                static_cast<std::uint8_t>(state | lookup_state_staged),
                std::memory_order_acq_rel, std::memory_order_relaxed)) {
            const std::lock_guard lock { mutex_ };
            ++stats_.staged;
            return;
        }
    }
}

void JitArtifactStore::record_native_imported(
    const JitArtifactLookup& lookup) const noexcept
{
    if (!claim_native_import(lookup))
        return;
    record_first_native_import(lookup);
}

void JitArtifactStore::admit_transient_native_locked(
    const JitArtifactLookup& lookup) const noexcept
{
    // A process-slab fallback can still benefit other processes. Never
    // replace a concurrent publication or enqueue a decoded pack for signing.
    const ResidentKey key { &lookup.artifact->key };
    if (artifacts_.contains(key) || pending_writebacks_.contains(key))
        return;
    try {
        if (const auto bytes = serialized_artifact_bytes(lookup.artifact->data))
            insert_absent_locked(lookup.artifact, key.hash(), *bytes,
                disk_artifacts_.end(), false, false, JitArtifactRetention::Normal);
    } catch (...) {
        // Admission is optional, and import has already succeeded.
    }
}

void JitArtifactStore::record_native_template_completed(
    const JitArtifactLookup& lookup, bool imported, bool newly_emitted,
    bool immutable_resident) const noexcept
{
    if (!lookup.artifact)
        return;
    const bool first_import =
        imported && newly_emitted && claim_native_import(lookup);
    validation_successes_.fetch_add(1, std::memory_order_release);
    if (!imported)
        return;
    if (!newly_emitted)
        already_present_.fetch_add(1, std::memory_order_release);
    if (immutable_resident) {
        if (first_import)
            native_imported_.fetch_add(1, std::memory_order_release);
        // Transient pack hits have no resident owner. For a RAM hit, only
        // release the exact original object, never a same-key replacement.
        if (lookup.artifact->data.native_only() && !lookup.transient_native_pack) {
            const std::lock_guard lock { mutex_ };
            const auto resident = artifacts_.find(ResidentKey { &lookup.artifact->key });
            if (resident != artifacts_.end() &&
                resident->second.artifact.get() == lookup.artifact.get())
                erase_resident_locked(resident);
        }
        return;
    }
    if (lookup.transient_native_pack) {
        const std::lock_guard lock { mutex_ };
        admit_transient_native_locked(lookup);
    }
    if (first_import)
        record_first_native_import(lookup);
}

void JitArtifactStore::record_first_native_import(
    const JitArtifactLookup& lookup) const noexcept
{
    native_imported_.fetch_add(1, std::memory_order_release);
    if (lookup.artifact->data.native_only() &&
        !lookup.artifact->native_reused.load(std::memory_order_relaxed))
        lookup.artifact->native_reused.store(true, std::memory_order_relaxed);
}

void JitArtifactStore::record_already_present(
    const JitArtifactLookup& lookup) const noexcept
{
    if (!lookup.artifact)
        return;
    already_present_.fetch_add(1, std::memory_order_release);
}

void JitArtifactStore::record_demand_native_emitted() const noexcept
{
    demand_native_emitted_.fetch_add(1, std::memory_order_release);
}

void JitArtifactStore::record_demand_emit_failed() const noexcept
{
    demand_emit_failed_.fetch_add(1, std::memory_order_release);
}

void JitArtifactStore::record_demand_consumed(
    const JitArtifactLookup& lookup) const noexcept
{
    if (!lookup.artifact || !lookup.token)
        return;
    auto state = lookup.token->state.load(std::memory_order_relaxed);
    for (;;) {
        if ((state & lookup_state_consumed) != 0U) {
            const std::lock_guard lock { mutex_ };
            ++stats_.duplicate_consumptions;
            return;
        }
        if (lookup.token->state.compare_exchange_weak(state,
                static_cast<std::uint8_t>(state | lookup_state_consumed),
                std::memory_order_acq_rel, std::memory_order_relaxed)) {
            const std::lock_guard lock { mutex_ };
            ++stats_.demand_consumed;
            note_artifact_consumed_locked(lookup);
            return;
        }
    }
}

void JitArtifactStore::record_staged_unused(
    const JitArtifactLookup& lookup) const noexcept
{
    if (!lookup.artifact || !lookup.token)
        return;
    auto state = lookup.token->state.load(std::memory_order_relaxed);
    for (;;) {
        if ((state & lookup_state_consumed) != 0U ||
            (state & lookup_state_unused) != 0U) {
            return;
        }
        const auto next =
            static_cast<std::uint8_t>(state | lookup_state_unused);
        if (lookup.token->state.compare_exchange_weak(state, next,
                std::memory_order_acq_rel, std::memory_order_relaxed)) {
            const std::lock_guard lock { mutex_ };
            ++stats_.staged_unused;
            return;
        }
    }
}

void JitArtifactStore::record_demand_stage_attempt() const noexcept
{
    unique_stage_attempts_.fetch_add(1U, std::memory_order_relaxed);
}

void JitArtifactStore::record_demand_negative_probe_hit() const noexcept
{
    negative_probe_hits_.fetch_add(1U, std::memory_order_relaxed);
}

void JitArtifactStore::record_demand_generation_retry() const noexcept
{
    generation_retries_.fetch_add(1U, std::memory_order_relaxed);
}

void JitArtifactStore::record_demand_transient_retry() const noexcept
{
    transient_retries_.fetch_add(1U, std::memory_order_relaxed);
}

void JitArtifactStore::record_demand_probe_fingerprint_hit() const noexcept
{
    const std::lock_guard lock { mutex_ };
    ++stats_.probe_fingerprint_hits;
}

void JitArtifactStore::record_demand_probe_fingerprint_collision()
    const noexcept
{
    const std::lock_guard lock { mutex_ };
    ++stats_.probe_fingerprint_collisions;
}

void JitArtifactStore::record_demand_probe_eviction() const noexcept
{
    const std::lock_guard lock { mutex_ };
    ++stats_.probe_evictions;
}

void JitArtifactStore::record_demand_probe_size(
    std::size_t entries) const noexcept
{
    const std::lock_guard lock { mutex_ };
    stats_.probe_table_entries = static_cast<std::uint64_t>(entries);
    stats_.probe_table_peak_entries = std::max(
        stats_.probe_table_peak_entries, static_cast<std::uint64_t>(entries));
}

bool JitArtifactStore::admit_demand_artifact(
    std::uint64_t estimated_load_nanoseconds,
    std::uint64_t estimated_saved_nanoseconds,
    std::uint8_t confidence) const noexcept
{
    const std::lock_guard lock { mutex_ };
    ++stats_.admission_attempts;
    if (stats_.admission_estimated_load_nanoseconds <=
        std::numeric_limits<std::uint64_t>::max() -
            estimated_load_nanoseconds) {
        stats_.admission_estimated_load_nanoseconds +=
            estimated_load_nanoseconds;
    } else {
        stats_.admission_estimated_load_nanoseconds =
            std::numeric_limits<std::uint64_t>::max();
    }
    if (stats_.admission_estimated_saved_nanoseconds <=
        std::numeric_limits<std::uint64_t>::max() -
            estimated_saved_nanoseconds) {
        stats_.admission_estimated_saved_nanoseconds +=
            estimated_saved_nanoseconds;
    } else {
        stats_.admission_estimated_saved_nanoseconds =
            std::numeric_limits<std::uint64_t>::max();
    }
    constexpr std::uint8_t minimum_confidence = 80U;
    if (confidence < minimum_confidence) {
        ++stats_.admission_low_confidence;
        ++stats_.admission_rejected;
        return false;
    }
    if (estimated_saved_nanoseconds <= estimated_load_nanoseconds) {
        ++stats_.admission_rejected;
        return false;
    }
    ++stats_.admission_positive;
    return true;
}

bool JitArtifactStore::trim_resident_bytes(
    PressureTrim& trim, const CancellationCheck& yield)
{
    using Clock = std::chrono::steady_clock;
    const auto deadline = Clock::now() + std::chrono::microseconds { 350 };
    const std::unique_lock lock { mutex_, std::try_to_lock };
    if (!lock)
        return false;
    if (!trim.target) {
        trim.target = resident_bytes_ / 2U;
        trim.probes_left = artifacts_.size();
    }
    const auto before = trim.reclaimed;
    while (trim.probes_left && resident_bytes_ > *trim.target) {
        auto* artifact = artifacts_.front();
        if (artifact->second.boot_working_set)
            break;
        // A single indivisible record can exceed the byte or time allowance.
        if (trim.reclaimed - before >= 512U * 1024U ||
            Clock::now() >= deadline || (yield && yield()))
            return false;
        --trim.probes_left;
        const std::unique_lock shard_lock { artifacts_.shard(artifact->key()).mutex };
        if (artifact->second.artifact.use_count() != 1U) {
            // Avoid revisiting a pinned prefix on every slice. Never keep
            // iterators across unlocks or move a record into the boot set.
            artifacts_.rotate(artifact);
            continue;
        }
        trim.reclaimed += artifact->second.resident_bytes;
        resident_bytes_ -= artifact->second.resident_bytes;
        artifacts_.erase(artifact);
        ++stats_.evictions;
        ++stats_.payload_evictions;
        ++stats_.quota_evictions;
    }
    return true;
}

void JitArtifactStore::cancel_writeback() noexcept
{
    if (writeback_cancel_requested_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    {
        const std::lock_guard lock { mutex_ };
        writeback_disabled_ = true;
        ++stats_.writeback_cancellations;
        stats_.writeback_dropped += pending_writebacks_.size();
        writeback_order_.clear();
        pending_writebacks_.clear();
        has_pending_writebacks_.store(false, std::memory_order_release);
        pending_writeback_bytes_ = 0;
    }
    writeback_condition_.notify_all();
    if (native_persistent_cache_)
        native_persistent_cache_->cancel_writeback();
}

void JitArtifactStore::writeback_loop()
{
#if defined(__linux__)
    // This shared persistence/prepare worker must yield to Guest execution and
    // display work. Linux applies PRIO_PROCESS/0 to the calling thread.
    static_cast<void>(setpriority(PRIO_PROCESS, 0, 10));
#endif
    constexpr std::size_t maximum_batch_bytes = 4U * 1024U * 1024U;
    // Background prepare is optional and may be replenished continuously by
    // Guest demand. Keep it ahead of idle work, but never let a hot prepare
    // queue postpone persistence indefinitely once a writeback is pending.
    constexpr std::size_t maximum_consecutive_background_prepares = 16U;
    std::size_t consecutive_background_prepares { };
    for (;;) {
        std::vector<std::shared_ptr<const BlockArtifact>> batch;
        std::optional<std::pair<JitArtifactKey, JitArtifactRetention>>
            background_prepare;
        {
            std::unique_lock lock { mutex_ };
            writeback_condition_.wait(lock, [this] {
                return writeback_stopping_ ||
                       !background_prepare_queue_.empty() ||
                       (!writeback_disabled_ && !pending_writebacks_.empty());
            });
            if (writeback_stopping_ && background_prepare_queue_.empty() &&
                (pending_writebacks_.empty() || writeback_disabled_)) {
                return;
            }

            const bool writeback_pending =
                !writeback_disabled_ && !pending_writebacks_.empty();
            const bool yield_to_writeback =
                writeback_pending &&
                consecutive_background_prepares >=
                    maximum_consecutive_background_prepares;
            if (!yield_to_writeback) {
                while (!background_prepare_queue_.empty()) {
                    auto key = std::move(background_prepare_queue_.front());
                    background_prepare_queue_.pop_front();
                    const auto pending = background_prepare_pending_.find(key);
                    if (pending == background_prepare_pending_.end())
                        continue;
                    background_prepare.emplace(std::move(key), pending->second);
                    break;
                }
            }
            if (background_prepare) {
                stats_.background_prepare_queue_entries =
                    background_prepare_pending_.size();
            } else {
                for (auto key = writeback_order_.begin();
                    key != writeback_order_.end();) {
                    const auto pending = pending_writebacks_.find(*key);
                    if (pending == pending_writebacks_.end()) {
                        key = writeback_order_.erase(key);
                        continue;
                    }
                    if (disk_artifacts_.contains(**key)) {
                        const auto* persisted_key = *key;
                        ++key;
                        retire_writeback_locked(*persisted_key);
                        continue;
                    }
                    std::size_t batch_bytes = 0;
                    for (auto candidate = key;
                        candidate != writeback_order_.end(); ++candidate) {
                        const auto entry = pending_writebacks_.find(*candidate);
                        if (entry == pending_writebacks_.end() ||
                            disk_artifacts_.contains(**candidate)) {
                            continue;
                        }
                        const auto bytes = entry->second.serialized_bytes;
                        if (!batch.empty() &&
                            (bytes > maximum_batch_bytes ||
                                batch_bytes > maximum_batch_bytes - bytes)) {
                            break;
                        }
                        batch.push_back(entry->second.artifact);
                        batch_bytes += bytes;
                    }
                    break;
                }
            }
            if (batch.empty() && !background_prepare) {
                if (writeback_stopping_ && pending_writebacks_.empty())
                    return;
                continue;
            }
        }

        if (background_prepare) {
            perform_background_prepare(std::move(background_prepare->first),
                background_prepare->second);
            if (consecutive_background_prepares <
                maximum_consecutive_background_prepares) {
                ++consecutive_background_prepares;
            }
            continue;
        }

        const auto saved = append_writeback_batch(batch);
        consecutive_background_prepares = 0U;
        const std::lock_guard lock { mutex_ };
        if (!saved) {
            if (writeback_cancel_requested_.load(std::memory_order_acquire)) {
                continue;
            }
            ++stats_.writeback_failures;
            stats_.writeback_dropped += pending_writebacks_.size();
            writeback_order_.clear();
            pending_writebacks_.clear();
            has_pending_writebacks_.store(false, std::memory_order_release);
            pending_writeback_bytes_ = 0;
            writeback_disabled_ = true;
            continue;
        }
        for (const auto& artifact : batch) {
            if (disk_artifacts_.contains(artifact->key)) {
                retire_writeback_locked(artifact->key);
                ++stats_.writeback_saved;
            }
        }
    }
}

void JitArtifactStore::perform_background_prepare(
    JitArtifactKey key, JitArtifactRetention retention) noexcept
{
    const auto started = std::chrono::steady_clock::now();
    std::uint64_t ir_deserialization_nanoseconds { };
    JitArtifactPreparedLookup prepared;
    try {
        prepared.lookup = lookup(key, retention, true);
        if (!prepared.lookup) {
            prepared.result =
                prepared.lookup.transient_failure
                    ? JitDemandArtifactStageResult::TransientFailure
                    : JitDemandArtifactStageResult::ExactMiss;
            prepared.rejection =
                prepared.lookup.transient_failure
                    ? JitArtifactValidationRejection::Exception
                    : JitArtifactValidationRejection::NoExactArtifact;
        } else if (prepared.lookup.artifact->data.normalized_ir.empty()) {
            prepared.result =
                JitDemandArtifactStageResult::PermanentValidationFailure;
            prepared.rejection = JitArtifactValidationRejection::EmptyIr;
        } else {
            const auto ir_started = std::chrono::steady_clock::now();
            auto block = deserialize_dynarmic_ir(
                prepared.lookup.artifact->data.normalized_ir);
            ir_deserialization_nanoseconds =
                static_cast<std::uint64_t>(std::max<std::int64_t>(
                    0, std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - ir_started)
                           .count()));
            if (block && block->Location().Value() == key.location_descriptor) {
                prepared.block =
                    std::make_shared<Dynarmic::IR::Block>(std::move(*block));
                prepared.result = JitDemandArtifactStageResult::Staged;
            } else if (!block) {
                prepared.result =
                    JitDemandArtifactStageResult::PermanentValidationFailure;
                prepared.rejection =
                    JitArtifactValidationRejection::DeserializeFailed;
            } else {
                prepared.result =
                    JitDemandArtifactStageResult::PermanentValidationFailure;
                prepared.rejection =
                    JitArtifactValidationRejection::DescriptorMismatch;
            }
        }
    } catch (...) {
        prepared.result = JitDemandArtifactStageResult::TransientFailure;
    }
    prepared.preparation_nanoseconds =
        static_cast<std::uint64_t>(std::max<std::int64_t>(
            0, std::chrono::duration_cast<std::chrono::nanoseconds>(
                   std::chrono::steady_clock::now() - started)
                   .count()));

    const std::lock_guard lock { mutex_ };
    background_prepare_pending_.erase(key);
    stats_.background_prepare_queue_entries =
        background_prepare_pending_.size();
    if (stats_.background_ir_deserialization_nanoseconds <=
        std::numeric_limits<std::uint64_t>::max() -
            ir_deserialization_nanoseconds) {
        stats_.background_ir_deserialization_nanoseconds +=
            ir_deserialization_nanoseconds;
    } else {
        stats_.background_ir_deserialization_nanoseconds =
            std::numeric_limits<std::uint64_t>::max();
    }
    if (writeback_stopping_) {
        ++stats_.background_prepare_failed;
        return;
    }
    while (background_prepared_.size() >= maximum_background_prepared_entries &&
           !background_prepared_order_.empty()) {
        const auto victim = background_prepared_order_.front();
        background_prepared_order_.pop_front();
        if (background_prepared_.erase(victim) != 0U) {
            ++stats_.background_prepare_unused;
        }
    }
    const auto existing = background_prepared_.find(key);
    if (existing != background_prepared_.end()) {
        background_prepared_order_.erase(existing->second.order_position);
        background_prepared_.erase(existing);
        ++stats_.background_prepare_unused;
    }
    const bool completed = static_cast<bool>(prepared);
    try {
        std::list<JitArtifactKey> order;
        order.push_back(key);
        background_prepared_.emplace(
            key, BackgroundPreparedRecord { std::move(prepared), order.begin() });
        background_prepared_order_.splice(background_prepared_order_.end(), order);
    } catch (const std::bad_alloc&) {
        ++stats_.background_prepare_failed;
        stats_.background_prepared_entries = background_prepared_.size();
        return;
    }
    if (completed) {
        ++stats_.background_prepare_completed;
    } else {
        ++stats_.background_prepare_failed;
    }
    stats_.background_prepared_entries = background_prepared_.size();
    stats_.background_prepared_peak_entries =
        std::max(stats_.background_prepared_peak_entries,
            stats_.background_prepared_entries);
}

bool JitArtifactStore::prepare_portable_persistence() const noexcept
{
#if defined(__ANDROID__) || defined(ILEMU_NATIVE_CACHE_TESTING)
    if (limits_.persistence_bytes == 0U)
        return true;
    // Called only by existing filesystem persistence paths, never publication
    // or Guest lookup. Keep all existing portable data and retire the optional
    // native writer before portable payloads can grow into its reservation.
    if (native_persistent_cache_)
        return native_persistent_cache_->discard_persistence();
    if (!native_portable_reservation_)
        native_portable_reservation_ = JitNativeCache::reserve_portable_namespace(native_cache_namespace_);
    return native_portable_reservation_.has_value();
#else
    return true;
#endif
}

bool JitArtifactStore::sync_writer_generation(const std::filesystem::path& path,
    std::optional<std::uint64_t> generation, bool allow_missing) const
{
    if (!generation)
        return false;
    {
        const std::lock_guard lock { mutex_ };
        if (external_writer_generation_ == *generation ||
            (persistence_path_ != path && disk_source_path_ != path))
            return true;
    }
    std::error_code error;
    const bool reload = !allow_missing || std::filesystem::exists(path, error);
    if (error || (reload && !load_coordinated(path)))
        return false;
    const std::lock_guard lock { mutex_ };
    external_writer_generation_ = *generation;
    return true;
}

bool JitArtifactStore::append_writeback_batch(
    const std::vector<std::shared_ptr<const BlockArtifact>>& batch)
    const noexcept
{
    try {
        if (batch.empty())
            return true;
        if (!limits_.persistence_enabled || persistence_path_.empty()) {
            return false;
        }
        if (writeback_cancel_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        const std::lock_guard persistence_lock { persistence_mutex_ };
        if (writeback_cancel_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        auto file_lock = ArtifactFileLock::acquire(
            persistence_path_, ArtifactFileLock::Mode::Exclusive);
        if (!file_lock)
            return false;
        if (!sync_writer_generation(persistence_path_, file_lock->generation(), false))
            return false;
        if (writeback_cancel_requested_.load(std::memory_order_acquire)) {
            return false;
        }
        if (!begin_coordinated_write(*file_lock, mutex_, external_writer_generation_))
            return false;

        std::vector<std::shared_ptr<const BlockArtifact>> artifacts;
        {
            const std::lock_guard lock { mutex_ };
            artifacts.reserve(batch.size());
            for (const auto& artifact : batch) {
                if (!disk_artifacts_.contains(artifact->key)) {
                    artifacts.push_back(artifact);
                }
            }
        }
        if (artifacts.empty())
            return true;
        if (!prepare_portable_persistence())
            return false;
        if (artifacts.size() > maximum_artifacts)
            return false;

        std::error_code base_error;
        const auto base_size =
            std::filesystem::file_size(persistence_path_, base_error);
        if (base_error || base_size > maximum_persistence_bytes)
            return false;
        const auto configured_limit =
            limits_.persistence_bytes == 0U
                ? maximum_persistence_bytes
                : std::min<std::uintmax_t>(
                      limits_.persistence_bytes, maximum_persistence_bytes);
        if (base_size > configured_limit)
            return false;

        const auto append_path = append_path_for(persistence_path_);
        std::uint64_t journal_size = 0;
        bool journal_indexed = true;
        {
            const std::lock_guard lock { mutex_ };
            if (disk_artifacts_.size() > maximum_artifacts - artifacts.size()) {
                return false;
            }
            journal_size = disk_append_valid_bytes_;
            journal_indexed = disk_append_indexed_;
        }
        if (journal_size != 0U && !journal_indexed) {
            return save_full(persistence_path_);
        }
        const auto result = append_journal(persistence_path_, append_path,
            base_size, configured_limit, journal_size, artifacts,
            &writeback_cancel_requested_);
        return result == AppendResult::NotApplicable
            ? save_full(persistence_path_) : result == AppendResult::Saved;
    } catch (...) {
        return false;
    }
}

void JitArtifactStore::refresh_resident_backing_locked() const noexcept
{
    // A replacement index can omit a resident (quota), or include one
    // published while the snapshot was being written.
    for (auto* slot = artifacts_.front(); slot; slot = artifacts_.next(slot)) {
        artifacts_.set_unpersisted(slot, !slot->second.artifact->data.native_only() &&
            !disk_artifacts_.contains(slot->key()));
    }
}

void JitArtifactStore::merge_disk_record_locked(
    const JitArtifactKey& key, DiskArtifactRecord record) const
{
    const auto merge_benefit = [&record](const auto& source) {
        record.benefit_generation =
            std::max(record.benefit_generation, source.benefit_generation);
        record.benefit_hits = std::max(record.benefit_hits, source.benefit_hits);
        record.boot_working_set |= source.boot_working_set;
    };
    const auto resident = artifacts_.find(key);
    if (resident != artifacts_.end())
        merge_benefit(resident->second);
    if (const auto pending = pending_writebacks_.find(key);
        pending != pending_writebacks_.end())
        merge_benefit(pending->second);
    if (!record.boot_working_set && resident != artifacts_.end())
        resident->second.set_retention_ready(false);
    record.generation = next_disk_generation_locked();
    note_artifact_pc_locked(key.guest_pc);
    const auto [disk, inserted] = disk_artifacts_.try_emplace(key, record);
    bool was_boot = false;
    if (inserted) {
        try {
            disk_order_.push_back(&disk->first);
            if (disk_artifacts_.size() == 1U)
                has_disk_records_.store(true, std::memory_order_release);
        } catch (const std::bad_alloc&) {
            disk_artifacts_.erase(disk);
            throw;
        }
    } else {
        was_boot = disk->second.boot_working_set;
        stats_.boot_working_set_artifacts -= was_boot;
        disk->second = record;
    }
    stats_.boot_working_set_artifacts += record.boot_working_set;
    if (record.boot_working_set && (inserted || !was_boot))
        hotset_dirty_ = true;
    if (resident)
        artifacts_.set_unpersisted(resident, false);
}

JitArtifactStore::AppendResult JitArtifactStore::append_journal(
    const std::filesystem::path& path, const std::filesystem::path& append_path,
    std::uint64_t base_size, std::uint64_t configured_limit,
    std::uint64_t journal_size,
    const std::vector<std::shared_ptr<const BlockArtifact>>& artifacts,
    const std::atomic<bool>* cancel) const
{
    const bool initialize = journal_size == 0U;
    if (initialize) {
        journal_size = artifact_append_magic_v3.size();
    } else {
        std::error_code error;
        const auto actual_size = std::filesystem::file_size(append_path, error);
        if (error || actual_size < journal_size)
            return AppendResult::Failed;
        if (actual_size > journal_size) {
            std::filesystem::resize_file(append_path, journal_size, error);
            if (error)
                return AppendResult::Failed;
        }
    }
    if (journal_size > configured_limit)
        return AppendResult::Failed;
    const auto plan = prepare_indexed_segment(artifacts);
    if (!plan || journal_size > std::numeric_limits<std::uint64_t>::max() -
                                    plan->segment_bytes)
        return AppendResult::Failed;
    const auto end = journal_size + plan->segment_bytes;
    if (end > configured_limit || base_size > configured_limit - end)
        return AppendResult::NotApplicable;
    if (!has_storage_headroom(path, limits_.minimum_free_bytes, plan->segment_bytes))
        return AppendResult::Failed;

    const auto written = append_indexed_segment(
        append_path, journal_size, artifacts, *plan, initialize, cancel);
    if (!written || written->end != end ||
        written->entries.size() != artifacts.size())
        return AppendResult::Failed;
    for (std::size_t index = 0; index < artifacts.size(); ++index) {
        if (written->entries[index].key != artifacts[index]->key)
            return AppendResult::Failed;
    }

    const std::lock_guard lock { mutex_ };
    // The worker retires its batch after success when updating writeback
    // statistics. Synchronous saves retire their own entries here.
    const bool background = cancel != nullptr;
    if (!background && disk_source_path_ != path)
        return AppendResult::NotApplicable;
    disk_source_path_ = path;
    disk_append_path_ = append_path;
    // The segment is committed. A later allocation failure must not let the
    // next writer truncate records already merged from this segment.
    disk_append_valid_bytes_ = end;
    disk_append_indexed_ = false;
    for (std::size_t index = 0; index < artifacts.size(); ++index) {
        const auto& entry = written->entries[index];
        DiskArtifactRecord record { entry.offset, entry.serialized_bytes,
            true, entry.checksum, true };
        record.translation_nanoseconds =
            artifacts[index]->data.translation_nanoseconds;
        merge_disk_record_locked(entry.key, record);
        if (!background)
            retire_writeback_locked(entry.key);
    }
    disk_append_indexed_ = true;
    return AppendResult::Saved;
}

bool JitArtifactStore::compaction_needed() const noexcept
{
    if (!limits_.persistence_enabled || limits_.compaction_bytes == 0U)
        return false;
    std::filesystem::path append_path;
    try {
        const std::lock_guard lock { mutex_ };
        const auto& path = persistence_path_.empty() ? disk_source_path_
                                                     : persistence_path_;
        if (path.empty())
            return false;
        append_path = append_path_for(path);
    } catch (const std::bad_alloc&) {
        return false;
    } catch (const std::system_error&) {
        return false;
    }
    std::error_code error;
    const auto append_bytes = std::filesystem::file_size(append_path, error);
    return !error && append_bytes >= limits_.compaction_bytes;
}

bool JitArtifactStore::compact() const noexcept
{
    return compact_with_result({ }).completed;
}

bool JitArtifactStore::compact(
    CancellationCheck cancellation_check) const noexcept
{
    return compact_with_result(std::move(cancellation_check)).completed;
}

JitArtifactCompactionResult JitArtifactStore::compact_with_result(
    CancellationCheck cancellation_check) const noexcept
{
    JitArtifactCompactionResult result;
    const auto return_started = std::chrono::steady_clock::now();
    const auto finish = [&] {
        result.return_nanoseconds = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now() - return_started)
                .count());
        return result;
    };
    try {
        const auto cancelled = [&] {
            if (!cancellation_check || !cancellation_check())
                return false;
            result.cancelled = true;
            if (result.first_cancellation_observed_nanoseconds == 0U) {
                result.first_cancellation_observed_nanoseconds =
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count());
            }
            return true;
        };
        const CancellationCheck cancellable_check =
            cancellation_check ? CancellationCheck { cancelled }
                               : CancellationCheck { };
        const auto failed = [&] {
            if (!result.cancelled)
                result.failed = true;
            return finish();
        };
        if (cancelled())
            return finish();
        if (!limits_.persistence_enabled || limits_.compaction_bytes == 0U) {
            result.completed = true;
            return finish();
        }
        std::filesystem::path disk_path;
        {
            const std::lock_guard lock { mutex_ };
            disk_path = !persistence_path_.empty() ? persistence_path_
                                                   : disk_source_path_;
        }
        if (disk_path.empty()) {
            result.completed = true;
            return finish();
        }
        {
            if (cancelled())
                return finish();
            const auto lock_started = std::chrono::steady_clock::now();
            auto persistence_lock =
                try_lock_cancellable(persistence_mutex_, cancellable_check);
            if (!persistence_lock) {
                result.lock_wait_nanoseconds = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - lock_started)
                        .count());
                return cancelled() ? finish() : failed();
            }
            std::optional<ArtifactFileLock> file_lock;
            // flock() is deliberately polled in short, cancellable intervals.
            // A compaction request must not leave the guest/UI thread parked
            // behind another writer for hundreds of milliseconds.
            for (unsigned attempt = 0; attempt < 32U && !file_lock; ++attempt) {
                if (cancelled())
                    return finish();
                file_lock = ArtifactFileLock::acquire(
                    disk_path, ArtifactFileLock::Mode::Exclusive, true);
                if (!file_lock) {
                    std::this_thread::sleep_for(
                        std::chrono::milliseconds { 1 });
                }
            }
            if (!file_lock)
                return cancelled() ? finish() : failed();
            if (cancelled())
                return finish();
            result.lock_wait_nanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - lock_started)
                    .count());
            if (!sync_writer_generation(disk_path, file_lock->generation(), false))
                return failed();
            std::error_code error;
            const auto append_bytes =
                std::filesystem::file_size(append_path_for(disk_path), error);
            if (error || append_bytes < limits_.compaction_bytes) {
                result.completed = true;
                return finish();
            }
            if (cancelled())
                return finish();
            if (!begin_coordinated_write(*file_lock, mutex_, external_writer_generation_))
                return failed();
            const auto save_started = std::chrono::steady_clock::now();
            if (!save_full(disk_path, cancellation_check, &result)) {
                result.save_nanoseconds = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now() - save_started)
                        .count());
                return result.cancelled ? finish() : failed();
            }
            result.save_nanoseconds = static_cast<std::uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - save_started)
                    .count());
        }
        if (cancelled())
            return finish();
        auto lock = try_lock_cancellable(mutex_, cancellable_check);
        if (!lock)
            return cancelled() ? finish() : failed();
        if (cancelled())
            return finish();
        ++stats_.compactions;
        result.completed = true;
        return finish();
    } catch (...) {
        if (!result.cancelled)
            result.failed = true;
        return finish();
    }
}

bool JitArtifactStore::load(const std::filesystem::path& path) noexcept
{
    if (!limits_.persistence_enabled || path.empty())
        return false;
    const std::lock_guard persistence_lock { persistence_mutex_ };
    auto file_lock =
        ArtifactFileLock::acquire(path, ArtifactFileLock::Mode::Shared);
    if (!file_lock)
        return false;
    const auto writer_generation = file_lock->generation();
    if (!writer_generation || !load_coordinated(path))
        return false;
    const std::lock_guard lock { mutex_ };
    external_writer_generation_ = *writer_generation;
    return true;
}

bool JitArtifactStore::load_coordinated(
    const std::filesystem::path& path) const noexcept
{
    try {
        if (!limits_.persistence_enabled)
            return false;
        struct DiskEntry {
            const JitArtifactKey* key;
            DiskArtifactRecord record;
        };

        std::error_code size_error;
        const auto file_size = std::filesystem::file_size(path, size_error);
        if (size_error)
            return false;
        const auto configured_limit =
            limits_.persistence_bytes == 0U
                ? maximum_persistence_bytes
                : std::min<std::uintmax_t>(
                      limits_.persistence_bytes, maximum_persistence_bytes);
        if (file_size > configured_limit)
            return false;
        if (file_size > std::numeric_limits<std::uint64_t>::max())
            return false;
        const auto indexed =
            read_snapshot_index(path, static_cast<std::uint64_t>(file_size));
        if (!indexed)
            return false;
        std::vector<JitArtifactKey> persisted_hotset_order;
        std::unordered_set<JitArtifactKey, JitArtifactKeyHash> persisted_hotset;
        if (const auto hotset =
                read_hotset(hotset_path_for(path), indexed->snapshot_id)) {
            persisted_hotset_order = *hotset;
            persisted_hotset.reserve(hotset->size());
            for (const auto& key : *hotset)
                persisted_hotset.insert(key);
        }

        DiskArtifactMap loaded_index;
        loaded_index.reserve(indexed->entries.size());
        std::vector<DiskEntry> scanned;
        scanned.reserve(indexed->entries.size());
        for (const auto& entry : indexed->entries) {
            const DiskArtifactRecord record { entry.offset,
                entry.serialized_bytes, false, entry.checksum, true, 0U };
            const auto [indexed_entry, inserted] =
                loaded_index.emplace(entry.key, record);
            if (!inserted)
                return false;
            indexed_entry->second.boot_working_set =
                persisted_hotset.contains(entry.key);
            scanned.push_back(
                DiskEntry { &indexed_entry->first, indexed_entry->second });
        }

        const auto append_path = append_path_for(path);
        const auto journal = scan_artifact_journal(append_path);
        if (journal.exists &&
            journal.file_size > configured_limit - file_size) {
            return false;
        }
        if (journal.header_valid) {
            for (const auto& entry : journal.entries) {
                const DiskArtifactRecord record { entry.offset,
                    entry.serialized_bytes, true, entry.checksum,
                    entry.checksum_valid, 0U };
                const auto [indexed_entry, inserted] =
                    loaded_index.insert_or_assign(entry.key, record);
                static_cast<void>(inserted);
                indexed_entry->second.boot_working_set =
                    persisted_hotset.contains(entry.key);
                scanned.push_back(
                    DiskEntry { &indexed_entry->first, indexed_entry->second });
            }
        }
        std::vector<DiskEntry> unique;
        unique.reserve(scanned.size());
        for (const auto& entry : scanned) {
            const auto latest = loaded_index.find(*entry.key);
            if (latest != loaded_index.end() &&
                latest->second.offset == entry.record.offset &&
                latest->second.append_log == entry.record.append_log) {
                unique.push_back(entry);
            }
        }

        std::vector<DiskEntry> prefetch;
        std::size_t prefetch_bytes = 0;
        std::uint64_t hotset_skipped_byte_limit = 0U;
        if (limits_.startup_prefetch_entries != 0U &&
            limits_.startup_prefetch_bytes != 0U) {
            for (const auto& hotset_key : persisted_hotset_order) {
                const auto iterator = loaded_index.find(hotset_key);
                if (iterator == loaded_index.end() ||
                    prefetch.size() >= limits_.startup_prefetch_entries ||
                    iterator->second.serialized_bytes >
                        std::numeric_limits<std::size_t>::max()) {
                    continue;
                }
                const auto bytes =
                    static_cast<std::size_t>(iterator->second.serialized_bytes);
                if (bytes > limits_.startup_prefetch_bytes ||
                    prefetch_bytes > limits_.startup_prefetch_bytes - bytes) {
                    if (hotset_skipped_byte_limit !=
                        std::numeric_limits<std::uint64_t>::max()) {
                        ++hotset_skipped_byte_limit;
                    }
                    continue;
                }
                prefetch.push_back(
                    DiskEntry { &iterator->first, iterator->second });
                prefetch_bytes += bytes;
            }
        }
        std::vector<JitArtifactKey> background_hotset_keys;
        background_hotset_keys.reserve(prefetch.size());
        for (const auto& entry : prefetch) {
            background_hotset_keys.push_back(*entry.key);
        }

        std::vector<const JitArtifactKey*> loaded_order;
        loaded_order.reserve(unique.size());
        for (const auto& entry : unique) {
            loaded_order.push_back(entry.key);
        }
        std::filesystem::path loaded_source_path { path };
        std::filesystem::path loaded_append_path { append_path };

        const std::lock_guard lock { mutex_ };
        stats_.disk_records_indexed = loaded_index.size();
        stats_.index_bytes = indexed->index_bytes;
        if (journal.index_bytes <=
            std::numeric_limits<std::uint64_t>::max() - stats_.index_bytes) {
            stats_.index_bytes += journal.index_bytes;
        }
        stats_.hotset_candidates = persisted_hotset_order.size();
        stats_.hotset_skipped_byte_limit = hotset_skipped_byte_limit;
        stats_.startup_payloads_prefetched = 0U;
        stats_.hotset_selected = 0U;
        stats_.startup_prefetch_bytes = 0U;
        std::uint64_t disk_boot_count = 0;
        for (auto& entry : loaded_index) {
            const auto previous = disk_artifacts_.find(entry.first);
            if (previous != disk_artifacts_.end()) {
                entry.second.benefit_generation =
                    previous->second.benefit_generation;
                entry.second.benefit_hits = previous->second.benefit_hits;
                entry.second.translation_nanoseconds =
                    std::max(entry.second.translation_nanoseconds,
                        previous->second.translation_nanoseconds);
                benefit_generation_ = std::max(
                    benefit_generation_, entry.second.benefit_generation);
            }
            const auto resident = artifacts_.find(entry.first);
            const auto pending = pending_writebacks_.find(entry.first);
            entry.second.boot_working_set =
                persisted_hotset.contains(entry.first) ||
                (resident != artifacts_.end() &&
                    resident->second.boot_working_set) ||
                (pending != pending_writebacks_.end() &&
                    pending->second.boot_working_set);
            disk_boot_count += entry.second.boot_working_set;
            if (!entry.second.boot_working_set && resident != artifacts_.end())
                resident->second.set_retention_ready(false);
        }
        for (auto& entry : loaded_index) {
            note_artifact_pc_locked(entry.first.guest_pc);
            entry.second.generation = next_disk_generation_locked();
        }
        disk_artifacts_ = std::move(loaded_index);
        stats_.boot_working_set_artifacts = disk_boot_count;
        refresh_resident_backing_locked();
        has_disk_records_.store(!disk_artifacts_.empty(), std::memory_order_release);
        if (!disk_artifacts_.empty())
            portable_artifacts_available_.store(true, std::memory_order_release);
        disk_order_ = std::move(loaded_order);
        disk_source_path_ = std::move(loaded_source_path);
        disk_append_path_ = std::move(loaded_append_path);
        disk_snapshot_id_ = indexed->snapshot_id;
        disk_append_valid_bytes_ =
            journal.header_valid ? journal.valid_bytes : 0U;
        disk_append_indexed_ = !journal.header_valid || journal.indexed;
        for (const auto& key : background_hotset_keys) {
            if (background_prepare_pending_.size() >=
                    maximum_background_prepare_entries ||
                background_prepare_pending_.contains(key) ||
                background_prepared_.contains(key)) {
                continue;
            }
            if (!queue_background_prepare_locked(
                    key, JitArtifactRetention::BootWorkingSet))
                break;
            ++stats_.background_prepare_requests;
            ++stats_.hotset_selected;
        }
        publication_generation_.fetch_add(1U, std::memory_order_release);
        writeback_condition_.notify_one();
        return true;
    } catch (...) {
        return false;
    }
}

JitArtifactStore::AppendResult JitArtifactStore::append_new_artifacts(
    const std::filesystem::path& path, bool hotset_only) const noexcept
{
    try {
        std::error_code base_error;
        const auto base_size = std::filesystem::file_size(path, base_error);
        if (base_error)
            return AppendResult::NotApplicable;
        if (base_size > maximum_persistence_bytes)
            return AppendResult::Failed;

        const auto configured_limit =
            limits_.persistence_bytes == 0U
                ? maximum_persistence_bytes
                : std::min<std::uintmax_t>(
                      limits_.persistence_bytes, maximum_persistence_bytes);
        if (base_size > configured_limit)
            return AppendResult::Failed;

        const auto append_path = append_path_for(path);
        const auto journal = hotset_only ? ArtifactJournalScan {} : scan_artifact_journal(append_path);
        std::vector<std::shared_ptr<const BlockArtifact>> new_artifacts;
        if (!hotset_only) {
            const std::lock_guard lock { mutex_ };
            if (journal.header_valid) {
                disk_append_path_ = append_path;
                disk_append_valid_bytes_ = journal.valid_bytes;
                disk_append_indexed_ = journal.indexed;
                for (const auto& entry : journal.entries) {
                    DiskArtifactRecord record { entry.offset,
                        entry.serialized_bytes, true, entry.checksum,
                        entry.checksum_valid, 0U };
                    const auto existing = disk_artifacts_.find(entry.key);
                    const bool changed =
                        existing == disk_artifacts_.end() ||
                        existing->second.offset != record.offset ||
                        existing->second.serialized_bytes !=
                            record.serialized_bytes ||
                        existing->second.append_log != record.append_log ||
                        existing->second.checksum_valid !=
                            record.checksum_valid ||
                        (record.checksum_valid &&
                            existing->second.checksum != record.checksum);
                    if (changed) {
                        if (existing != disk_artifacts_.end()) {
                            record.benefit_generation =
                                existing->second.benefit_generation;
                            record.benefit_hits = existing->second.benefit_hits;
                            record.translation_nanoseconds =
                                existing->second.translation_nanoseconds;
                            record.boot_working_set =
                                existing->second.boot_working_set;
                        }
                        merge_disk_record_locked(entry.key, record);
                    }
                }
                if (!disk_artifacts_.empty())
                    portable_artifacts_available_.store(
                        true, std::memory_order_release);
            }

            for (auto pending = writeback_order_.begin();
                pending != writeback_order_.end();) {
                if (!disk_artifacts_.contains(**pending)) {
                    ++pending;
                    continue;
                }
                const auto* persisted_key = *pending;
                ++pending;
                retire_writeback_locked(*persisted_key);
            }

            new_artifacts.reserve(artifacts_.unpersisted() + pending_writebacks_.size());
            if (artifacts_.unpersisted()) {
                for (auto* slot = artifacts_.front(); slot; slot = artifacts_.next(slot)) {
                    if (slot->second.unpersisted)
                        new_artifacts.push_back(slot->second.artifact);
                }
            }
            // Persisted writebacks were retired above. Prefer a portable
            // resident payload when both queues contain the same key.
            for (const auto* key : writeback_order_) {
                const auto resident = artifacts_.find(*key);
                if (resident == artifacts_.end() ||
                    resident->second.artifact->data.native_only())
                    new_artifacts.push_back(pending_writebacks_.at(key).artifact);
            }
            if (new_artifacts.size() > maximum_artifacts ||
                disk_artifacts_.size() >
                    maximum_artifacts -
                        static_cast<std::uint32_t>(new_artifacts.size())) {
                return AppendResult::Failed;
            }
        }

        if (journal.header_valid && !journal.indexed) {
            return AppendResult::NotApplicable;
        }
        const auto publish_hotset_if_dirty = [&]() -> AppendResult {
            std::optional<HotsetSnapshot> snapshot;
            {
                const std::shared_lock lock { mutex_ };
                snapshot = hotset_snapshot_locked();
            }
            if (!snapshot)
                return AppendResult::Saved;
            if (!snapshot->candidates.empty() && !prepare_portable_persistence())
                return AppendResult::Failed;
            std::sort(snapshot->candidates.begin(), snapshot->candidates.end(),
                [](const HotsetCandidate& left, const HotsetCandidate& right) {
                    if (left.benefit_hits != right.benefit_hits) {
                        return left.benefit_hits > right.benefit_hits;
                    }
                    if (left.translation_nanoseconds !=
                        right.translation_nanoseconds) {
                        return left.translation_nanoseconds >
                               right.translation_nanoseconds;
                    }
                    if (left.benefit_generation != right.benefit_generation) {
                        return left.benefit_generation >
                               right.benefit_generation;
                    }
                    return key_order_token(left.key) <
                           key_order_token(right.key);
                });
            if (snapshot->candidates.size() > maximum_hotset_entries) {
                snapshot->candidates.resize(maximum_hotset_entries);
            }
            std::vector<const JitArtifactKey*> keys;
            keys.reserve(snapshot->candidates.size());
            for (const auto& candidate : snapshot->candidates) {
                keys.push_back(&candidate.key);
            }
            if (!write_hotset_file(
                    hotset_path_for(path), keys, snapshot->snapshot_id)) {
                return AppendResult::Failed;
            }
            {
                const std::lock_guard lock { mutex_ };
                if (hotset_mutation_generation_ ==
                        snapshot->mutation_generation &&
                    disk_index_generation_ == snapshot->disk_index_generation &&
                    benefit_generation_ == snapshot->benefit_generation &&
                    disk_snapshot_id_ == snapshot->snapshot_id) {
                    hotset_dirty_ = false;
                }
            }
            return AppendResult::Saved;
        };
        if (new_artifacts.empty()) {
            return publish_hotset_if_dirty();
        }
        if (!prepare_portable_persistence())
            return AppendResult::Failed;

        const auto result = append_journal(path, append_path, base_size,
            configured_limit, journal.header_valid ? journal.valid_bytes : 0U,
            new_artifacts, nullptr);
        return result == AppendResult::Saved ? publish_hotset_if_dirty() : result;
    } catch (...) {
        return AppendResult::Failed;
    }
}

bool JitArtifactStore::save() const noexcept
{
    return persistence_path_.empty() || save(persistence_path_);
}

bool JitArtifactStore::save(const std::filesystem::path& path) const noexcept
{
    if (path.empty())
        return false;
    if (!limits_.persistence_enabled)
        return true;
    const std::lock_guard persistence_lock { persistence_mutex_ };
    auto file_lock =
        ArtifactFileLock::acquire(path, ArtifactFileLock::Mode::Exclusive);
    if (!file_lock)
        return false;
    if (!sync_writer_generation(path, file_lock->generation(), true))
        return false;
    // The writer generation is synchronized and the file lock keeps this
    // index current. Don't advance (and fsync) the generation for a no-op.
    bool same_source;
    bool hotset_only;
    bool clean;
    {
        const std::shared_lock lock { mutex_ };
        same_source = disk_source_path_ == path;
        hotset_only = same_source && disk_append_indexed_ &&
            !artifacts_.unpersisted() && pending_writebacks_.empty();
        clean = hotset_only && !hotset_dirty_;
    }
    if (clean) {
        std::error_code error;
        const auto bytes = std::filesystem::file_size(path, error);
        if (!error)
            return bytes <= maximum_persistence_bytes &&
                (!limits_.persistence_bytes || bytes <= limits_.persistence_bytes);
    }
    if (!begin_coordinated_write(*file_lock, mutex_, external_writer_generation_))
        return false;
    if (!same_source)
        return save_full(path);
    const auto append_result = append_new_artifacts(path, hotset_only);
    if (append_result == AppendResult::Saved)
        return true;
    if (append_result == AppendResult::Failed)
        return false;
    return save_full(path);
}

bool JitArtifactStore::finalize() const noexcept
{
    const auto finish = [this](bool success) {
        const std::lock_guard lock { mutex_ };
        if (success) {
            ++stats_.finalizations;
        } else {
            ++stats_.finalization_failures;
        }
        return success;
    };
    try {
        if (!limits_.persistence_enabled || persistence_path_.empty()) {
            return finish(true);
        }
        const auto& path = persistence_path_;
        const std::lock_guard persistence_lock { persistence_mutex_ };
        auto file_lock =
            ArtifactFileLock::acquire(path, ArtifactFileLock::Mode::Exclusive);
        if (!file_lock)
            return finish(false);
        if (!sync_writer_generation(path, file_lock->generation(), true))
            return finish(false);
        if (!begin_coordinated_write(*file_lock, mutex_, external_writer_generation_))
            return finish(false);
        return finish(save_full(path));
    } catch (const std::system_error&) {
        // A lock failed. Do not try to reacquire it to update statistics.
        return false;
    }
}

bool JitArtifactStore::save_full(
    const std::filesystem::path& path) const noexcept
{
    return save_full(path, { }, nullptr);
}

bool JitArtifactStore::save_full(const std::filesystem::path& path,
    const CancellationCheck& cancellation_check) const noexcept
{
    return save_full(path, cancellation_check, nullptr);
}

bool JitArtifactStore::save_full(const std::filesystem::path& path,
    const CancellationCheck& cancellation_check,
    JitArtifactCompactionResult* compaction_result) const noexcept
{
    try {
        CompactionProgress progress { compaction_result };
        const auto cancelled = [&] {
            if (!cancellation_check || !cancellation_check())
                return false;
            if (compaction_result != nullptr) {
                compaction_result->cancelled = true;
                if (compaction_result
                        ->first_cancellation_observed_nanoseconds == 0U) {
                    compaction_result->first_cancellation_observed_nanoseconds =
                        static_cast<std::uint64_t>(std::chrono::duration_cast<
                            std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                                .count());
                }
                compaction_result->bytes_before_cancel = progress.bytes_written;
                compaction_result->records_before_cancel =
                    progress.records_written;
            }
            return true;
        };
        const CancellationCheck cancellable_check =
            cancellation_check ? CancellationCheck { cancelled }
                               : CancellationCheck { };
        if (cancelled())
            return false;
        if (path.empty())
            return false;
        struct SaveEntry {
            const JitArtifactKey* key;
            std::shared_ptr<const BlockArtifact> artifact;
            DiskArtifactRecord disk_record;
            bool resident { };
            bool boot_working_set { };
        };

        std::vector<SaveEntry> entries;
        std::filesystem::path source_path;
        std::filesystem::path append_source_path;
        std::uint64_t saved_hotset_mutation_generation = 0U;
        std::uint64_t saved_benefit_generation = 0U;
        {
            const CompactionPhaseTimer snapshot_timer { compaction_result,
                &JitArtifactCompactionResult::snapshot_nanoseconds };
            auto lock = try_lock_cancellable(mutex_, cancellable_check);
            if (!lock) {
                static_cast<void>(cancelled());
                return false;
            }
            entries.reserve(disk_artifacts_.size() + artifacts_.size() +
                            pending_writebacks_.size());
            std::unordered_set<const JitArtifactKey*, JitArtifactKeyPointerHash,
                JitArtifactKeyPointerEqual>
                emitted;
            emitted.reserve(disk_artifacts_.size() + artifacts_.size() +
                            pending_writebacks_.size());
            std::size_t snapshot_entries_examined { };
            const auto snapshot_cancelled = [&] {
                // Keep cancellation latency bounded while this potentially
                // large metadata snapshot holds mutex_. A 64-entry interval
                // avoids an atomic token read on every map/list visit.
                constexpr std::size_t cancellation_interval = 64U;
                const bool check =
                    snapshot_entries_examined++ % cancellation_interval == 0U;
                return check && cancelled();
            };
            const auto append_disk_entry = [&entries, &emitted, this](
                                               const JitArtifactKey& key) {
                const auto disk = disk_artifacts_.find(key);
                if (disk == disk_artifacts_.end() ||
                    !emitted.insert(&disk->first).second) {
                    return;
                }
                const auto resident = artifacts_.find(key);
                if (resident != artifacts_.end() &&
                    !resident->second.artifact->data.native_only()) {
                    auto record = disk->second;
                    record.benefit_generation =
                        std::max(record.benefit_generation,
                            resident->second.benefit_generation);
                    record.benefit_hits = std::max(
                        record.benefit_hits, resident->second.benefit_hits);
                    record.boot_working_set = record.boot_working_set ||
                                              resident->second.boot_working_set;
                    entries.push_back(
                        SaveEntry { &disk->first, resident->second.artifact,
                            record, true, record.boot_working_set });
                } else if (const auto pending = pending_writebacks_.find(key);
                    pending != pending_writebacks_.end()) {
                    auto record = disk->second;
                    record.benefit_generation =
                        std::max(record.benefit_generation,
                            pending->second.benefit_generation);
                    record.benefit_hits = std::max(
                        record.benefit_hits, pending->second.benefit_hits);
                    record.boot_working_set = record.boot_working_set ||
                                              pending->second.boot_working_set;
                    entries.push_back(
                        SaveEntry { &disk->first, pending->second.artifact,
                            record, true, record.boot_working_set });
                } else {
                    entries.push_back(SaveEntry { &disk->first, { },
                        disk->second, false, disk->second.boot_working_set });
                }
            };
            for (const auto* key : disk_order_) {
                if (snapshot_cancelled())
                    return false;
                append_disk_entry(*key);
            }
            for (const auto& entry : disk_artifacts_) {
                if (snapshot_cancelled())
                    return false;
                append_disk_entry(entry.first);
            }
            const auto append_resident_entry = [&entries, &emitted, this](
                                                   const JitArtifactKey& key,
                                                   ArtifactMap::iterator resident) {
                if (resident != artifacts_.end() && resident->second.artifact->data.native_only())
                    return;
                if (!emitted.insert(&key).second)
                    return;
                if (resident != artifacts_.end()) {
                    DiskArtifactRecord record;
                    record.benefit_generation =
                        resident->second.benefit_generation;
                    record.benefit_hits = resident->second.benefit_hits;
                    record.boot_working_set = resident->second.boot_working_set;
                    entries.push_back(
                        SaveEntry { &resident->second.artifact->key,
                            resident->second.artifact, record, true,
                            record.boot_working_set });
                    return;
                }
                const auto pending = pending_writebacks_.find(key);
                if (pending != pending_writebacks_.end()) {
                    DiskArtifactRecord record;
                    record.benefit_generation =
                        pending->second.benefit_generation;
                    record.benefit_hits = pending->second.benefit_hits;
                    record.boot_working_set = pending->second.boot_working_set;
                    entries.push_back(
                        SaveEntry { &pending->second.artifact->key,
                            pending->second.artifact, record, true,
                            record.boot_working_set });
                }
            };
            for (auto* slot = artifacts_.front(); slot; slot = artifacts_.next(slot)) {
                if (snapshot_cancelled())
                    return false;
                append_resident_entry(*slot->key(), slot);
            }
            for (const auto* key : writeback_order_) {
                if (snapshot_cancelled())
                    return false;
                append_resident_entry(*key, artifacts_.find(key));
            }
            for (const auto& entry : pending_writebacks_) {
                if (snapshot_cancelled())
                    return false;
                append_resident_entry(*entry.first, artifacts_.find(entry.first));
            }
            for (auto& entry : entries) {
                if (snapshot_cancelled())
                    return false;
                if (entry.disk_record.benefit_generation == 0U &&
                    entry.boot_working_set) {
                    entry.disk_record.benefit_generation =
                        next_benefit_generation_locked();
                }
                if (entry.resident) {
                    entry.disk_record.translation_nanoseconds =
                        std::max(entry.disk_record.translation_nanoseconds,
                            entry.artifact->data.translation_nanoseconds);
                }
            }
            source_path = disk_source_path_;
            append_source_path = disk_append_path_;
            saved_hotset_mutation_generation = hotset_mutation_generation_;
            saved_benefit_generation = benefit_generation_;
        }

        if (cancelled())
            return false;
        if (entries.size() > maximum_artifacts)
            return false;
        if (!entries.empty() && !prepare_portable_persistence())
            return false;
        std::vector<std::uint64_t> record_bytes;
        record_bytes.reserve(entries.size());
        for (const auto& entry : entries) {
            if (cancelled())
                return false;
            std::uint64_t bytes = 0;
            if (entry.resident) {
                const auto artifact_size =
                    serialized_artifact_bytes(entry.artifact->data);
                if (!artifact_size ||
                    *artifact_size >
                        std::numeric_limits<std::uint64_t>::max()) {
                    return false;
                }
                bytes = static_cast<std::uint64_t>(*artifact_size);
            } else {
                bytes = entry.disk_record.serialized_bytes;
            }
            record_bytes.push_back(bytes);
        }

        const auto configured_limit =
            limits_.persistence_bytes == 0U
                ? maximum_persistence_bytes
                : std::min<std::uintmax_t>(
                      limits_.persistence_bytes, maximum_persistence_bytes);
        constexpr auto fixed_snapshot_bytes = artifact_header_bytes +
                                              artifact_index_v2_header_bytes +
                                              artifact_footer_bytes;
        if (configured_limit < fixed_snapshot_bytes)
            return false;

        struct QuotaEvictedKey {
            const JitArtifactKey* key { };
            std::shared_ptr<const BlockArtifact> owner;
        };
        std::vector<QuotaEvictedKey> quota_evicted_keys;
        std::vector<const JitArtifactKey*> index_keys;
        index_keys.reserve(entries.size());
        for (const auto& entry : entries)
            index_keys.push_back(entry.key);
        auto index_layout = build_compact_index_layout(index_keys, cancelled);
        if (!index_layout)
            return false;
        auto compact_index_size = index_layout->serialized_bytes();
        if (!compact_index_size)
            return false;
        auto index_size = *compact_index_size;
        std::uint64_t candidate_total =
            artifact_header_bytes + index_size + artifact_footer_bytes;
        for (const auto bytes : record_bytes) {
            if (cancelled())
                return false;
            if (bytes >
                std::numeric_limits<std::uint64_t>::max() - candidate_total) {
                return false;
            }
            candidate_total += bytes;
        }

        if (candidate_total > configured_limit) {
            std::vector<std::size_t> candidates;
            candidates.reserve(entries.size());
            for (std::size_t index = 0; index < entries.size(); ++index) {
                if (cancelled())
                    return false;
                candidates.push_back(index);
            }
            if (!stable_sort_cancellable(
                    candidates,
                    [&entries, &record_bytes](
                        std::size_t left, std::size_t right) {
                        const auto& left_entry = entries[left];
                        const auto& right_entry = entries[right];
                        if (left_entry.boot_working_set !=
                            right_entry.boot_working_set) {
                            return left_entry.boot_working_set;
                        }
                        if (left_entry.resident != right_entry.resident) {
                            return left_entry.resident;
                        }
                        if (left_entry.disk_record.benefit_hits !=
                            right_entry.disk_record.benefit_hits) {
                            return left_entry.disk_record.benefit_hits >
                                   right_entry.disk_record.benefit_hits;
                        }
                        if (left_entry.disk_record.translation_nanoseconds !=
                            right_entry.disk_record.translation_nanoseconds) {
                            return left_entry.disk_record
                                       .translation_nanoseconds >
                                   right_entry.disk_record
                                       .translation_nanoseconds;
                        }
                        if (left_entry.disk_record.benefit_generation !=
                            right_entry.disk_record.benefit_generation) {
                            return left_entry.disk_record.benefit_generation >
                                   right_entry.disk_record.benefit_generation;
                        }
                        return record_bytes[left] < record_bytes[right];
                    },
                    cancelled)) {
                return false;
            }

            std::unordered_set<ArtifactIndexImage, ArtifactIndexImageHash>
                selected_images;
            std::unordered_set<ArtifactIndexProfile, ArtifactIndexProfileHash>
                selected_profiles;
            selected_images.reserve(
                std::min<std::size_t>(entries.size(), 1024U));
            selected_profiles.reserve(
                std::min<std::size_t>(entries.size(), 16U));
            std::vector<bool> selected(entries.size());
            std::uint64_t selected_bytes = fixed_snapshot_bytes;
            for (const auto index : candidates) {
                if (cancelled())
                    return false;
                const auto image = index_image_for(*entries[index].key);
                const auto profile = index_profile_for(*entries[index].key);
                const bool new_image = !selected_images.contains(image);
                const bool new_profile = !selected_profiles.contains(profile);
                std::uint64_t additional =
                    record_bytes[index] + artifact_index_v2_entry_bytes;
                if (new_image)
                    additional += artifact_index_image_bytes;
                if (new_profile)
                    additional += artifact_index_profile_bytes;
                if (additional > configured_limit - selected_bytes)
                    continue;
                selected[index] = true;
                selected_bytes += additional;
                if (new_image)
                    selected_images.insert(image);
                if (new_profile)
                    selected_profiles.insert(profile);
            }

            std::vector<std::size_t> retained_indices;
            retained_indices.reserve(entries.size());
            quota_evicted_keys.reserve(entries.size());
            for (std::size_t index = 0; index < entries.size(); ++index) {
                if (selected[index]) {
                    retained_indices.push_back(index);
                } else {
                    quota_evicted_keys.push_back(QuotaEvictedKey {
                        entries[index].key, entries[index].artifact });
                }
            }
            if (!stable_sort_cancellable(
                    retained_indices,
                    [&entries](std::size_t left, std::size_t right) {
                        if (entries[left].boot_working_set !=
                            entries[right].boot_working_set) {
                            // The on-disk order is the restart recency proxy.
                            // Keep protected records at the recent end even
                            // before their process next runs.
                            return !entries[left].boot_working_set;
                        }
                        return entries[left].disk_record.benefit_generation <
                               entries[right].disk_record.benefit_generation;
                    },
                    cancelled)) {
                return false;
            }
            std::vector<SaveEntry> retained_entries;
            std::vector<std::uint64_t> retained_record_bytes;
            retained_entries.reserve(retained_indices.size());
            retained_record_bytes.reserve(retained_indices.size());
            for (const auto index : retained_indices) {
                retained_entries.push_back(std::move(entries[index]));
                retained_record_bytes.push_back(record_bytes[index]);
            }
            entries = std::move(retained_entries);
            record_bytes = std::move(retained_record_bytes);

            index_keys.clear();
            index_keys.reserve(entries.size());
            for (const auto& entry : entries)
                index_keys.push_back(entry.key);
            index_layout = build_compact_index_layout(index_keys, cancelled);
            if (!index_layout)
                return false;
            compact_index_size = index_layout->serialized_bytes();
            if (!compact_index_size)
                return false;
            index_size = *compact_index_size;
        }

        std::vector<const SaveEntry*> hotset_entries;
        hotset_entries.reserve(entries.size());
        for (const auto& entry : entries) {
            if (entry.boot_working_set) {
                hotset_entries.push_back(&entry);
            }
        }
        if (!stable_sort_cancellable(
                hotset_entries,
                [](const auto* left, const auto* right) {
                    if (left->disk_record.benefit_hits !=
                        right->disk_record.benefit_hits) {
                        return left->disk_record.benefit_hits >
                               right->disk_record.benefit_hits;
                    }
                    if (left->disk_record.translation_nanoseconds !=
                        right->disk_record.translation_nanoseconds) {
                        return left->disk_record.translation_nanoseconds >
                               right->disk_record.translation_nanoseconds;
                    }
                    if (left->disk_record.benefit_generation !=
                        right->disk_record.benefit_generation) {
                        return left->disk_record.benefit_generation >
                               right->disk_record.benefit_generation;
                    }
                    return key_order_token(*left->key) <
                           key_order_token(*right->key);
                },
                cancelled)) {
            return false;
        }
        if (hotset_entries.size() > maximum_hotset_entries) {
            hotset_entries.resize(maximum_hotset_entries);
        }
        std::vector<const JitArtifactKey*> hotset_keys;
        hotset_keys.reserve(hotset_entries.size());
        for (const auto* entry : hotset_entries)
            hotset_keys.push_back(entry->key);

        std::size_t serialized_size = artifact_header_bytes;
        bool needs_source = false;
        bool needs_append_source = false;
        for (std::size_t index = 0; index < entries.size(); ++index) {
            if (cancelled())
                return false;
            const auto bytes = record_bytes[index];
            if (bytes > std::numeric_limits<std::size_t>::max() ||
                static_cast<std::size_t>(bytes) >
                    std::numeric_limits<std::size_t>::max() - serialized_size) {
                return false;
            }
            serialized_size += static_cast<std::size_t>(bytes);
            if (!entries[index].resident) {
                if (entries[index].disk_record.append_log) {
                    needs_append_source = true;
                } else {
                    needs_source = true;
                }
            }
        }
        if (serialized_size >
                std::numeric_limits<std::size_t>::max() - index_size ||
            serialized_size + index_size >
                std::numeric_limits<std::size_t>::max() -
                    artifact_footer_bytes) {
            return false;
        }
        const auto total_size =
            serialized_size + index_size + artifact_footer_bytes;
        if (total_size > configured_limit ||
            total_size > maximum_persistence_bytes) {
            return false;
        }
        if (!has_storage_headroom(path, limits_.minimum_free_bytes,
                static_cast<std::uintmax_t>(total_size))) {
            return false;
        }
        std::filesystem::path new_source_path { path };
        std::ifstream source;
        if (needs_source) {
            if (source_path.empty())
                return false;
            source.open(source_path, std::ios::binary);
            if (!source)
                return false;
        }
        std::ifstream append_source;
        if (needs_append_source) {
            if (append_source_path.empty())
                return false;
            append_source.open(append_source_path, std::ios::binary);
            if (!append_source)
                return false;
        }
        const auto parent = path.parent_path();
        if (!parent.empty())
            std::filesystem::create_directories(parent);
        const auto temporary = std::filesystem::path {
            path.string() + ".tmp-" +
            std::to_string(
                std::hash<std::thread::id> { }(std::this_thread::get_id())) +
            "-" +
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count())
        };
        TemporaryPathCleanup temporary_cleanup { compaction_result };
        temporary_cleanup.set(temporary);
        const auto hotset_path = hotset_path_for(path);
        const auto hotset_temporary = std::filesystem::path {
            hotset_path.string() + ".tmp-" +
            std::to_string(
                std::hash<std::thread::id> { }(std::this_thread::get_id())) +
            "-" +
            std::to_string(
                std::chrono::steady_clock::now().time_since_epoch().count())
        };
        TemporaryPathCleanup hotset_cleanup { compaction_result };
        hotset_cleanup.set(hotset_temporary);
        {
            std::ofstream stream { temporary,
                std::ios::binary | std::ios::trunc };
            if (!stream)
                return false;
            stream.write(artifact_magic.data(),
                static_cast<std::streamsize>(artifact_magic.size()));
            write_u32(stream, static_cast<std::uint32_t>(entries.size()));
            std::uint64_t output_offset =
                artifact_magic.size() + sizeof(std::uint32_t);
            std::vector<DiskArtifactRecord> output_records;
            output_records.reserve(entries.size());
            for (std::size_t index = 0; index < entries.size(); ++index) {
                if (cancelled())
                    return false;
                const auto& entry = entries[index];
                const auto bytes = record_bytes[index];
                auto& source_stream =
                    entry.disk_record.append_log ? append_source : source;
                if (!entry.resident && entry.disk_record.checksum_valid) {
                    const auto& record_source = entry.disk_record.append_log
                                                    ? append_source_path
                                                    : source_path;
                    const auto source_checksum = sha256_file(record_source,
                        entry.disk_record.offset, bytes, cancelled);
                    if (cancelled())
                        return false;
                    if (!source_checksum ||
                        *source_checksum != entry.disk_record.checksum) {
                        return false;
                    }
                }
                const bool written =
                    entry.resident ? write_artifact(stream, *entry.artifact,
                                         cancelled, &progress)
                                   : copy_disk_record(source_stream, stream,
                                         entry.disk_record.offset, bytes,
                                         cancelled, &progress);
                if (!written)
                    return false;
                if (progress.records_written !=
                    std::numeric_limits<std::uint64_t>::max()) {
                    ++progress.records_written;
                }
                auto output_record = DiskArtifactRecord { output_offset, bytes,
                    false, { }, false, 0U };
                output_record.benefit_generation =
                    entry.disk_record.benefit_generation;
                output_record.benefit_hits = entry.disk_record.benefit_hits;
                output_record.translation_nanoseconds =
                    entry.disk_record.translation_nanoseconds;
                output_record.boot_working_set = entry.boot_working_set;
                output_records.push_back(std::move(output_record));
                if (output_offset >
                    std::numeric_limits<std::uint64_t>::max() - bytes) {
                    return false;
                }
                output_offset += bytes;
            }
            stream.flush();
            if (!stream ||
                stream.tellp() != static_cast<std::streamoff>(output_offset)) {
                return false;
            }
            stream.close();
            if (!stream || output_offset != serialized_size)
                return false;

            for (std::size_t index = 0; index < entries.size(); ++index) {
                if (cancelled())
                    return false;
                const auto checksum =
                    sha256_file(temporary, output_records[index].offset,
                        output_records[index].serialized_bytes, cancelled);
                if (!checksum)
                    return false;
                output_records[index].checksum = *checksum;
                output_records[index].checksum_valid = true;
            }

            const auto index_offset = output_offset;
            std::vector<SnapshotArtifactWriteEntry> indexed_entries;
            indexed_entries.reserve(entries.size());
            for (std::size_t index = 0; index < entries.size(); ++index) {
                indexed_entries.push_back(SnapshotArtifactWriteEntry {
                    entries[index].key, output_records[index].offset,
                    output_records[index].serialized_bytes,
                    output_records[index].checksum });
            }
            const auto encoded_index =
                encode_compact_index(*index_layout, indexed_entries, cancelled);
            if (cancelled())
                return false;
            if (!encoded_index || encoded_index->size() != index_size)
                return false;
            std::ofstream index_stream { temporary,
                std::ios::binary | std::ios::app };
            if (!index_stream)
                return false;
            if (!write_bytes_cancellable(index_stream, encoded_index->data(),
                    encoded_index->size(), cancelled, &progress)) {
                return false;
            }
            index_stream.flush();
            if (!index_stream ||
                index_stream.tellp() !=
                    static_cast<std::streamoff>(index_offset + index_size)) {
                return false;
            }
            index_stream.close();
            if (!index_stream)
                return false;
            const auto index_checksum = sha256(*encoded_index);
            if (!write_hotset_contents(hotset_temporary, hotset_keys,
                    index_checksum, cancelled, &progress)) {
                return false;
            }

            std::ofstream footer_stream { temporary,
                std::ios::binary | std::ios::app };
            if (!footer_stream)
                return false;
            footer_stream.write(artifact_footer_magic.data(),
                static_cast<std::streamsize>(artifact_footer_magic.size()));
            write_u64(footer_stream, index_offset);
            write_u64(footer_stream, static_cast<std::uint64_t>(index_size));
            write_u32(
                footer_stream, static_cast<std::uint32_t>(entries.size()));
            write_identity(footer_stream, index_checksum);
            footer_stream.flush();
            if (!footer_stream || footer_stream.tellp() !=
                                      static_cast<std::streamoff>(total_size)) {
                return false;
            }
            footer_stream.close();
            if (!footer_stream)
                return false;

            DiskArtifactMap output_index;
            output_index.reserve(entries.size());
            std::vector<const JitArtifactKey*> output_order;
            output_order.reserve(entries.size());
            for (std::size_t index = 0; index < entries.size(); ++index) {
                const auto [iterator, inserted] = output_index.emplace(
                    *entries[index].key, output_records[index]);
                if (!inserted || iterator->first != *entries[index].key)
                    return false;
                output_order.push_back(&iterator->first);
            }

            auto lock = try_lock_cancellable(mutex_, cancellable_check);
            if (!lock) {
                static_cast<void>(cancelled());
                return false;
            }
            if (cancelled())
                return false;
            if (disk_source_path_ != source_path ||
                disk_append_path_ != append_source_path) {
                std::error_code stale_error;
                std::filesystem::remove(temporary, stale_error);
                return false;
            }
            std::error_code error;
            const auto rename_started = std::chrono::steady_clock::now();
            std::filesystem::rename(hotset_temporary, hotset_path, error);
            if (error) {
                if (compaction_result != nullptr) {
                    compaction_result
                        ->rename_nanoseconds = static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - rename_started)
                            .count());
                }
                error.clear();
                return false;
            }
            hotset_cleanup.release();
            std::filesystem::rename(temporary, path, error);
            if (compaction_result != nullptr) {
                compaction_result->rename_nanoseconds =
                    static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(
                            std::chrono::steady_clock::now() - rename_started)
                            .count());
            }
            if (error) {
                error.clear();
                // The old snapshot remains authoritative if its publish fails.
                // Remove the newly published sidecar so a crash cannot pair it
                // with that old snapshot; a missing sidecar is a safe
                // zero-prefetch state.
                std::filesystem::remove(hotset_path, error);
                return false;
            }
            temporary_cleanup.release();
            std::uint64_t disk_boot_count = 0;
            for (auto& entry : output_index) {
                note_artifact_pc_locked(entry.first.guest_pc);
                const auto current_disk = disk_artifacts_.find(entry.first);
                const auto resident = artifacts_.find(entry.first);
                const auto pending = pending_writebacks_.find(entry.first);
                if (current_disk != disk_artifacts_.end()) {
                    entry.second.benefit_generation =
                        std::max(entry.second.benefit_generation,
                            current_disk->second.benefit_generation);
                    entry.second.benefit_hits =
                        std::max(entry.second.benefit_hits,
                            current_disk->second.benefit_hits);
                }
                if (resident != artifacts_.end()) {
                    entry.second.benefit_generation =
                        std::max(entry.second.benefit_generation,
                            resident->second.benefit_generation);
                    entry.second.benefit_hits =
                        std::max(entry.second.benefit_hits,
                            resident->second.benefit_hits);
                    entry.second.translation_nanoseconds =
                        std::max(entry.second.translation_nanoseconds,
                            resident->second.artifact->data
                                .translation_nanoseconds);
                }
                if (pending != pending_writebacks_.end()) {
                    entry.second.benefit_generation =
                        std::max(entry.second.benefit_generation,
                            pending->second.benefit_generation);
                    entry.second.benefit_hits =
                        std::max(entry.second.benefit_hits,
                            pending->second.benefit_hits);
                    entry.second.translation_nanoseconds = std::max(
                        entry.second.translation_nanoseconds,
                        pending->second.artifact->data.translation_nanoseconds);
                }
                entry.second.boot_working_set =
                    entry.second.boot_working_set ||
                    (current_disk != disk_artifacts_.end() &&
                        current_disk->second.boot_working_set) ||
                    (resident != artifacts_.end() &&
                        resident->second.boot_working_set) ||
                    (pending != pending_writebacks_.end() &&
                        pending->second.boot_working_set);
                disk_boot_count += entry.second.boot_working_set;
                if (!entry.second.boot_working_set && resident != artifacts_.end())
                    resident->second.set_retention_ready(false);
                entry.second.generation = next_disk_generation_locked();
            }
            // Publish the disk hint before retiring the last queued owner.
            // A boot probe must never see both catalogs empty mid-handoff.
            if (!output_index.empty())
                has_disk_records_.store(true, std::memory_order_release);
            // Disk-backed SaveEntry pointers still refer to the old index.
            // Retire pending owners before replacing that index, while every
            // key is valid.
            for (const auto& entry : entries) {
                retire_writeback_locked(*entry.key);
            }
            for (const auto& entry : quota_evicted_keys) {
                retire_writeback_locked(*entry.key);
            }
            disk_artifacts_ = std::move(output_index);
            stats_.boot_working_set_artifacts = disk_boot_count;
            refresh_resident_backing_locked();
            if (disk_artifacts_.empty())
                has_disk_records_.store(false, std::memory_order_release);
            else
                portable_artifacts_available_.store(true, std::memory_order_release);
            disk_order_ = std::move(output_order);
            disk_source_path_ = std::move(new_source_path);
            disk_append_path_ = append_path_for(path);
            disk_append_valid_bytes_ = 0;
            disk_append_indexed_ = true;
            disk_snapshot_id_ = index_checksum;
            stats_.disk_records_indexed = disk_artifacts_.size();
            stats_.index_bytes = index_size;
            // The snapshot and sidecar were written without holding the store
            // lock. Preserve a concurrent membership or confirmed-benefit
            // mutation so a subsequent save republishes ranking that was not in
            // this snapshot.
            hotset_dirty_ = hotset_mutation_generation_ !=
                                saved_hotset_mutation_generation ||
                            benefit_generation_ != saved_benefit_generation;
            stats_.quota_evictions += quota_evicted_keys.size();
            std::error_code sidecar_error;
            std::filesystem::remove(disk_append_path_, sidecar_error);
            return true;
        }
    } catch (...) {
        return false;
    }
}

ExecutionContext::ExecutionContext()
    : context_id_ { next_context_id.fetch_add(1, std::memory_order_relaxed) }
{
    if constexpr (JitBackendCapabilities::shared_native_cache)
        native_code_slab_ = std::make_shared<Dynarmic::A32::NativeCodeSlab>();
}

ExecutionContext::ExecutionContext(std::uint32_t process_id)
    : ExecutionContext { }
{
    bind_process_id(process_id);
}

ExecutionContext::~ExecutionContext() = default;

void ExecutionContext::bind_process_id(std::uint32_t process_id)
{
    const std::lock_guard lock { mutex_ };
    if (process_id_bound_) {
        if (process_id_.load(std::memory_order_relaxed) != process_id) {
            throw std::logic_error {
                "execution context cannot be rebound to another process"
            };
        }
        return;
    }
    process_id_.store(process_id, std::memory_order_release);
    process_id_bound_ = true;
}

std::size_t ExecutionContext::create_link_cell()
{
    const std::lock_guard lock { mutex_ };
    link_cells_.push_back(std::make_unique<LinkCell>());
    return link_cells_.size() - 1U;
}

void ExecutionContext::link(std::size_t cell, std::uint64_t target_token)
{
    const std::lock_guard lock { mutex_ };
    link_cells_.at(cell)->target_token.store(
        target_token, std::memory_order_release);
}

void ExecutionContext::unlink(std::size_t cell) { link(cell, 0); }

std::atomic<std::uint64_t>* ExecutionContext::link_cell_address(
    std::size_t cell) const
{
    const std::lock_guard lock { mutex_ };
    return &link_cells_.at(cell)->target_token;
}

Dynarmic::A32::NativeCodeSlab*
ExecutionContext::native_code_slab() const noexcept
{
    return native_code_slab_.get();
}

Dynarmic::A32::NativeCodeSlab* ExecutionContext::bind_native_code_slab()
{
    const std::lock_guard lock { invalidation_mutex_ };
    slab_ever_bound_ = true;
    return native_code_slab_.get();
}

std::shared_ptr<Dynarmic::A32::NativeCodeSlab>
ExecutionContext::replace_native_code_slab(
    std::shared_ptr<Dynarmic::A32::NativeCodeSlab> replacement)
{
    const std::lock_guard lock { invalidation_mutex_ };
    native_code_slab_.swap(replacement);
    slab_ever_bound_ = false;
    observed_slab_generation_.store(0U, std::memory_order_release);
    advance_cache_clear_epoch();
    return replacement;
}

std::uint64_t ExecutionContext::request_cache_clear()
{
    const std::lock_guard lock { invalidation_mutex_ };
    if constexpr (JitBackendCapabilities::shared_native_cache)
        native_code_slab_->request_cache_clear();
    return advance_cache_clear_epoch();
}

std::uint64_t ExecutionContext::advance_cache_clear_epoch() noexcept
{
    auto clear_epoch =
        cache_clear_epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    if (clear_epoch == 0U) {
        cache_clear_epoch_.store(1U, std::memory_order_release);
    }
    auto epoch =
        cache_invalidation_epoch_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
    if (epoch == 0U) {
        cache_invalidation_epoch_.store(1U, std::memory_order_release);
        epoch = 1U;
    }
    return epoch;
}

std::size_t ExecutionContext::request_cache_ranges(
    std::span<const Cpu::CacheInvalidationRange> ranges)
{
    if (ranges.empty())
        return 0;
    const std::lock_guard lock { invalidation_mutex_ };
    auto requests = ranges.size();
    if constexpr (JitBackendCapabilities::shared_native_cache) {
        // Only a never-bound slab excludes an in-flight compilation. Keep
        // publishing the epoch for executor-local probes even in that case.
        if (!slab_ever_bound_) {
            requests = 0;
        } else {
            for (const auto& range : ranges)
                native_code_slab_->request_cache_range(range.address, range.length);
        }
    }
    if (cache_invalidation_epoch_.fetch_add(1U, std::memory_order_acq_rel) == UINT64_MAX)
        cache_invalidation_epoch_.store(1U, std::memory_order_release);
    return requests;
}

bool ExecutionContext::observe_slab_generation(
    std::uint64_t generation) noexcept
{
    if (generation == 0U)
        return false;
    auto observed = observed_slab_generation_.load(std::memory_order_acquire);
    for (;;) {
        if (observed == generation)
            return false;
        if (observed == 0U) {
            if (observed_slab_generation_.compare_exchange_weak(observed,
                    generation, std::memory_order_acq_rel,
                    std::memory_order_acquire)) {
                return false;
            }
            continue;
        }
        if (observed_slab_generation_.compare_exchange_weak(observed,
                generation, std::memory_order_acq_rel,
                std::memory_order_acquire)) {
            return true;
        }
    }
}

} // namespace ilemu
