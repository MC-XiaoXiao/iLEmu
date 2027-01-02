/* SPDX-License-Identifier: GPL-3.0-or-later */
#include "foundation/jit_native_cache.hpp"
#include <utility>

#if defined(__ANDROID__) || defined(ILEMU_NATIVE_CACHE_TESTING)
#include "foundation/jit_artifact.hpp"
#include "dynarmic/interface/A32/native_code_template.h"

#include <algorithm>
#include <atomic>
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
#include <shared_mutex>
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
constexpr std::size_t maximum_pack_bytes = 256U * 1024U * 1024U;
constexpr std::uint64_t maximum_directory_bytes = 512ULL * 1024ULL * 1024ULL;
constexpr std::size_t maximum_index_bytes = 32U * 1024U * 1024U;
constexpr std::size_t maximum_queue_bytes = 16U * 1024U * 1024U;
constexpr std::size_t maximum_record_bytes = 512U * 1024U;
constexpr std::size_t group_target_bytes = 32U * 1024U;
constexpr std::size_t maximum_group_bytes = maximum_record_bytes + 4U;
constexpr std::size_t maximum_logical_bytes = 1024U * 1024U * 1024U;
constexpr std::size_t maximum_records = 1048576U;
// The high bit of the group count marks an LZ4 body. Legacy readers
// reject this count and rebuild the optional index from the same pack.
constexpr std::uint32_t compressed_index = 1U << 31U;
static_assert(maximum_records < compressed_index);
static_assert(maximum_pack_bytes + maximum_index_bytes <= maximum_directory_bytes);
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
template<class T> void append_objects(Bytes& bytes, std::span<const T> objects) {
    static_assert(std::is_trivially_copyable_v<T> && std::has_unique_object_representations_v<T>);
    if (!objects.empty()) append(bytes, std::as_bytes(objects));
}
template<class T> void append_object(Bytes& bytes, const T& object) {
    append_objects(bytes, std::span{&object, 1});
}
void append_u64(Bytes& bytes, std::uint64_t value, unsigned count = 8) {
    for (unsigned i = 0; i < count; ++i) bytes.push_back(static_cast<std::byte>(value >> (8U * i)));
}
struct Reader {
    std::span<const std::byte> bytes;
    bool take(std::span<std::byte> destination) {
        // Implicit-page native records have empty dependency vectors.
        if (destination.empty()) return true;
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
struct DiskSpace {
    std::uint64_t available{}, headroom{};
};
DiskSpace disk_space(int fd) {
    struct statvfs space{};
    if (::fstatvfs(fd, &space) != 0 || !space.f_frsize) return {};
    constexpr auto maximum = std::numeric_limits<std::uint64_t>::max();
    constexpr std::uint64_t reserve = 128ULL * 1024ULL * 1024ULL;
    const std::uint64_t block = space.f_frsize;
    const auto available = space.f_bavail > maximum / block ? maximum
        : static_cast<std::uint64_t>(space.f_bavail) * block;
    // Round the spendable balance down to whole filesystem blocks. Never
    // add a write size to the reserve or count space freed by a future rename.
    const auto balance = available > reserve ? available - reserve : 0U;
    return {available, balance - balance % block};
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
    // Four 32-bit fields and one 64-bit duration follow the key. Both
    // dependency counts were bounded before computing the serialized size.
    const auto overhead = sizeof(JitArtifactKey) + 24U +
        artifact.data.code_dependencies.size() * sizeof(JitCodeDependency) +
        artifact.data.constant_dependencies.size() * sizeof(JitConstantDependency);
    if (native.empty() || overhead > maximum_record_bytes ||
        native.size() > maximum_record_bytes - overhead) return {};
    Bytes bytes;
    bytes.reserve(overhead + native.size());
    append_object(bytes, artifact.key);
    append_u64(bytes, artifact.data.implicit_native_page_dependency ? 1U : 0U, 4);
    append_u64(bytes, artifact.data.translation_nanoseconds);
    append_u64(bytes, artifact.data.code_dependencies.size(), 4);
    append_u64(bytes, artifact.data.constant_dependencies.size(), 4);
    append_u64(bytes, native.size(), 4);
    append_objects(bytes, std::span{artifact.data.code_dependencies});
    append_objects(bytes, std::span{artifact.data.constant_dependencies});
    append(bytes, std::as_bytes(std::span{native}));
    return bytes;
}
} // namespace

struct JitNativeCache::Impl {
    struct Record {
        std::uint32_t group{}, offset{}, bytes{};
        bool rejected{};
    };
    struct IndexedRecord { std::size_t hash; Record record; };
    struct Group { std::uint32_t offset, bytes, expanded; Tag hash; };
    // This fixed-width format excludes padding, pointers and transient rejection state.
    using IndexEntry = std::array<std::uint32_t, 5>;
    static_assert(sizeof(Group) == 44 && sizeof(IndexEntry) == 20);
    static bool before(const IndexedRecord& a, const IndexedRecord& b) {
        if (a.hash != b.hash) return a.hash < b.hash;
        if (a.record.group != b.record.group) return a.record.group > b.record.group;
        return a.record.offset > b.record.offset;
    }
    struct CachedGroup {
        std::shared_ptr<const Bytes> bytes;
        std::list<std::size_t>::iterator position;
        bool protected_group{};
    };
    struct Inflation {
        std::condition_variable ready;
        std::shared_ptr<const Bytes> result;
        bool done{};
    };
    struct Pending { std::shared_ptr<const BlockArtifact> artifact; std::size_t charge; };
    Fd directory, ownership, reservation, pack;
    std::string pack_name, commit_name, index_name, index_temp_name;
    ContentIdentity namespace_id;
    Authenticate authenticate;
    std::size_t quota, group_budget, logical_limit, written{}, committed{}, record_count{}, queue_bytes{}, logical_bytes{};
    std::size_t record_limit{}, index_limit{}, queue_limit{}, namespace_limit{};
    bool interactive{};
    std::size_t disk_limit{};
    std::optional<Tag> unseeded_digest;
    // Writer-only additions. Readers never see uncommitted data or moving vectors.
    std::vector<Group> additions;
    std::vector<IndexedRecord> new_records;
    std::vector<Group> groups;
    std::unordered_map<std::size_t, CachedGroup> expanded_groups;
    // Guarded by mutex. Rehash preserves pointers and eviction clears this
    // non-owning hint, so adjacent records never pin an extra group.
    CachedGroup* last_group{};
    std::unordered_map<std::size_t, std::shared_ptr<Inflation>> inflating;
    std::list<std::size_t> probation, protected_groups;
    std::size_t protected_bytes{}, reserved_bytes{};
    std::uint64_t joined_inflations{};
    std::size_t group_bytes{}, group_peak_bytes{};
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest{EVP_MD_CTX_new(), &EVP_MD_CTX_free};
    std::mutex mutex;
    std::mutex retirement_mutex;
    std::shared_mutex pack_readers;
    std::atomic<bool> retiring{};
    std::mutex publication_mutex;
    bool invalidated{};
    std::unordered_set<std::size_t> quarantined;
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
    bool stopping{}, saturated{}, low_disk{};
    std::atomic<bool> writable{true};
    bool persistence_discarded{};
    std::thread worker;
    // Each successful lookup decodes exactly one template. This diagnostic
    // count is only consumed at shutdown and publishes no cache state.
    std::atomic<std::uint64_t> decoded_hits{};
    std::uint64_t decode_failures{}, saved{}, skipped{}, authentication_failures{}, incompatible_packs{}, commits{}, bytes_written{}, group_inflations{};
    std::atomic<std::uint64_t> dropped_saturated{}, dropped_busy{}, dropped_queue{}, dropped_oversize{};
    std::chrono::steady_clock::time_point last_commit{std::chrono::steady_clock::now()};

