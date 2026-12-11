/* SPDX-License-Identifier: MPL-2.0 */
#include "foundation/jit_native_cache.hpp"
#include <utility>

#if defined(__ANDROID__) || defined(ILEMU_NATIVE_CACHE_TESTING)
#include "foundation/jit_artifact.hpp"
#include "dynarmic/interface/A32/native_code_template.h"

#include <algorithm>
#include <chrono>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <limits>
#include <list>
#include <lz4.h>
#include <mutex>
#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <string>
#include <stdexcept>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>

namespace ilemu {
namespace {
using Bytes = std::vector<std::byte>;
using Tag = std::array<std::byte, 32>;
using Authenticate = std::optional<Tag> (*)(std::span<const std::byte>);
constexpr std::size_t maximum_pack_bytes = 128U * 1024U * 1024U;
constexpr std::uint64_t maximum_directory_bytes = 384ULL * 1024ULL * 1024ULL;
constexpr std::size_t maximum_queue_bytes = 16U * 1024U * 1024U;
constexpr std::size_t maximum_record_bytes = 512U * 1024U;
constexpr std::size_t group_target_bytes = 128U * 1024U;
constexpr std::size_t maximum_group_bytes = maximum_record_bytes + 4U;
constexpr std::size_t maximum_logical_bytes = 512U * 1024U * 1024U;
constexpr std::size_t maximum_records = 524288U;
static_assert(maximum_record_bytes == JitNativeCache::minimum_quota_bytes);
static_assert(8U + 8U + 32U + 32U == JitNativeCache::commit_metadata_bytes);
static_assert(maximum_records < std::numeric_limits<std::uint32_t>::max() &&
    maximum_group_bytes <= std::numeric_limits<std::uint32_t>::max());
constexpr std::size_t commit_interval_bytes = 8U * 1024U * 1024U;
constexpr auto commit_interval = std::chrono::seconds{5};
constexpr std::string_view pack_magic = "ILNATIVEPACK0002";
constexpr std::string_view commit_magic = "ILNCM001";
constexpr std::string_view authentication_domain = "iLEmu/native-jit-cache/commit/v1";
struct Platform {
    std::mutex mutex;
    std::filesystem::path directory;
    Authenticate authenticate{};
    std::unordered_map<std::string, std::weak_ptr<JitNativeCache>> owners;
};
Platform& platform() { static Platform instance; return instance; }
struct Fd {
    int value{-1};
    Fd() = default;
    explicit Fd(int descriptor) : value{descriptor} {}
    ~Fd() { if (value >= 0) ::close(value); }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
};
void append(Bytes& bytes, std::span<const std::byte> data) {
    bytes.insert(bytes.end(), data.begin(), data.end());
}
void append(Bytes& bytes, std::string_view data) {
    append(bytes, std::as_bytes(std::span{data.data(), data.size()}));
}
template<class T> void append_object(Bytes& bytes, const T& object) {
    static_assert(std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>);
    append(bytes, std::as_bytes(std::span{&object, 1}));
}
void append_u64(Bytes& bytes, std::uint64_t value, unsigned count = 8) {
    for (unsigned i = 0; i < count; ++i) bytes.push_back(static_cast<std::byte>(value >> (8U * i)));
}
struct Reader {
    std::span<const std::byte> bytes;
    bool take(std::span<std::byte> destination) {
        if (destination.size() > bytes.size()) return false;
        std::memcpy(destination.data(), bytes.data(), destination.size());
        bytes = bytes.subspan(destination.size());
        return true;
    }
    template<class T> bool object(T& value) { return take(std::as_writable_bytes(std::span{&value, 1})); }
    bool integer(std::uint64_t& value, unsigned count = 8) {
        if (bytes.size() < count) return false;
        value = 0;
        for (unsigned i = 0; i < count; ++i) value |= std::uint64_t{std::to_integer<unsigned>(bytes[i])} << (8U * i);
        bytes = bytes.subspan(count);
        return true;
    }
};
bool private_file(int fd) {
    struct stat status{};
    return fd >= 0 && ::fstat(fd, &status) == 0 && S_ISREG(status.st_mode) &&
        status.st_uid == ::geteuid() && status.st_nlink == 1 && (status.st_mode & 077U) == 0;
}
bool remove_private_file(int directory, const std::string& name) {
    Fd file{::openat(directory, name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
    if (file.value < 0) return errno == ENOENT;
    return private_file(file.value) && ::flock(file.value, LOCK_EX | LOCK_NB) == 0 &&
        (::unlinkat(directory, name.c_str(), 0) == 0 || errno == ENOENT);
}
bool read_at(int fd, std::span<std::byte> bytes, std::size_t offset = 0) {
    while (!bytes.empty()) {
        const auto count = ::pread(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<std::size_t>(count);
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
    return true;
}
bool write_at(int fd, std::span<const std::byte> bytes, std::size_t offset = 0) {
    while (!bytes.empty()) {
        const auto count = ::pwrite(fd, bytes.data(), bytes.size(), static_cast<off_t>(offset));
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        offset += static_cast<std::size_t>(count);
        bytes = bytes.subspan(static_cast<std::size_t>(count));
    }
    return true;
}
bool finish_digest(EVP_MD_CTX* source, Tag& hash) {
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> copy{EVP_MD_CTX_new(), &EVP_MD_CTX_free};
    unsigned bytes{};
    return copy && EVP_MD_CTX_copy_ex(copy.get(), source) == 1 &&
        EVP_DigestFinal_ex(copy.get(), reinterpret_cast<unsigned char*>(hash.data()), &bytes) == 1 && bytes == hash.size();
}
const Bytes& header() {
    static const Bytes bytes = [] {
        const auto environment = Dynarmic::A32::NativeCodeTemplateCacheIdentity();
        if (environment.empty() || environment.size() > 256U) return Bytes{};
        Bytes result;
        append(result, pack_magic);
        append_u64(result, ILEMU_DYNARMIC_BUILD_FINGERPRINT);
        append_u64(result, sizeof(JitArtifactKey), 4);
        append_u64(result, sizeof(JitCodeDependency), 4);
        append_u64(result, sizeof(JitConstantDependency), 4);
        append_u64(result, std::endian::native == std::endian::little ? 1U : 2U, 4);
        append_u64(result, environment.size(), 4);
        append(result, std::as_bytes(std::span{environment}));
        return result;
    }();
    return bytes;
}
bool valid_key(const JitArtifactKey& key) {
    return !key.content_identity.empty() && !key.layout_identity.empty() &&
        key.guest_pc == static_cast<std::uint32_t>(key.location_descriptor) &&
        key.thumb == (((key.location_descriptor >> 32U) & 1U) != 0) &&
        key.architecture <= ArmArchitectureVersion::Armv7 &&
        key.cpu_model <= ArmCpuModelKind::AppleSwift && key.host_isa != JitHostIsa::Unknown;
}
struct Decoded {
    JitArtifactKey key;
    JitArtifactData data;
    std::span<const std::uint8_t> native;
};
std::optional<Decoded> decode_record(std::span<const std::byte> bytes, bool dependencies) {
    if (bytes.size() < sizeof(JitArtifactKey) ||
        std::to_integer<unsigned>(bytes[offsetof(JitArtifactKey, thumb)]) > 1U) return {};
    Reader reader{bytes};
    Decoded result;
    std::uint64_t flags{}, code_count{}, constant_count{}, native_bytes{};
    if (!reader.object(result.key) || !valid_key(result.key) ||
        !reader.integer(flags, 4) || flags > 1 ||
        !reader.integer(result.data.translation_nanoseconds) ||
        !reader.integer(code_count, 4) || code_count > 64 ||
        !reader.integer(constant_count, 4) || constant_count > 1024 ||
        !reader.integer(native_bytes, 4) || native_bytes == 0 || native_bytes > maximum_record_bytes)
        return {};
    const auto dependency_bytes = code_count * sizeof(JitCodeDependency) + constant_count * sizeof(JitConstantDependency);
    if (dependency_bytes > reader.bytes.size() || native_bytes != reader.bytes.size() - dependency_bytes ||
        (flags == 0 && code_count == 0) || (flags != 0 && code_count != 0)) return {};
    result.data.implicit_native_page_dependency = flags != 0;
    if (dependencies) {
        result.data.code_dependencies.resize(static_cast<std::size_t>(code_count));
        result.data.constant_dependencies.resize(static_cast<std::size_t>(constant_count));
        if (!reader.take(std::as_writable_bytes(std::span{result.data.code_dependencies})) ||
            !reader.take(std::as_writable_bytes(std::span{result.data.constant_dependencies}))) return {};
    } else {
        reader.bytes = reader.bytes.subspan(static_cast<std::size_t>(dependency_bytes));
    }
    result.native = {reinterpret_cast<const std::uint8_t*>(reader.bytes.data()), reader.bytes.size()};
    return result;
}
Bytes encode_record(const BlockArtifact& artifact) {
    if (!artifact.data.native_only() || !valid_key(artifact.key) ||
        artifact.data.code_dependencies.size() > 64 || artifact.data.constant_dependencies.size() > 1024 ||
        artifact.data.code_dependency_count() == 0 ||
        artifact.data.native_template->LocationDescriptor() != artifact.key.location_descriptor) return {};
    const auto native = Dynarmic::A32::SerializeNativeCodeTemplate(*artifact.data.native_template);
    if (native.empty() || native.size() > maximum_record_bytes) return {};
    Bytes bytes;
    append_object(bytes, artifact.key);
    append_u64(bytes, artifact.data.implicit_native_page_dependency ? 1U : 0U, 4);
    append_u64(bytes, artifact.data.translation_nanoseconds);
    append_u64(bytes, artifact.data.code_dependencies.size(), 4);
    append_u64(bytes, artifact.data.constant_dependencies.size(), 4);
    append_u64(bytes, native.size(), 4);
    for (const auto& dependency : artifact.data.code_dependencies) append_object(bytes, dependency);
    for (const auto& dependency : artifact.data.constant_dependencies) append_object(bytes, dependency);
    append(bytes, std::as_bytes(std::span{native}));
    return bytes.size() <= maximum_record_bytes ? bytes : Bytes{};
}
} // namespace

struct JitNativeCache::Impl {
    struct Record {
        std::uint32_t group{}, offset{}, bytes{};
        bool rejected{};
    };
    struct IndexedRecord { std::size_t hash; Record record; };
    struct Group { std::size_t offset, bytes, expanded; };
    struct CachedGroup { std::shared_ptr<const Bytes> bytes; std::list<std::size_t>::iterator position; };
    struct Pending { std::shared_ptr<const BlockArtifact> artifact; std::size_t charge; };
    Fd directory, ownership, reservation, pack;
    std::string pack_name, commit_name;
    ContentIdentity namespace_id;
    Authenticate authenticate;
    std::size_t quota, group_budget, logical_limit, written{}, committed{}, record_count{}, queue_bytes{}, logical_bytes{};
    Bytes authenticated_bytes;
    std::vector<Group> groups;
    std::unordered_map<std::size_t, CachedGroup> expanded_groups;
    std::list<std::size_t> group_lru;
    std::size_t group_bytes{}, group_peak_bytes{};
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest{EVP_MD_CTX_new(), &EVP_MD_CTX_free};
    std::mutex mutex;
    std::mutex retirement_mutex;
    std::condition_variable condition;
    // Loaded metadata never moves after initialization. Hash collisions are
    // resolved against the full key in the authenticated, expanded record.
    std::vector<IndexedRecord> records;
    static constexpr unsigned bucket_bits = 14;
    static constexpr std::size_t bucket_count = 1U << bucket_bits;
    std::array<std::uint32_t, bucket_count + 1> bucket_offsets{};
    static std::size_t hash_bucket(std::size_t hash) {
        return hash >> (std::numeric_limits<std::size_t>::digits - bucket_bits);
    }
    std::unordered_set<JitArtifactKey, JitArtifactKeyHash> produced_keys;
    std::unordered_set<JitArtifactKey, JitArtifactKeyHash> pending_keys;
    std::unordered_set<JitArtifactKey, JitArtifactKeyHash> unsupported_keys;
    std::deque<Pending> queue;
    bool stopping{}, writable{true};
    bool persistence_discarded{};
    std::thread worker;
    std::uint64_t hits{}, decodes{}, decode_failures{}, saved{}, skipped{}, authentication_failures{}, incompatible_packs{}, commits{}, bytes_written{}, group_inflations{};
    std::atomic<std::uint64_t> dropped{};
    std::chrono::steady_clock::time_point last_commit{std::chrono::steady_clock::now()};

    Impl(const std::filesystem::path& path, Authenticate service,
        const std::filesystem::path& hint, std::size_t limit, std::size_t resident_budget)
        : authenticate{service}, quota{std::min(limit ? limit : maximum_pack_bytes, maximum_pack_bytes)},
          group_budget{resident_budget ? std::clamp(resident_budget / 8U, std::size_t{1024U * 1024U}, std::size_t{16U * 1024U * 1024U}) : 16U * 1024U * 1024U},
          logical_limit{} {
        if (resident_budget && resident_budget < maximum_pack_bytes / 2U)
            quota = std::min(quota, std::max(std::size_t{16U * 1024U * 1024U}, resident_budget * 2U));
        logical_limit = std::min(maximum_logical_bytes, quota * 4U);
        if (!digest || quota < maximum_record_bytes || header().empty()) throw std::runtime_error{"native cache quota or backend"};
        // The platform supplies an existing private parent. Android's cache
        // parent can carry setgid/group permissions; do not inherit them into
        // this fixed leaf through the process umask.
        if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
            throw std::runtime_error{"native cache directory create"};
        directory.value = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        struct stat status{};
        if (directory.value < 0 || ::fstat(directory.value, &status) != 0 ||
            status.st_uid != ::geteuid()) throw std::runtime_error{"native cache directory"};
        if ((status.st_mode & 077U) != 0 && ::fchmod(directory.value, 0700) != 0)
            throw std::runtime_error{"native cache directory permissions"};
        if (::fstat(directory.value, &status) != 0 || (status.st_mode & 077U) != 0)
            throw std::runtime_error{"native cache directory permissions"};
        const auto namespace_text = hint.lexically_normal().string();
        namespace_id = sha256(std::as_bytes(std::span{namespace_text.data(), namespace_text.size()}));
        pack_name = "native-" + namespace_id.hex() + ".pack";
        commit_name = "native-" + namespace_id.hex() + ".commit";
        const auto ownership_name = "native-" + namespace_id.hex() + ".lock";
        ownership.value = ::openat(directory.value, ownership_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (!private_file(ownership.value) || ::flock(ownership.value, LOCK_EX | LOCK_NB) != 0)
            throw std::runtime_error{"native cache namespace owner"};
        reservation.value = ::openat(directory.value, ".native-cache.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (!private_file(reservation.value) || ::flock(reservation.value, LOCK_EX | LOCK_NB) != 0)
            throw std::runtime_error{"native cache owner"};
        pack.value = ::openat(directory.value, pack_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (!private_file(pack.value) || ::flock(pack.value, LOCK_EX | LOCK_NB) != 0) throw std::runtime_error{"native cache file"};
        reserve_directory_quota();
        if (!load()) {
            authenticated_bytes = header();
            records.clear(); groups.clear(); record_count = 0; logical_bytes = 0;
            if (::ftruncate(pack.value, 0) != 0 || !write_at(pack.value, authenticated_bytes)) throw std::runtime_error{"native cache initialize"};
            ::unlinkat(directory.value, commit_name.c_str(), 0);
            if (EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1 ||
                EVP_DigestUpdate(digest.get(), authenticated_bytes.data(), authenticated_bytes.size()) != 1)
                throw std::runtime_error{"native cache digest"};
        }
        written = committed = authenticated_bytes.size();
        if (written + sizeof(JitArtifactKey) + 32U >= quota || record_count >= maximum_records || logical_bytes >= logical_limit)
            writable = false;
        // Successful load retains the digest of the exact authenticated memory
        // bytes. Reset seeds only our new header; no path rehashes mutable I/O.
        if (::ftruncate(pack.value, static_cast<off_t>(written)) != 0)
            throw std::runtime_error{"native cache truncate"};
        struct statvfs space{};
        if (::fstatvfs(pack.value, &space) != 0 ||
            static_cast<std::uint64_t>(space.f_bavail) * space.f_frsize < 128ULL * 1024ULL * 1024ULL)
            writable = false;
        std::fprintf(stderr, "[jit-native-cache] loaded=%zu authenticated-bytes=%zu logical-bytes=%zu quota-bytes=%zu group-budget=%zu auth-rejected=%llu incompatible=%llu index-bytes=%zu write=%u\n",
            records.size(), authenticated_bytes.size(), logical_bytes, quota, group_budget,
            static_cast<unsigned long long>(authentication_failures), static_cast<unsigned long long>(incompatible_packs),
            records.capacity() * sizeof(IndexedRecord) + sizeof(bucket_offsets), writable ? 1U : 0U);
        worker = std::thread{[this] { run(); }};
    }
    ~Impl() {
        { const std::lock_guard lock{mutex}; stopping = true; }
        condition.notify_one();
        if (worker.joinable()) worker.join();
        std::fprintf(stderr, "[jit-native-cache] hits=%llu decoded=%llu saved=%llu codec-skipped=%llu decode-failed=%llu dropped=%llu commits=%llu written-bytes=%llu committed-bytes=%zu logical-bytes=%zu group-inflations=%llu group-peak-bytes=%zu queue-bytes=%zu\n",
            static_cast<unsigned long long>(hits), static_cast<unsigned long long>(decodes), static_cast<unsigned long long>(saved),
            static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(decode_failures),
            static_cast<unsigned long long>(dropped.load()), static_cast<unsigned long long>(commits),
            static_cast<unsigned long long>(bytes_written), committed, logical_bytes, static_cast<unsigned long long>(group_inflations), group_peak_bytes, queue_bytes);
    }
    Bytes message(std::size_t length, const Tag& hash) const {
        Bytes result;
        append(result, authentication_domain);
        append(result, namespace_id.digest);
        append_u64(result, length);
        append(result, hash);
        return result;
    }
    void reserve_directory_quota() {
        const auto other_limit = maximum_directory_bytes - quota - 80U;
        struct Candidate { std::string name; std::uint64_t bytes; std::int64_t modified; };
        std::vector<Candidate> candidates;
        std::uint64_t other_bytes{};
        std::unique_ptr<DIR, decltype(&::closedir)> entries{::fdopendir(::dup(directory.value)), &::closedir};
        if (!entries) throw std::runtime_error{"native cache directory scan"};
        while (const auto* entry = ::readdir(entries.get())) {
            const std::string name{entry->d_name};
            if (name == pack_name || name.size() != 76U || !name.starts_with("native-") || !name.ends_with(".pack") ||
                !std::all_of(name.begin() + 7, name.begin() + 71, [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                })) continue;
            Fd file{::openat(directory.value, name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
            struct stat status{};
            if (!private_file(file.value) || ::fstat(file.value, &status) != 0 || status.st_size < 0) continue;
            const auto bytes = static_cast<std::uint64_t>(status.st_size) + 80U;
            if (bytes > std::numeric_limits<std::uint64_t>::max() - other_bytes)
                throw std::runtime_error{"native cache directory quota"};
            other_bytes += bytes;
            candidates.push_back({name, bytes, static_cast<std::int64_t>(status.st_mtime)});
        }
        std::sort(candidates.begin(), candidates.end(), [](const auto& left, const auto& right) {
            return left.modified < right.modified;
        });
        for (const auto& candidate : candidates) {
            if (other_bytes <= other_limit) break;
            Fd file{::openat(directory.value, candidate.name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
            if (!private_file(file.value) || ::flock(file.value, LOCK_EX | LOCK_NB) != 0) continue;
            if (::unlinkat(directory.value, candidate.name.c_str(), 0) != 0) continue;
            const auto manifest = candidate.name.substr(0, candidate.name.size() - 5U) + ".commit";
            static_cast<void>(::unlinkat(directory.value, manifest.c_str(), 0));
            other_bytes -= candidate.bytes;
        }
        if (other_bytes > other_limit)
            throw std::runtime_error{"native cache directory full"};
    }
    bool load() {
        Fd manifest{::openat(directory.value, commit_name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
        if (manifest.value < 0) return false;
        const auto reject = [this] { ++authentication_failures; return false; };
        struct stat status{};
        constexpr std::size_t manifest_bytes = 8U + 8U + 32U + 32U;
        std::array<std::byte, manifest_bytes> bytes{};
        if (!private_file(manifest.value) || ::fstat(manifest.value, &status) != 0 ||
            status.st_size != static_cast<off_t>(bytes.size()) || !read_at(manifest.value, bytes) ||
            std::memcmp(bytes.data(), commit_magic.data(), commit_magic.size()) != 0) return reject();
        Reader reader{std::span{bytes}.subspan(8)};
        std::uint64_t length{};
        Tag expected_hash{}, expected_tag{};
        if (!reader.integer(length) || length > quota || length < header().size() ||
            !reader.object(expected_hash) || !reader.object(expected_tag)) return reject();
        Bytes exact(static_cast<std::size_t>(length));
        if (!read_at(pack.value, exact)) return reject();
        Tag hash{};
        if (EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1 ||
            EVP_DigestUpdate(digest.get(), exact.data(), exact.size()) != 1 || !finish_digest(digest.get(), hash))
            return reject();
        if (CRYPTO_memcmp(hash.data(), expected_hash.data(), hash.size()) != 0) return reject();
        const auto tag = authenticate(message(exact.size(), hash));
        if (!tag) throw std::runtime_error{"native cache authentication temporarily unavailable"};
        if (CRYPTO_memcmp(tag->data(), expected_tag.data(), expected_tag.size()) != 0) return reject();
        const auto expected_header = header();
        if (std::memcmp(exact.data(), expected_header.data(), expected_header.size()) != 0) {
            ++incompatible_packs;
            return false;
        }
        std::size_t offset = expected_header.size();
        Bytes expanded;
        while (offset < exact.size()) {
            Reader chunk{std::span{exact}.subspan(offset)};
            std::uint64_t raw_bytes{}, stored_bytes{};
            if (!chunk.integer(raw_bytes, 4) || !chunk.integer(stored_bytes, 4) || raw_bytes == 0 ||
                raw_bytes > maximum_group_bytes || stored_bytes == 0 || stored_bytes > chunk.bytes.size() ||
                stored_bytes > static_cast<unsigned>(LZ4_compressBound(static_cast<int>(maximum_group_bytes))) ||
                raw_bytes > logical_limit - logical_bytes) return reject();
            expanded.resize(static_cast<std::size_t>(raw_bytes));
            if (LZ4_decompress_safe(reinterpret_cast<const char*>(chunk.bytes.data()),
                    reinterpret_cast<char*>(expanded.data()), static_cast<int>(stored_bytes), static_cast<int>(raw_bytes)) !=
                static_cast<int>(raw_bytes)) return reject();
            const auto group = groups.size();
            groups.push_back({offset + 8U, static_cast<std::size_t>(stored_bytes), expanded.size()});
            std::size_t item{};
            while (item < expanded.size()) {
                Reader prefix{std::span{expanded}.subspan(item)};
                std::uint64_t count{};
                if (++record_count > maximum_records || !prefix.integer(count, 4) ||
                    count > maximum_record_bytes || count > prefix.bytes.size()) return reject();
                const auto record = decode_record(prefix.bytes.first(static_cast<std::size_t>(count)), false);
                if (!record) return reject();
                records.push_back({JitArtifactKeyHash{}(record->key), Record{static_cast<std::uint32_t>(group),
                    static_cast<std::uint32_t>(item + 4U), static_cast<std::uint32_t>(count), false}});
                item += 4U + static_cast<std::size_t>(count);
            }
            logical_bytes += expanded.size();
            offset += 8U + static_cast<std::size_t>(stored_bytes);
        }
        std::sort(records.begin(), records.end(), [](const IndexedRecord& left, const IndexedRecord& right) {
            if (left.hash != right.hash) return left.hash < right.hash;
            // A later compiler record supersedes an earlier copy of its key.
            if (left.record.group != right.record.group) return left.record.group > right.record.group;
            return left.record.offset > right.record.offset;
        });
        records.shrink_to_fit();
        // The hash prefix bounds the search without changing collision order.
        std::size_t record = 0;
        for (std::size_t bucket = 0; bucket < bucket_count; ++bucket) {
            bucket_offsets[bucket] = static_cast<std::uint32_t>(record);
            while (record < records.size() && hash_bucket(records[record].hash) == bucket)
                ++record;
        }
        bucket_offsets.back() = static_cast<std::uint32_t>(record);
        authenticated_bytes = std::move(exact);
        return true;
    }
    std::shared_ptr<const Bytes> expanded_group(std::size_t group) {
        Group source{};
        {
            const std::lock_guard lock{mutex};
            if (const auto found = expanded_groups.find(group); found != expanded_groups.end()) {
                group_lru.splice(group_lru.end(), group_lru, found->second.position);
                return found->second.bytes;
            }
            if (group >= groups.size()) return {};
            source = groups[group];
        }
        auto bytes = std::make_shared<Bytes>(source.expanded);
        if (LZ4_decompress_safe(reinterpret_cast<const char*>(authenticated_bytes.data() + source.offset),
                reinterpret_cast<char*>(bytes->data()), static_cast<int>(source.bytes), static_cast<int>(source.expanded)) !=
            static_cast<int>(source.expanded)) return {};
        const std::lock_guard lock{mutex};
        ++group_inflations;
        if (const auto found = expanded_groups.find(group); found != expanded_groups.end()) {
            group_lru.splice(group_lru.end(), group_lru, found->second.position);
            return found->second.bytes;
        }
        while (group_bytes > group_budget - bytes->size() && !group_lru.empty()) {
            const auto oldest = expanded_groups.find(group_lru.front());
            group_bytes -= oldest->second.bytes->size();
            expanded_groups.erase(oldest); group_lru.pop_front();
        }
        group_lru.push_back(group);
        try { expanded_groups.emplace(group, CachedGroup{bytes, std::prev(group_lru.end())}); }
        catch (...) { group_lru.pop_back(); throw; }
        group_bytes += bytes->size(); group_peak_bytes = std::max(group_peak_bytes, group_bytes);
        return bytes;
    }
    bool commit() {
        if (written == committed) return true;
        Tag hash{};
        if (!finish_digest(digest.get(), hash)) return false;
        const auto tag = authenticate(message(written, hash));
        if (!tag || ::fdatasync(pack.value) != 0) return false;
        Bytes manifest;
        append(manifest, commit_magic); append_u64(manifest, written); append(manifest, hash); append(manifest, *tag);
        std::string temporary;
        Fd file;
        for (unsigned attempt = 0; attempt < 4 && file.value < 0; ++attempt) {
            std::array<unsigned char, 8> nonce{};
            if (RAND_bytes(nonce.data(), static_cast<int>(nonce.size())) != 1) return false;
            temporary = commit_name + ".tmp-";
            constexpr char digits[] = "0123456789abcdef";
            for (auto byte : nonce) { temporary += digits[byte >> 4U]; temporary += digits[byte & 15U]; }
            file.value = ::openat(directory.value, temporary.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (file.value < 0 && errno != EEXIST) return false;
        }
        if (!private_file(file.value)) return false;
        const bool saved_manifest = write_at(file.value, manifest) && ::fsync(file.value) == 0 &&
            ::renameat(directory.value, temporary.c_str(), directory.value, commit_name.c_str()) == 0;
        if (!saved_manifest) { ::unlinkat(directory.value, temporary.c_str(), 0); return false; }
        static_cast<void>(::fsync(directory.value));
        committed = written; ++commits; last_commit = std::chrono::steady_clock::now();
        return true;
    }
    void run() noexcept {
#if defined(__linux__)
        static_cast<void>(::setpriority(PRIO_PROCESS, 0, 10));
#endif
        try {
            for (;;) {
                std::vector<Pending> batch;
                {
                    std::unique_lock lock{mutex};
                    condition.wait_until(lock, last_commit + commit_interval, [this] { return stopping || !queue.empty(); });
                    if (!stopping && !queue.empty() && queue.size() < 64U && queue_bytes < 256U * 1024U) {
                        condition.wait_for(lock, std::chrono::milliseconds{2}, [this] {
                            return stopping || queue.size() >= 64U || queue_bytes >= 256U * 1024U;
                        });
                    }
                    std::size_t batch_charge{};
                    while (!queue.empty() && batch.size() < 256U && batch_charge < 2U * 1024U * 1024U) {
                        batch_charge += queue.front().charge;
                        queue_bytes -= queue.front().charge;
                        batch.push_back(std::move(queue.front())); queue.pop_front();
                    }
                    if (batch.empty() && stopping) break;
                }
                struct Encoded { std::size_t item, offset, bytes; };
                std::vector<Encoded> encoded;
                std::vector<std::size_t> unsupported;
                Bytes bytes;
                bool full = false;
                for (std::size_t item = 0; item < batch.size(); ++item) {
                    const auto record = encode_record(*batch[item].artifact);
                    if (record.empty()) { ++skipped; unsupported.push_back(item); continue; }
                    if (record_count + encoded.size() >= maximum_records || record.size() + 4U > logical_limit - logical_bytes - bytes.size()) {
                        full = true; break;
                    }
                    const auto offset = bytes.size() + 4U;
                    append_u64(bytes, record.size(), 4); append(bytes, record);
                    encoded.push_back({item, offset, record.size()});
                }
                if (!bytes.empty()) {
                    Bytes compressed;
                    for (std::size_t first = 0; first < encoded.size();) {
                        const auto begin = encoded[first].offset - 4U;
                        auto last = first + 1U;
                        auto end = encoded[first].offset + encoded[first].bytes;
                        while (last < encoded.size() && encoded[last].offset + encoded[last].bytes - begin <= group_target_bytes) {
                            end = encoded[last].offset + encoded[last].bytes; ++last;
                        }
                        const auto count = end - begin;
                        if (count > maximum_group_bytes) throw std::runtime_error{"native cache group bound"};
                        Bytes output(static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(count))));
                        const auto size = LZ4_compress_default(reinterpret_cast<const char*>(bytes.data() + begin),
                            reinterpret_cast<char*>(output.data()), static_cast<int>(count), static_cast<int>(output.size()));
                        if (size <= 0) throw std::runtime_error{"native cache compression"};
                        append_u64(compressed, count, 4); append_u64(compressed, static_cast<unsigned>(size), 4);
                        append(compressed, std::span{output}.first(static_cast<std::size_t>(size)));
                        first = last;
                    }
                    if (compressed.size() > quota - written) {
                        full = true; encoded.clear();
                    } else {
                        if (!write_at(pack.value, compressed, written) ||
                            EVP_DigestUpdate(digest.get(), compressed.data(), compressed.size()) != 1)
                            throw std::runtime_error{"native cache append"};
                        written += compressed.size(); bytes_written += compressed.size(); logical_bytes += bytes.size();
                        record_count += encoded.size(); saved += encoded.size();
                    }
                }
                if (!batch.empty()) {
                    const std::lock_guard lock{mutex};
                    for (const auto& pending : batch) pending_keys.erase(pending.artifact->key);
                    for (const auto& record : encoded) produced_keys.insert(batch[record.item].artifact->key);
                    for (const auto item : unsupported) {
                        if (unsupported_keys.size() < 16384U) unsupported_keys.insert(batch[item].artifact->key);
                    }
                    if (full) {
                        writable = false; queue.clear(); pending_keys.clear(); queue_bytes = 0;
                    }
                }
                if (written != committed && (written - committed >= commit_interval_bytes ||
                        std::chrono::steady_clock::now() - last_commit >= commit_interval)) {
                    if (!commit()) throw std::runtime_error{"native cache commit"};
                } else if (written == committed) {
                    last_commit = std::chrono::steady_clock::now();
                }
            }
            static_cast<void>(commit());
        } catch (...) {
            const std::lock_guard lock{mutex}; writable = false; queue.clear(); pending_keys.clear(); queue_bytes = 0;
        }
    }
};

void configure_jit_native_cache(std::filesystem::path directory, Authenticate authenticate) {
    auto& config = platform();
    const std::lock_guard lock{config.mutex};
    if (config.directory != directory || config.authenticate != authenticate) config.owners.clear();
    config.directory = std::move(directory); config.authenticate = authenticate;
}
std::shared_ptr<JitNativeCache> JitNativeCache::open(const std::filesystem::path& hint, std::size_t quota,
    std::size_t resident_budget) {
    try {
        auto& config = platform();
        std::unique_lock lock{config.mutex};
        const auto path = config.directory; const auto authenticate = config.authenticate;
        if (path.empty() || !authenticate || hint.empty()) return {};
        const auto name = hint.lexically_normal().string();
        if (const auto found = config.owners.find(name); found != config.owners.end()) {
            if (auto owner = found->second.lock()) {
                const auto requested = std::min(quota ? quota : maximum_pack_bytes, maximum_pack_bytes);
                lock.unlock();
                if (owner->impl_->quota > requested && !owner->discard_persistence()) return {};
                return owner;
            }
        }
        auto implementation = std::make_unique<Impl>(path, authenticate, hint, quota, resident_budget);
        auto result = std::shared_ptr<JitNativeCache>{new JitNativeCache{std::move(implementation)}};
        config.owners.insert_or_assign(name, result);
        return result;
    } catch (...) {
        std::fprintf(stderr, "[jit-native-cache] disabled=private-storage-or-auth-unavailable\n");
        return {};
    }
}
JitNativeCache::JitNativeCache(std::unique_ptr<Impl> impl) : impl_{std::move(impl)} {}
JitNativeCache::~JitNativeCache() = default;
std::shared_ptr<const BlockArtifact> JitNativeCache::lookup(const JitArtifactKey& key) noexcept {
    try {
        const auto hash = JitArtifactKeyHash{}(key);
        const auto bucket = Impl::hash_bucket(hash);
        const auto begin = impl_->records.begin() + impl_->bucket_offsets[bucket];
        const auto end = impl_->records.begin() + impl_->bucket_offsets[bucket + 1];
        auto candidate = std::lower_bound(begin, end, hash,
            [](const Impl::IndexedRecord& record, std::size_t value) { return record.hash < value; });
        for (; candidate != end && candidate->hash == hash; ++candidate) {
            Impl::Record source;
            {
                const std::lock_guard lock{impl_->mutex};
                source = candidate->record;
            }
            if (source.rejected) continue;
            const auto expanded = impl_->expanded_group(source.group);
            if (!expanded || source.offset > expanded->size() || source.bytes > expanded->size() - source.offset)
                continue;
            const auto bytes = std::span{*expanded}.subspan(source.offset, source.bytes);
            if (bytes.size() < sizeof(JitArtifactKey)) continue;
            JitArtifactKey exact_key;
            std::memcpy(&exact_key, bytes.data(), sizeof(exact_key));
            if (exact_key != key) continue;
            auto decoded = decode_record(bytes, true);
            if (decoded) decoded->data.native_template = Dynarmic::A32::DeserializeNativeCodeTemplate(decoded->native);
            std::shared_ptr<const BlockArtifact> artifact;
            if (decoded && decoded->key == key && decoded->data.native_template &&
                decoded->data.native_template->LocationDescriptor() == key.location_descriptor)
                artifact = std::make_shared<const BlockArtifact>(BlockArtifact{key, std::move(decoded->data)});
            const std::lock_guard lock{impl_->mutex};
            if (artifact) { ++impl_->hits; ++impl_->decodes; }
            else { candidate->record.rejected = true; ++impl_->decode_failures; }
            return artifact;
        }
        return {};
    } catch (...) { return {}; }
}
void JitNativeCache::offer(std::shared_ptr<const BlockArtifact> artifact) noexcept {
    if (!artifact || !artifact->data.native_only()) return;
    try {
        const auto native_bytes = artifact->data.native_template->MemoryFootprint();
        if (native_bytes > maximum_queue_bytes || artifact->data.code_dependencies.size() > 64 ||
            artifact->data.constant_dependencies.size() > 1024) { ++impl_->dropped; return; }
        const auto charge = native_bytes + sizeof(BlockArtifact) +
            artifact->data.code_dependencies.size() * sizeof(JitCodeDependency) +
            artifact->data.constant_dependencies.size() * sizeof(JitConstantDependency);
        std::unique_lock lock{impl_->mutex, std::try_to_lock};
        if (!lock.owns_lock()) { ++impl_->dropped; return; }
        if (!impl_->writable || impl_->stopping || impl_->pending_keys.contains(artifact->key) ||
            impl_->unsupported_keys.contains(artifact->key)) return;
        if (impl_->produced_keys.contains(artifact->key)) return;
        if (charge > maximum_queue_bytes || impl_->queue_bytes > maximum_queue_bytes - charge) { ++impl_->dropped; return; }
        impl_->pending_keys.insert(artifact->key);
        try { impl_->queue.push_back({artifact, charge}); }
        catch (...) { impl_->pending_keys.erase(artifact->key); throw; }
        impl_->queue_bytes += charge;
        lock.unlock(); impl_->condition.notify_one();
    } catch (...) { ++impl_->dropped; }
}
void JitNativeCache::cancel_writeback() noexcept {
    const std::lock_guard lock{impl_->mutex};
    impl_->writable = false; impl_->queue.clear(); impl_->pending_keys.clear(); impl_->queue_bytes = 0;
}
bool JitNativeCache::discard_persistence() noexcept {
    try {
        const std::lock_guard retirement{impl_->retirement_mutex};
        if (impl_->persistence_discarded) return true;
        {
            const std::lock_guard lock{impl_->mutex};
            impl_->writable = false; impl_->stopping = true;
            impl_->queue.clear(); impl_->pending_keys.clear(); impl_->queue_bytes = 0;
        }
        impl_->condition.notify_one();
        if (impl_->worker.joinable()) impl_->worker.join();
        if (impl_->pack.value >= 0) ::close(std::exchange(impl_->pack.value, -1));
        const bool removed_pack = remove_private_file(impl_->directory.value, impl_->pack_name);
        if (!removed_pack) return false;
        const bool removed_commit = remove_private_file(impl_->directory.value, impl_->commit_name);
        if (!removed_commit || ::flock(impl_->ownership.value, LOCK_SH | LOCK_NB) != 0) return false;
        if (impl_->reservation.value >= 0) ::close(std::exchange(impl_->reservation.value, -1));
        impl_->persistence_discarded = true;
        static_cast<void>(::fsync(impl_->directory.value));
        return true;
    } catch (...) { return false; }
}
std::optional<std::shared_ptr<void>> JitNativeCache::reserve_portable_namespace(const std::filesystem::path& hint) noexcept {
    try {
        auto& config = platform();
        std::filesystem::path path;
        std::shared_ptr<JitNativeCache> owner;
        {
            const std::lock_guard lock{config.mutex}; path = config.directory;
            if (const auto found = config.owners.find(hint.lexically_normal().string()); found != config.owners.end())
                owner = found->second.lock();
        }
        if (path.empty() || hint.empty()) return std::shared_ptr<void>{};
        if (owner && !owner->discard_persistence()) return {};
        if (::mkdir(path.c_str(), 0700) != 0 && errno != EEXIST) return {};
        Fd directory{::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)};
        struct stat status{};
        if (directory.value < 0 || ::fstat(directory.value, &status) != 0 || status.st_uid != ::geteuid()) return {};
        if ((status.st_mode & 077U) != 0 && ::fchmod(directory.value, 0700) != 0) return {};
        if (::fstat(directory.value, &status) != 0 || (status.st_mode & 077U) != 0) return {};
        const auto text = hint.lexically_normal().string();
        const auto name = "native-" + sha256(std::as_bytes(std::span{text.data(), text.size()})).hex();
        auto reservation = std::make_shared<Fd>();
        reservation->value = ::openat(directory.value, (name + ".lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (!private_file(reservation->value) || ::flock(reservation->value, LOCK_SH | LOCK_NB) != 0) return {};
        const bool removed_pack = remove_private_file(directory.value, name + ".pack");
        if (!removed_pack) return {};
        const bool removed_commit = remove_private_file(directory.value, name + ".commit");
        if (!removed_commit) return {};
        static_cast<void>(::fsync(directory.value));
        return std::static_pointer_cast<void>(reservation);
    } catch (...) { return {}; }
}
} // namespace ilemu

#else

namespace ilemu {
struct JitNativeCache::Impl {};
void configure_jit_native_cache(std::filesystem::path,
    std::optional<std::array<std::byte, 32>> (*)(std::span<const std::byte>)) {}
std::shared_ptr<JitNativeCache> JitNativeCache::open(const std::filesystem::path&,
    std::size_t, std::size_t) { return {}; }
JitNativeCache::JitNativeCache(std::unique_ptr<Impl> impl) : impl_{std::move(impl)} {}
JitNativeCache::~JitNativeCache() = default;
std::shared_ptr<const BlockArtifact> JitNativeCache::lookup(const JitArtifactKey&) noexcept { return {}; }
void JitNativeCache::offer(std::shared_ptr<const BlockArtifact>) noexcept {}
void JitNativeCache::cancel_writeback() noexcept {}
bool JitNativeCache::discard_persistence() noexcept { return true; }
std::optional<std::shared_ptr<void>> JitNativeCache::reserve_portable_namespace(const std::filesystem::path&) noexcept {
    return std::shared_ptr<void>{};
}
} // namespace ilemu

#endif