    struct Budget {
        std::size_t data, disk, records, index, queue, resident;
    };

    Impl(const std::filesystem::path& path, Authenticate service,
        const std::filesystem::path& hint, Budget budget, std::size_t total, bool ui)
        : authenticate{service}, quota{maximum_pack_bytes}, group_budget{budget.resident},
          logical_limit{maximum_logical_bytes}, record_limit{budget.records},
          index_limit{budget.index}, queue_limit{budget.queue}, namespace_limit{total},
          interactive{ui}, disk_limit{maximum_pack_bytes + maximum_index_bytes} {
        if (!digest || budget.data < header().size() || header().empty())
            throw std::runtime_error{"native cache quota or backend"};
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
        const auto base = "native-" + namespace_id.hex();
        const auto stem = base + (interactive ? ".ui" : "");
        pack_name = stem + ".pack";
        commit_name = stem + ".commit";
        index_name = pack_name + ".idx";
        index_temp_name = index_name + ".tmp";
        // The parent owns both leases for the lifetime of both writers.
        if (!interactive) {
            const auto ownership_name = base + ".lock";
            ownership.value = ::openat(directory.value, ownership_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (!private_file(ownership.value) || ::flock(ownership.value, LOCK_EX | LOCK_NB) != 0)
                throw std::runtime_error{"native cache namespace owner"};
            reservation.value = ::openat(directory.value, ".native-cache.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
            if (!private_file(reservation.value) || ::flock(reservation.value, LOCK_EX | LOCK_NB) != 0)
                throw std::runtime_error{"native cache owner"};
            reserve_directory_quota();
        }
        pack.value = ::openat(directory.value, pack_name.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (!private_file(pack.value) || ::flock(pack.value, LOCK_EX | LOCK_NB) != 0) throw std::runtime_error{"native cache file"};
        // Read the original unsplit namespace using its historical bounds.
        // No reader or writer is published until rotation is durable.
        const auto load_start = std::chrono::steady_clock::now();
        const bool loaded = load();
        const char* index_source = unseeded_digest ? "sidecar" : loaded ? "pack" : "empty";
        const auto load_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - load_start).count();
        if (!loaded) {
            const auto& initial = header();
            written = initial.size();
            ::unlinkat(directory.value, index_name.c_str(), 0);
            records.clear(); groups.clear(); record_count = 0; logical_bytes = 0;
            if (::ftruncate(pack.value, 0) != 0 || (!write_with_headroom(pack.value, initial) && !low_disk))
                throw std::runtime_error{"native cache initialize"};
            if (low_disk) written = 0;
            ::unlinkat(directory.value, commit_name.c_str(), 0);
            if (EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1 ||
                EVP_DigestUpdate(digest.get(), initial.data(), initial.size()) != 1)
                throw std::runtime_error{"native cache digest"};
        }
        committed = written;
        quota = budget.data;
        disk_limit = budget.disk;
        logical_limit = std::min(maximum_logical_bytes, quota * 4U);
        if (const auto* reason = limit_exceeded(written, groups.size(), record_count, logical_bytes)) {
            std::fprintf(stderr, "[jit-native-cache] pack=%s rotation=%s authenticated-bytes=%zu\n",
                interactive ? "interactive" : "background", reason, written);
            rotate_prefix();
        }
        if (!index_space_available(written, 0) && !remove_private_file(directory.value, index_name))
            throw std::runtime_error{"native cache stale index"};
        // Only a verified commit can authorize retaining an existing prefix.
        if (::ftruncate(pack.value, static_cast<off_t>(written)) != 0)
            throw std::runtime_error{"native cache truncate"};
        if (loaded && !unseeded_digest) {
            // Rebuild a missing/stale sidecar only after applying the new
            // partition limits and truncating the authenticated old tail.
            Tag hash{};
            if (finish_digest(digest.get(), hash)) save_index(hash);
        }
        saturated = !can_admit();
        const auto space = disk_space(pack.value);
        low_disk = low_disk || space.headroom < commit_metadata_bytes;
        writable = !saturated && !low_disk;
        std::fprintf(stderr, "[jit-native-cache] pack=%s loaded=%zu authenticated-bytes=%zu logical-bytes=%zu quota-bytes=%zu group-budget=%zu auth-rejected=%llu incompatible=%llu index-bytes=%zu write=%u"
            " write-reason=%s groups=%zu serialized-index-bytes=%zu disk-limit=%zu free-disk-bytes=%llu index-source=%s load-ms=%lld\n",
            interactive ? "interactive" : "background", records.size(), written, logical_bytes, quota, group_budget,
            static_cast<unsigned long long>(authentication_failures), static_cast<unsigned long long>(incompatible_packs),
            records.capacity() * sizeof(IndexedRecord) + sizeof(bucket_offsets), writable ? 1U : 0U,
            saturated ? "saturated" : low_disk ? "low-disk" : "ok", groups.size(),
            index_bytes(groups.size(), record_count), disk_limit, static_cast<unsigned long long>(space.available),
            index_source, static_cast<long long>(load_ms));
        if (writable)
            worker = std::thread{[this] { run(); }};
    }
    ~Impl() {
        { const std::lock_guard lock{mutex}; stopping = true; }
        condition.notify_one();
        if (worker.joinable()) worker.join();
        const auto dropped = dropped_saturated.load() + dropped_busy.load() +
            dropped_queue.load() + dropped_oversize.load();
        const auto hits = static_cast<unsigned long long>(decoded_hits.load(std::memory_order_relaxed));
        std::fprintf(stderr, "[jit-native-cache] pack=%s hits=%llu decoded=%llu saved=%llu codec-skipped=%llu decode-failed=%llu dropped=%llu dropped-saturated=%llu dropped-busy=%llu dropped-queue=%llu dropped-oversize=%llu commits=%llu written-bytes=%llu committed-bytes=%zu logical-bytes=%zu group-inflations=%llu group-peak-bytes=%zu queue-bytes=%zu\n",
            interactive ? "interactive" : "background", hits, hits, static_cast<unsigned long long>(saved),
            static_cast<unsigned long long>(skipped), static_cast<unsigned long long>(decode_failures),
            static_cast<unsigned long long>(dropped), static_cast<unsigned long long>(dropped_saturated.load()),
            static_cast<unsigned long long>(dropped_busy.load()), static_cast<unsigned long long>(dropped_queue.load()),
            static_cast<unsigned long long>(dropped_oversize.load()), static_cast<unsigned long long>(commits),
            static_cast<unsigned long long>(bytes_written), committed, logical_bytes, static_cast<unsigned long long>(group_inflations), group_peak_bytes, queue_bytes);
    }
    Bytes message(std::size_t length, const Tag& hash) const {
        Bytes result;
        append(result, authentication_domain);
        append(result, namespace_id.digest);
        if (interactive) append(result, "/interactive/v1");
        append_u64(result, length);
        append(result, hash);
        return result;
    }
    void reserve_directory_quota() {
        const auto other_limit = maximum_directory_bytes - namespace_limit;
        struct Candidate { std::string name; std::uint64_t bytes; std::int64_t modified; };
        std::vector<Candidate> candidates;
        std::uint64_t other_bytes{};
        const auto close_directory = [](DIR* handle) { ::closedir(handle); };
        std::unique_ptr<DIR, decltype(close_directory)> entries{::fdopendir(::dup(directory.value)), close_directory};
        if (!entries) throw std::runtime_error{"native cache directory scan"};
        while (const auto* entry = ::readdir(entries.get())) {
            const std::string name{entry->d_name};
            if (name.size() < 76U || !name.starts_with("native-") ||
                !std::all_of(name.begin() + 7, name.begin() + 71, [](char c) {
                    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                })) continue;
            auto suffix = std::string_view{name}.substr(71);
            if (suffix.starts_with(".ui.")) suffix.remove_prefix(3);
            if (suffix == ".pack.idx.tmp" ||
                (suffix.starts_with(".commit.tmp-") && suffix.size() == 28U &&
                    suffix.substr(12).find_first_not_of("0123456789abcdef") == std::string_view::npos)) {
                // The directory lease excludes every active index publisher.
                if (!remove_private_file(directory.value, name))
                    throw std::runtime_error{"native cache stale index"};
                continue;
            }
            if (name == pack_name || name == "native-" + namespace_id.hex() + ".ui.pack" ||
                suffix != ".pack") continue;
            Fd file{::openat(directory.value, name.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW)};
            struct stat status{};
            if (!private_file(file.value) || ::fstat(file.value, &status) != 0 || status.st_size < 0) continue;
            auto bytes = static_cast<std::uint64_t>(status.st_size) + commit_metadata_bytes;
            if (::fstatat(directory.value, (name + ".idx").c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0 &&
                S_ISREG(status.st_mode) && status.st_size > 0) {
                const auto index = static_cast<std::uint64_t>(status.st_size);
                if (index > std::numeric_limits<std::uint64_t>::max() - bytes)
                    throw std::runtime_error{"native cache directory quota"};
                bytes += index;
            }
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
            ::unlinkat(directory.value, (candidate.name + ".idx").c_str(), 0);
            ::unlinkat(directory.value, (candidate.name + ".idx.tmp").c_str(), 0);
            other_bytes -= candidate.bytes;
        }
        if (other_bytes > other_limit)
            throw std::runtime_error{"native cache directory full"};
    }
    Bytes index_message(std::size_t length, const Tag& hash, std::span<const std::byte> payload) const {
        auto result = message(length, hash);
        append(result, "/index/v1");
        append(result, sha256(header()).digest);
        append(result, sha256(payload).digest);
        return result;
    }
    bool load_index(std::size_t length, const Tag& hash) {
        Fd file{::openat(directory.value, index_name.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW)};
        struct stat status{};
        if (!private_file(file.value) || ::fstat(file.value, &status) != 0 || status.st_size < 40 ||
            length > disk_limit ||
            static_cast<std::uint64_t>(status.st_size) > std::min(maximum_index_bytes, disk_limit - length))
            return false;
        Bytes data(static_cast<std::size_t>(status.st_size));
        if (!read_at(file.value, data)) return false;
        const auto payload = std::span{data}.first(data.size() - sizeof(Tag));
        const auto tag = authenticate(index_message(length, hash, payload));
        if (!tag || CRYPTO_memcmp(tag->data(), data.data() + payload.size(), tag->size())) return false;
        Reader input{payload};
        std::uint64_t ng{}, nr{};
        if (!input.integer(ng, 4) || !input.integer(nr, 4)) return false;
        const bool compressed = (ng & compressed_index) != 0;
        ng &= ~compressed_index;
        if (ng > nr || nr > maximum_records) return false;
        const auto expected = ng * sizeof(Group) + nr * sizeof(IndexEntry);
        Bytes expanded;
        if (compressed) {
            if (expected > maximum_index_bytes - 40U || input.bytes.size() >= expected) return false;
            expanded.resize(static_cast<std::size_t>(expected));
            if (LZ4_decompress_safe(reinterpret_cast<const char*>(input.bytes.data()),
                    reinterpret_cast<char*>(expanded.data()), static_cast<int>(input.bytes.size()),
                    static_cast<int>(expected)) != static_cast<int>(expected)) return false;
            input.bytes = expanded;
        }
        if (input.bytes.size() != expected) return false;
        std::vector<Group> sources(static_cast<std::size_t>(ng));
        if (!input.take(std::as_writable_bytes(std::span{sources}))) return false;
        std::size_t position = header().size(), logical{};
        for (const auto& g : sources) {
            if (g.offset != position + 8U || g.offset > length || !g.bytes || g.bytes > length - g.offset ||
                g.bytes > static_cast<unsigned>(LZ4_compressBound(static_cast<int>(maximum_group_bytes))) ||
                !g.expanded || g.expanded > maximum_group_bytes || g.expanded > logical_limit - logical) return false;
            logical += g.expanded;
            position = g.offset + g.bytes;
        }
        if (position != length) return false;
        std::vector<IndexedRecord> entries;
        entries.reserve(static_cast<std::size_t>(nr));
        for (std::size_t i = 0; i < nr; ++i) {
            IndexEntry e{};
            if (!input.object(e) || e[2] >= ng || e[3] < 4 || e[3] > sources[e[2]].expanded ||
                !e[4] || e[4] > maximum_record_bytes || e[4] > sources[e[2]].expanded - e[3]) return false;
            const auto key = static_cast<std::size_t>((std::uint64_t{e[1]} << 32U) | e[0]);
            entries.push_back({key, {e[2], e[3], e[4], false}});
        }
        if (!std::is_sorted(entries.begin(), entries.end(), before)) return false;
        groups.swap(sources);
        records.swap(entries);
        logical_bytes = logical;
        record_count = records.size();
        return true;
    }
    // Until rename both sidecars occupy space. Charge the old file's actual
    // allocation (including preallocation) and round up the temporary file.
    bool index_space_available(std::size_t pack_bytes, std::size_t temporary_bytes) const {
        if (pack_bytes > disk_limit || temporary_bytes > index_limit)
            return false;
        auto remaining = disk_limit - pack_bytes;
        struct stat status{};
        if (::fstatat(directory.value, index_name.c_str(), &status, AT_SYMLINK_NOFOLLOW) == 0) {
            if (!S_ISREG(status.st_mode) || status.st_blocks < 0 ||
                static_cast<std::uint64_t>(status.st_blocks) > remaining / 512U)
                return false;
            remaining -= static_cast<std::size_t>(status.st_blocks) * 512U;
        } else if (errno != ENOENT) {
            return false;
        }
        if (!temporary_bytes)
            return true;
        if (::fstat(directory.value, &status) != 0 || status.st_blksize <= 0)
            return false;
        const auto block = static_cast<std::size_t>(status.st_blksize);
        return (temporary_bytes - 1U) / block < remaining / block;
    }
    static std::size_t index_bytes(std::size_t count, std::size_t entries) {
        return 40U + count * sizeof(Group) + entries * sizeof(IndexEntry);
    }
    // All serialized groups contain at least one record. Check record bounds
    // before multiplying, and pack bounds before subtracting from disk_limit.
    const char* limit_exceeded(std::size_t bytes, std::size_t group_count,
        std::size_t entries, std::size_t logical) const {
        if (bytes > quota) return "quota";
        if (bytes > disk_limit) return "disk";
        if (entries > record_limit || group_count > entries) return "records";
        if (logical > logical_limit) return "logical";
        const auto index = index_bytes(group_count, entries);
        if (index > index_limit) return "index";
        if (index > disk_limit - bytes) return "pack+index";
        return nullptr;
    }
    bool fits_append(std::size_t stored, std::size_t entries, std::size_t expanded) const {
        // Current values are bounded at open and after every append. Each
        // increment is bounded by the codec's group and record limits.
        return !limit_exceeded(written + 8U + stored, groups.size() + additions.size() + 1U,
            record_count + entries, logical_bytes + expanded);
    }
    bool can_admit() const {
        // Leave at most a small compressed tail instead of retrying every
        // future offer for the last few bytes. The logical record includes
        // its length, key, flags, time, three counts and a nonempty payload.
        constexpr std::size_t tail = 128U;
        constexpr std::size_t minimum_logical = sizeof(JitArtifactKey) + 4U + 24U + 1U;
        return fits_append(tail, 1U, minimum_logical) && index_space_available(written + 8U + tail, 0);
    }
    void stop_writeback() {
        const std::lock_guard lock{mutex};
        writable = false;
        queue.clear();
        pending_keys.clear();
        queue_bytes = 0;
    }
    bool write_with_headroom(int fd, std::span<const std::byte> bytes, std::size_t offset = 0) {
        // Serialize the check and allocation across the interactive and
        // background writers. Neither can spend the other's last free blocks.
        static std::mutex allocation_mutex;
        {
            const std::lock_guard lock{allocation_mutex};
            if (bytes.size() <= disk_space(fd).headroom)
                return write_at(fd, bytes, offset);
        }
        low_disk = true;
        stop_writeback();
        return false;
    }
    void save_index(const Tag& hash) {
        const auto count = groups.size() + additions.size();
        const auto size = index_bytes(count, record_count);
        if (size > index_limit) return;
        // The new commit is durable. Reclaim its obsolete sidecar if both
        // generations would exceed the partition's block allocation.
        bool compress = false;
        if (!index_space_available(written, size)) {
            if (!remove_private_file(directory.value, index_name)) return;
            compress = !index_space_available(written, size);
        }
        Bytes data;
        data.reserve(size);
        append_u64(data, count, 4);
        append_u64(data, record_count, 4);
        append(data, std::as_bytes(std::span{groups}));
        append(data, std::as_bytes(std::span{additions}));
        std::sort(new_records.begin(), new_records.end(), before);
        auto base = records.cbegin();
        auto extra = new_records.cbegin();
        while (base != records.cend() || extra != new_records.cend()) {
            const auto& item = extra == new_records.cend() ||
                (base != records.cend() && before(*base, *extra)) ? *base++ : *extra++;
            append_object(data, IndexEntry{static_cast<std::uint32_t>(item.hash),
                static_cast<std::uint32_t>(std::uint64_t{item.hash} >> 32U),
                item.record.group, item.record.offset, item.record.bytes});
        }
        if (data.size() + sizeof(Tag) != size) return;
        // A nearly full pack can leave room for the serialized index but
        // not its final partial filesystem block. Keep the same pack and
        // quota, and authenticate the exact bytes that will be published.
        if (compress) {
            constexpr std::size_t prefix = 8U;
            const auto body = std::span{data}.subspan(prefix);
            if (body.empty()) return;
            Bytes compact;
            compact.reserve(size);
            append_u64(compact, count | compressed_index, 4);
            append_u64(compact, record_count, 4);
            compact.resize(data.size());
            const int stored = LZ4_compress_default(reinterpret_cast<const char*>(body.data()),
                reinterpret_cast<char*>(compact.data() + prefix), static_cast<int>(body.size()),
                static_cast<int>(body.size() - 1U));
            if (stored <= 0) return;
            compact.resize(prefix + static_cast<std::size_t>(stored));
            if (!index_space_available(written, compact.size() + sizeof(Tag))) return;
            data.swap(compact);
        }
        const auto tag = authenticate(index_message(written, hash, data));
        if (!tag) return;
        append(data, *tag);
        // Namespace and directory leases serialize publishers. An interrupted
        // publication leaves the v1 commit authoritative and fully recoverable.
        const auto& temp = index_temp_name;
        ::unlinkat(directory.value, temp.c_str(), 0);
        Fd file{::openat(directory.value, temp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600)};
        if (!private_file(file.value) || !write_with_headroom(file.value, data) || ::fsync(file.value) ||
            ::renameat(directory.value, temp.c_str(), directory.value, index_name.c_str()))
            ::unlinkat(directory.value, temp.c_str(), 0);
    }
    // Serialize invalidation with publication, independently of worker join.
    // Once poisoned, no later append can republish this prefix.
    void invalidate_prefix() {
        const std::lock_guard lock{publication_mutex};
        if (invalidated || retiring.load()) return;
        invalidated = true;
        ::unlinkat(directory.value, commit_name.c_str(), 0);
        ::unlinkat(directory.value, index_name.c_str(), 0);
        static_cast<void>(::fsync(directory.value));
    }
    bool seed_writer() {
        if (!unseeded_digest) return true;
        // Reconstruct the incremental SHA state only on first append, off the
        // boot path. Never sign an extension of an unverified mutable prefix.
        if (EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1) return false;
        Bytes buffer(256U * 1024U);
        for (std::size_t pos = 0; pos < written;) {
            const auto part = std::span{buffer}.first(std::min(buffer.size(), written - pos));
            if (!read_at(pack.value, part, pos) || EVP_DigestUpdate(digest.get(), part.data(), part.size()) != 1)
                return false;
            pos += part.size();
        }
        Tag actual{};
        if (!finish_digest(digest.get(), actual)) return false;
        if (CRYPTO_memcmp(actual.data(), unseeded_digest->data(), actual.size())) {
            invalidate_prefix();
            // A whole-prefix mismatch cannot identify one bad group. Keep
            // verified hot snapshots, but retire all further cold reads.
            const std::lock_guard lock{mutex};
            retiring.store(true);
            return false;
        }
        unseeded_digest.reset();
        return true;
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
        written = static_cast<std::size_t>(length);
        const auto tag = authenticate(message(written, expected_hash));
        if (!tag) throw std::runtime_error{"native cache authentication temporarily unavailable"};
        if (CRYPTO_memcmp(tag->data(), expected_tag.data(), expected_tag.size()) != 0) return reject();
        Bytes pack_header(header().size());
        if (::fstat(pack.value, &status) != 0 || status.st_size < static_cast<off_t>(length) ||
            !read_at(pack.value, pack_header)) return reject();
        if (pack_header != header()) {
            ++incompatible_packs;
            return false;
        }
        if (load_index(written, expected_hash)) {
            unseeded_digest = expected_hash;
            build_buckets();
            return true;
        }
        // A stale or oversized sidecar cannot count against a new, smaller
        // budget while the verified prefix is being reindexed.
        ::unlinkat(directory.value, index_name.c_str(), 0);
        // Legacy or stale sidecar. Authenticate one immutable snapshot before
        // deriving any metadata or per-group digests from it.
        Bytes exact(written);
        if (!read_at(pack.value, exact)) return reject();
        Tag hash{};
        if (EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1 ||
            EVP_DigestUpdate(digest.get(), exact.data(), exact.size()) != 1 || !finish_digest(digest.get(), hash) ||
            CRYPTO_memcmp(hash.data(), expected_hash.data(), hash.size())) return reject();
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
            groups.push_back({static_cast<std::uint32_t>(offset + 8U), static_cast<std::uint32_t>(stored_bytes),
                static_cast<std::uint32_t>(expanded.size()), sha256(chunk.bytes.first(static_cast<std::size_t>(stored_bytes))).digest});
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
        std::sort(records.begin(), records.end(), before);
        records.shrink_to_fit();
        build_buckets();
        return true;
    }
    void build_buckets() {
        // The hash prefix bounds the search without changing collision order.
        std::size_t record = 0;
        for (std::size_t bucket = 0; bucket < bucket_count; ++bucket) {
            bucket_offsets[bucket] = static_cast<std::uint32_t>(record);
            while (record < records.size() && hash_bucket(records[record].hash) == bucket)
                ++record;
        }
        bucket_offsets.back() = static_cast<std::uint32_t>(record);
    }
    // Only a second access earns protection. Reserve at least a quarter of
    // the background partition for probation, measured in bytes, not entries.
    void touch_group(CachedGroup& entry) {
        if (interactive) {
            probation.splice(probation.end(), probation, entry.position);
            return;
        }
        if (entry.protected_group) {
            protected_groups.splice(protected_groups.end(), protected_groups, entry.position);
            return;
        }
        protected_groups.splice(protected_groups.end(), probation, entry.position);
        entry.protected_group = true;
        protected_bytes += entry.bytes->size();
        while (protected_bytes > group_budget * 3U / 4U) {
            auto& oldest = expanded_groups.at(protected_groups.front());
            oldest.protected_group = false;
            protected_bytes -= oldest.bytes->size();
            probation.splice(probation.end(), protected_groups, oldest.position);
        }
    }
    bool reserve_group(std::size_t size) {
        // Charge concurrent output buffers before allocating them. Even under
        // extreme parallelism, optional misses cannot overrun the partition.
        if (size > group_budget - reserved_bytes) return false;
        const auto target = group_budget - reserved_bytes - size;
        if (group_bytes > target) {
            // Check that enough space can be freed before evicting anything.
            // While mutex is held readers can release pins but cannot add any.
            const auto trim = [&](auto& segment, std::size_t& remaining, bool evict) {
                for (auto it = segment.begin(); it != segment.end() && remaining > target;) {
                    const auto oldest = expanded_groups.find(*it);
                    const auto& entry = oldest->second;
                    // Readers and newly awakened joiners may still own this
                    // buffer. Keep charging it until eviction can free the bytes.
                    if (entry.bytes.use_count() != 1) { ++it; continue; }
                    remaining -= entry.bytes->size();
                    if (!evict) { ++it; continue; }
                    if (entry.protected_group) protected_bytes -= entry.bytes->size();
                    if (last_group == &entry) last_group = nullptr;
                    expanded_groups.erase(oldest);
                    it = segment.erase(it);
                }
            };
            auto projected = group_bytes;
            trim(probation, projected, false);
            trim(protected_groups, projected, false);
            if (projected > target) return false;
            trim(probation, group_bytes, true);
            trim(protected_groups, group_bytes, true);
        }
        reserved_bytes += size;
        group_peak_bytes = std::max(group_peak_bytes, group_bytes + reserved_bytes);
        return true;
    }
    std::shared_ptr<const Bytes> inflate(std::size_t group, const Group& source, bool& reserved) {
        Bytes compressed(source.bytes);
        {
            // Serialize descriptor lifetime with discard, never hold the
            // lookup mutex across disk I/O or decompression.
            const std::shared_lock reader{pack_readers};
            if (retiring.load() || pack.value < 0 || !read_at(pack.value, compressed, source.offset)) return {};
        }
        const auto actual = sha256(compressed);
        if (CRYPTO_memcmp(source.hash.data(), actual.digest.data(), source.hash.size())) {
            {
                const std::lock_guard lock{mutex};
                quarantined.insert(group);
                writable = false;
            }
            invalidate_prefix();
            return {};
        }
        {
            const std::lock_guard lock{mutex};
            if (retiring.load() || !reserve_group(source.expanded)) return {};
            reserved = true;
        }
        auto bytes = std::make_shared<Bytes>(source.expanded);
        if (LZ4_decompress_safe(reinterpret_cast<const char*>(compressed.data()),
                reinterpret_cast<char*>(bytes->data()), static_cast<int>(source.bytes), static_cast<int>(source.expanded)) !=
            static_cast<int>(source.expanded)) return {};
        return bytes;
    }
    std::shared_ptr<const Bytes> expanded_group(const Record& record) {
        const auto group = record.group;
        std::shared_ptr<Inflation> flight;
        {
            std::unique_lock lock{mutex};
            // Only the rejection flag is mutable in the startup index.
            if (record.rejected) return {};
            if (last_group && *last_group->position == group) {
                // Second use still earns protection, even on a hint hit.
                if (!interactive && !last_group->protected_group) touch_group(*last_group);
                return last_group->bytes;
            }
            if (const auto found = expanded_groups.find(group); found != expanded_groups.end()) {
                last_group = &found->second;
                touch_group(found->second);
                return found->second.bytes;
            }
            if (group >= groups.size() || retiring.load() || quarantined.contains(group)) return {};
            if (const auto found = inflating.find(group); found != inflating.end()) {
                flight = found->second;
                ++joined_inflations;
                flight->ready.wait(lock, [&] { return flight->done; });
                // The shared result pins the charged bytes until all joiners
                // have acquired their own reference, including after discard.
                return flight->result;
            }
            flight = std::make_shared<Inflation>();
            inflating.emplace(group, flight);
        }

        // groups is immutable after startup. Every exit after registration,
        // including allocation and digest failures, publishes to all joiners.
        const auto& source = groups[group];
        bool reserved = false;
        std::shared_ptr<const Bytes> bytes;
        try {
            bytes = inflate(group, source, reserved);
        } catch (...) {
            // A failed allocation or digest is a shared cache miss.
        }
        {
            const std::lock_guard lock{mutex};
            if (reserved) reserved_bytes -= source.expanded;
            // Retirement and resident publication linearize under mutex.
            // An already reserved decompression may outlive descriptor close.
            if (retiring.load()) bytes.reset();
            if (bytes) {
                ++group_inflations;
                try {
                    probation.push_back(group);
                    try {
                        last_group = &expanded_groups.emplace(group,
                            CachedGroup{bytes, std::prev(probation.end())}).first->second;
                    } catch (...) {
                        probation.pop_back();
                        throw;
                    }
                    group_bytes += bytes->size();
                } catch (...) {
                    bytes.reset();
                }
            }
            flight->result = std::move(bytes);
            flight->done = true;
            inflating.erase(group);
        }
        flight->ready.notify_all();
        return flight->result;
    }
    // At exclusive startup only, rotate an oversized generation at
    // a complete group boundary. Authenticate every retained byte against
    // the verified index. Publish the shorter commit BEFORE dropping its tail:
    // either commit remains recoverable across a crash, without a second pack.
    void rotate_prefix() {
        if (EVP_DigestInit_ex(digest.get(), EVP_sha256(), nullptr) != 1 ||
            EVP_DigestUpdate(digest.get(), header().data(), header().size()) != 1)
            throw std::runtime_error{"native cache rotation digest"};
        std::vector<std::size_t> counts(groups.size());
        for (const auto& entry : records) ++counts[entry.record.group];
        std::size_t keep{};
        written = header().size();
        logical_bytes = record_count = 0;
        for (const auto& group : groups) {
            const auto end = static_cast<std::size_t>(group.offset) + group.bytes;
            if (end > quota * 3U / 4U || logical_bytes + group.expanded > logical_limit * 3U / 4U ||
                record_count + counts[keep] > record_limit * 3U / 4U ||
                index_bytes(keep + 1, record_count + counts[keep]) > index_limit * 3U / 4U ||
                end + index_bytes(keep + 1, record_count + counts[keep]) > disk_limit * 3U / 4U) break;
            Bytes chunk(8U + group.bytes);
            if (!read_at(pack.value, chunk, written)) throw std::runtime_error{"native cache rotation read"};
            Reader prefix{chunk};
            std::uint64_t raw{}, stored{};
            if (!prefix.integer(raw, 4) || !prefix.integer(stored, 4) ||
                raw != group.expanded || stored != group.bytes || sha256(prefix.bytes).digest != group.hash ||
                EVP_DigestUpdate(digest.get(), chunk.data(), chunk.size()) != 1)
                throw std::runtime_error{"native cache rotation integrity"};
            written = end;
            logical_bytes += group.expanded;
            record_count += counts[keep++];
        }
        unseeded_digest.reset();
        groups.resize(keep);
        std::erase_if(records, [keep](const auto& entry) { return entry.record.group >= keep; });
        build_buckets();
        if (!remove_private_file(directory.value, index_name) || !commit(false))
            throw std::runtime_error{"native cache rotation publication"};
    }
    bool commit(bool publish_index = true) {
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
        const std::lock_guard publish{publication_mutex};
        if (invalidated || retiring.load()) {
            ::unlinkat(directory.value, temporary.c_str(), 0);
            return false;
        }
        const bool saved_manifest = write_with_headroom(file.value, manifest) && ::fsync(file.value) == 0 &&
            ::renameat(directory.value, temporary.c_str(), directory.value, commit_name.c_str()) == 0;
        if (!saved_manifest) { ::unlinkat(directory.value, temporary.c_str(), 0); return false; }
        if (::fsync(directory.value) != 0) return false;
        if (publish_index) save_index(hash);
        committed = written; ++commits; last_commit = std::chrono::steady_clock::now();
        return true;
    }
    void run() noexcept {
        unsigned consecutive_misses{};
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
                for (std::size_t item = 0; item < batch.size(); ++item) {
                    const auto record = encode_record(*batch[item].artifact);
                    if (record.empty()) { ++skipped; unsupported.push_back(item); continue; }
                    const auto offset = bytes.size() + 4U;
                    append_u64(bytes, record.size(), 4);
                    append(bytes, record);
                    encoded.push_back({item, offset, record.size()});
                }
                std::vector<std::size_t> accepted;
                bool full = false;
                for (std::size_t first = 0; first < encoded.size();) {
                    const auto begin = encoded[first].offset - 4U;
                    auto last = first + 1U;
                    while (last < encoded.size() &&
                        encoded[last].offset + encoded[last].bytes - begin <= group_target_bytes)
                        ++last;
                    // A large group cannot veto a smaller one later in the batch.
                    // Bisect a non-fitting group before rejecting an individual record.
                    for (;;) {
                        const auto count = encoded[last - 1].offset + encoded[last - 1].bytes - begin;
                        if (count > maximum_group_bytes) throw std::runtime_error{"native cache group bound"};
                        const auto entries = last - first;
                        if (fits_append(1U, entries, count)) {
                            Bytes output(static_cast<std::size_t>(LZ4_compressBound(static_cast<int>(count))));
                            const auto size = LZ4_compress_default(reinterpret_cast<const char*>(bytes.data() + begin),
                                reinterpret_cast<char*>(output.data()), static_cast<int>(count), static_cast<int>(output.size()));
                            if (size <= 0) throw std::runtime_error{"native cache compression"};
                            const auto stored = static_cast<std::size_t>(size);
                            const auto next = written + 8U + stored;
                            if (fits_append(stored, entries, count) &&
                                index_space_available(next, 0)) {
                                const auto payload = std::span{output}.first(stored);
                                Bytes chunk;
                                append_u64(chunk, count, 4);
                                append_u64(chunk, stored, 4);
                                append(chunk, payload);
                                if (!seed_writer()) throw std::runtime_error{"native cache seed"};
                                if (!write_with_headroom(pack.value, chunk, written)) {
                                    if (!low_disk) throw std::runtime_error{"native cache append"};
                                    // Keep earlier complete chunks only if a fresh manifest
                                    // still fits. The previous commit remains authoritative
                                    // on failure, and its index is sufficient for reads.
                                    static_cast<void>(commit(false));
                                    return;
                                }
                                if (EVP_DigestUpdate(digest.get(), chunk.data(), chunk.size()) != 1)
                                    throw std::runtime_error{"native cache append"};
                                const auto id = static_cast<std::uint32_t>(groups.size() + additions.size());
                                additions.push_back({static_cast<std::uint32_t>(written + 8U),
                                    static_cast<std::uint32_t>(stored), static_cast<std::uint32_t>(count), sha256(payload).digest});
                                for (auto i = first; i < last; ++i) {
                                    const auto& entry = encoded[i];
                                    new_records.push_back({JitArtifactKeyHash{}(batch[entry.item].artifact->key),
                                        {id, static_cast<std::uint32_t>(entry.offset - begin),
                                            static_cast<std::uint32_t>(entry.bytes), false}});
                                    accepted.push_back(entry.item);
                                }
                                written = next;
                                logical_bytes += count;
                                bytes_written += chunk.size();
                                record_count += entries;
                                saved += entries;
                                consecutive_misses = 0;
                                full = !can_admit();
                                break;
                            }
                        }
                        if (entries == 1) {
                            // Preserve the small-record opportunity after an
                            // outlier. Bound futile work near a residual tail.
                            ++dropped_oversize;
                            full = !can_admit() ||
                                (++consecutive_misses >= 32U &&
                                    (!fits_append(4096U, 1U, 4096U) ||
                                        !index_space_available(written + 8U + 4096U, 0)));
                            break;
                        }
                        last = first + entries / 2U;
                    }
                    if (full) {
                        dropped_saturated += encoded.size() - last;
                        break;
                    }
                    first = last;
                }
                if (full) {
                    // Publish closure before signing. Readers retain their
                    // immutable startup index throughout the final commit.
                    {
                        const std::lock_guard lock{mutex};
                        writable = false;
                        saturated = true;
                        dropped_saturated += queue.size();
                        queue.clear();
                        pending_keys.clear();
                        queue_bytes = 0;
                    }
                    if (!commit()) throw std::runtime_error{"native cache final commit"};
                    return;
                }
                if (!batch.empty()) {
                    const std::lock_guard lock{mutex};
                    for (const auto& pending : batch) pending_keys.erase(pending.artifact->key);
                    for (const auto item : accepted) produced_keys.insert(batch[item].artifact->key);
                    for (const auto item : unsupported) {
                        if (unsupported_keys.size() < 16384U) unsupported_keys.insert(batch[item].artifact->key);
                    }
                }
                if (written != committed && (written - committed >= commit_interval_bytes ||
                        std::chrono::steady_clock::now() - last_commit >= commit_interval)) {
                    if (!commit()) throw std::runtime_error{"native cache commit"};
                    if (low_disk) return; // Optional replacement index did not fit.
                } else if (written == committed) {
                    last_commit = std::chrono::steady_clock::now();
                }
            }
            static_cast<void>(commit());
        } catch (...) {
            stop_writeback();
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
                const auto requested = quota ? quota : maximum_pack_bytes + maximum_index_bytes;
                lock.unlock();
                if (owner->impl_->namespace_limit > requested && !owner->discard_persistence()) return {};
                return owner;
            }
        }
        // Both commits and their temporary files may coexist during publication.
        const auto total = std::min(quota ? quota : maximum_pack_bytes + maximum_index_bytes,
            maximum_pack_bytes + maximum_index_bytes);
        if (total < minimum_quota_bytes) return {};
        const auto usable = total - 4U * commit_metadata_bytes;
        // RAM pressure bounds expanded groups independently. A smaller LRU
        // must never rotate a valid on-disk prefix on the next launch.
        const auto data = std::min(usable, maximum_pack_bytes);
        const auto resident = resident_budget ? std::clamp(resident_budget / 4U,
            std::size_t{8U * 1024U * 1024U}, std::size_t{32U * 1024U * 1024U}) : 32U * 1024U * 1024U;
        const auto make_pack = [&](bool ui) {
            const auto share = [ui](std::size_t n) { return ui ? n / 3U : n - n / 3U; };
            return std::make_unique<Impl>(path, authenticate, hint,
                Impl::Budget{share(data), share(usable), share(maximum_records),
                    share(maximum_index_bytes), share(maximum_queue_bytes), share(resident)}, total, ui);
        };
        auto result = std::shared_ptr<JitNativeCache>{new JitNativeCache{make_pack(false)}};
        result->interactive_.reset(new JitNativeCache{make_pack(true)});
        config.owners.insert_or_assign(name, result);
        return result;
    } catch (...) {
        std::fprintf(stderr, "[jit-native-cache] disabled=private-storage-or-auth-unavailable\n");
        return {};
    }
}
JitNativeCache::JitNativeCache(std::unique_ptr<Impl> impl) : impl_{std::move(impl)} {}
JitNativeCache::~JitNativeCache() = default;
std::size_t JitNativeCache::indexed_records() const noexcept { return impl_->records.size() + (interactive_ ? interactive_->indexed_records() : 0U); }
std::shared_ptr<const BlockArtifact> JitNativeCache::lookup(const JitArtifactKey& key) noexcept {
    return lookup(key, JitArtifactKeyHash{}(key));
}
std::shared_ptr<const BlockArtifact> JitNativeCache::lookup(const JitArtifactKey& key, std::size_t hash) noexcept {
    try {
        if (interactive_) {
            if (auto hit = interactive_->lookup(key, hash)) return hit;
        }
        const auto bucket = Impl::hash_bucket(hash);
        if (impl_->bucket_offsets[bucket] == impl_->bucket_offsets[bucket + 1]) return {};
        const auto begin = impl_->records.begin() + impl_->bucket_offsets[bucket];
        const auto end = impl_->records.begin() + impl_->bucket_offsets[bucket + 1];
        auto candidate = std::lower_bound(begin, end, hash,
            [](const Impl::IndexedRecord& record, std::size_t value) { return record.hash < value; });
        for (; candidate != end && candidate->hash == hash; ++candidate) {
            const auto& source = candidate->record;
            const auto expanded = impl_->expanded_group(source);
            if (!expanded || source.offset > expanded->size() || source.bytes > expanded->size() - source.offset)
                continue;
            const auto bytes = std::span{*expanded}.subspan(source.offset, source.bytes);
            // decode_record reads its key from this same immutable prefix.
            // A collision must skip the record without marking it rejected.
            if (bytes.size() < sizeof(key) || std::memcmp(bytes.data(), &key, sizeof(key)) != 0) continue;
            auto decoded = decode_record(bytes, true);
            if (decoded) decoded->data.native_template = Dynarmic::A32::DeserializeNativeCodeTemplate(decoded->native);
            if (decoded && decoded->data.native_template &&
                decoded->data.native_template->LocationDescriptor() == key.location_descriptor) {
                auto artifact = std::make_shared<const BlockArtifact>(key, std::move(decoded->data));
                impl_->decoded_hits.fetch_add(1, std::memory_order_relaxed);
                return artifact;
            }
            const std::lock_guard lock{impl_->mutex};
            candidate->record.rejected = true;
            ++impl_->decode_failures;
            return {};
        }
        return {};
    } catch (...) { return {}; }
}
JitNativeCache::GroupStats JitNativeCache::group_stats(bool high_priority) const {
    if (interactive_ && high_priority) return interactive_->group_stats();
    const std::lock_guard lock{impl_->mutex};
    return {impl_->group_inflations, impl_->joined_inflations, impl_->group_bytes,
        impl_->group_peak_bytes, impl_->group_budget, impl_->reserved_bytes, impl_->retiring.load()};
}
JitNativeCache::WriterStats JitNativeCache::writer_stats(bool high_priority) const {
    if (interactive_ && high_priority)
        return interactive_->writer_stats();
    const std::lock_guard lock{impl_->mutex};
    return {impl_->saturated, impl_->queue_bytes, impl_->pending_keys.size(),
        impl_->dropped_saturated.load(), impl_->dropped_busy.load(), impl_->dropped_queue.load(),
        impl_->dropped_oversize.load()};
}
JitNativeCache::Admission JitNativeCache::offer(std::shared_ptr<const BlockArtifact> artifact, bool high_priority) noexcept {
    if (interactive_ && high_priority) {
        return interactive_->offer(std::move(artifact));
    }
    // Closed partitions are read-only. Refused offers never reach the
    // codec, contend with lookup, or inflate the discarded-work counters.
    if (!impl_->writable.load(std::memory_order_acquire) || !artifact ||
        !artifact->data.native_only()) return Admission::Rejected;
    try {
        const auto native_bytes = artifact->data.native_template->MemoryFootprint();
        if (native_bytes > maximum_queue_bytes || artifact->data.code_dependencies.size() > 64 ||
            artifact->data.constant_dependencies.size() > 1024) { ++impl_->dropped_oversize; return Admission::Rejected; }
        const auto charge = native_bytes + sizeof(BlockArtifact) +
            artifact->data.code_dependencies.size() * sizeof(JitCodeDependency) +
            artifact->data.constant_dependencies.size() * sizeof(JitConstantDependency);
        std::unique_lock lock{impl_->mutex, std::try_to_lock};
        if (!lock.owns_lock()) { ++impl_->dropped_busy; return Admission::Busy; }
        if (!impl_->writable || impl_->stopping || impl_->unsupported_keys.contains(artifact->key) ||
            impl_->produced_keys.contains(artifact->key)) return Admission::Rejected;
        if (charge > impl_->queue_limit || impl_->queue_bytes > impl_->queue_limit - charge) {
            // A duplicate is never a pressure drop, even with a full queue.
            if (!impl_->pending_keys.contains(artifact->key)) ++impl_->dropped_queue;
            return Admission::Rejected;
        }
        const auto [pending, inserted] = impl_->pending_keys.insert(artifact->key);
        if (!inserted) return Admission::Rejected;
        try { impl_->queue.emplace_back(std::move(artifact), charge); }
        catch (...) { impl_->pending_keys.erase(pending); throw; }
        impl_->queue_bytes += charge;
        lock.unlock(); impl_->condition.notify_one();
        return Admission::Accepted;
    } catch (...) { ++impl_->dropped_queue; return Admission::Rejected; }
}
void JitNativeCache::cancel_writeback() noexcept {
    if (interactive_) interactive_->cancel_writeback();
    impl_->stop_writeback();
}
bool JitNativeCache::discard_persistence() noexcept {
    const std::lock_guard retirement{impl_->retirement_mutex};
    if (impl_->persistence_discarded) return true;
    if (interactive_ && !interactive_->discard_persistence()) return false;
    {
        const std::lock_guard lock{impl_->mutex};
        impl_->retiring.store(true);
        impl_->writable = false; impl_->stopping = true;
        impl_->queue.clear(); impl_->pending_keys.clear(); impl_->queue_bytes = 0;
    }
    impl_->condition.notify_one();
    if (impl_->worker.joinable()) {
        try {
            impl_->worker.join();
        } catch (const std::system_error&) {
            return false;
        }
    }
    {
        const std::unique_lock readers{impl_->pack_readers};
        if (impl_->pack.value >= 0) ::close(std::exchange(impl_->pack.value, -1));
    }
    const std::lock_guard publish{impl_->publication_mutex};
    const bool removed_pack = remove_private_file(impl_->directory.value, impl_->pack_name);
    if (!removed_pack) return false;
    const bool removed_commit = remove_private_file(impl_->directory.value, impl_->commit_name);
    if (!remove_private_file(impl_->directory.value, impl_->index_name) ||
        !remove_private_file(impl_->directory.value, impl_->index_temp_name)) return false;
    if (!removed_commit || (!impl_->interactive && ::flock(impl_->ownership.value, LOCK_SH | LOCK_NB) != 0)) return false;
    if (impl_->reservation.value >= 0) ::close(std::exchange(impl_->reservation.value, -1));
    impl_->persistence_discarded = true;
    static_cast<void>(::fsync(impl_->directory.value));
    return true;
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
        for (const auto& stem : {name, name + ".ui"}) {
            for (const auto* suffix : {".pack", ".commit", ".pack.idx", ".pack.idx.tmp"})
                if (!remove_private_file(directory.value, stem + suffix)) return {};
        }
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
std::size_t JitNativeCache::indexed_records() const noexcept { return 0; }
JitNativeCache::~JitNativeCache() = default;
std::shared_ptr<const BlockArtifact> JitNativeCache::lookup(const JitArtifactKey&) noexcept { return {}; }
std::shared_ptr<const BlockArtifact> JitNativeCache::lookup(const JitArtifactKey&, std::size_t) noexcept { return {}; }
JitNativeCache::WriterStats JitNativeCache::writer_stats(bool) const { return {}; }
JitNativeCache::GroupStats JitNativeCache::group_stats(bool) const { return {}; }
JitNativeCache::Admission JitNativeCache::offer(std::shared_ptr<const BlockArtifact>, bool) noexcept {
    return Admission::Rejected;
}
void JitNativeCache::cancel_writeback() noexcept {}
bool JitNativeCache::discard_persistence() noexcept { return true; }
std::optional<std::shared_ptr<void>> JitNativeCache::reserve_portable_namespace(const std::filesystem::path&) noexcept {
    return std::shared_ptr<void>{};
}
} // namespace ilemu

#endif
