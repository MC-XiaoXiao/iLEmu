// SPDX-License-Identifier: MPL-2.0
#include "foundation/jit_native_cache.hpp"
#include "foundation/jit_artifact.hpp"
#include "dynarmic/interface/A32/native_code_template.h"
#include <openssl/hmac.h>
#include <lz4.h>
#include <cstdio>
#include <cassert>
#include <atomic>
#include <semaphore>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <fstream>
#include <random>
#include <thread>
#include <sys/mman.h>
#include <sys/statvfs.h>
#include <unistd.h>

// Pause the cold read until every other lane has joined its flight.
enum class ReadFailure { None, Io, Checksum, Decompression };
static std::atomic<ReadFailure> failure_mode{};
static std::atomic_bool pause_read{}, pause_expansion{}, pin_readers{};
static std::binary_semaphore expanding{0}, resume_expansion{0};
static std::counting_semaphore<64> pinned{0}, unpin{0};
extern "C" int __real_LZ4_decompress_safe(const char*, char*, int, int);
extern "C" int __wrap_LZ4_decompress_safe(const char* input, char* output, int bytes, int size)
{
    if (failure_mode == ReadFailure::Decompression) return -1;
    const auto result = __real_LZ4_decompress_safe(input, output, bytes, size);
    if (pause_expansion.exchange(false)) {
        expanding.release();
        resume_expansion.acquire();
    }
    return result;
}
static std::binary_semaphore reading{0}, resume_read{0};
extern "C" ssize_t __real_pread(int, void*, std::size_t, off_t);
extern "C" ssize_t __wrap_pread(int fd, void* destination, std::size_t size, off_t offset)
{
    if (pause_read.exchange(false)) {
        reading.release();
        resume_read.acquire();
        if (failure_mode == ReadFailure::Io) {
            errno = EIO;
            return -1;
        }
        if (failure_mode == ReadFailure::Checksum) {
            const auto count = __real_pread(fd, destination, size, offset);
            assert(count > 0);
            static_cast<unsigned char*>(destination)[0] ^= 1U;
            return count;
        }
    }
    return __real_pread(fd, destination, size, offset);
}

// Simulate changes between individual writes without filling the host disk.
// Byte-sized fragments allow testing exact manifest and index boundaries.
static std::atomic<std::uint64_t> available_bytes{UINT64_MAX};
extern "C" int __real_fstatvfs(int, struct statvfs*);
extern "C" int __wrap_fstatvfs(int fd, struct statvfs* space)
{
    const auto available = available_bytes.load();
    if (available == UINT64_MAX) return __real_fstatvfs(fd, space);
    space->f_frsize = 1;
    space->f_bavail = static_cast<fsblkcnt_t>(available);
    return 0;
}

namespace Dynarmic::A32 {
std::atomic<unsigned> footprint_calls{};
std::atomic<bool> pause_codec{};
std::binary_semaphore encoding{0}, resume_encoding{0};
struct TestTemplate final : NativeCodeTemplate {
    std::uint64_t location;
    std::size_t bytes;
    TestTemplate(std::uint64_t address, std::size_t size) : location(address), bytes(size) {}
    std::uint64_t LocationDescriptor() const noexcept override { return location; }
    std::size_t CodeSize() const noexcept override { return bytes; }
    std::size_t MemoryFootprint() const noexcept override { ++footprint_calls; return bytes; }
};

std::vector<std::uint8_t> NativeCodeTemplateCacheIdentity() noexcept { return {1}; }

std::vector<std::uint8_t> SerializeNativeCodeTemplate(const NativeCodeTemplate& source) noexcept
{
    if (pause_codec.exchange(false)) {
        encoding.release();
        resume_encoding.acquire();
    }
    std::vector<std::uint8_t> bytes(source.CodeSize());
    const auto location = source.LocationDescriptor();
    std::mt19937 random(static_cast<unsigned>(location));
    for (auto& byte : bytes) byte = static_cast<std::uint8_t>(random());
    std::memcpy(bytes.data(), &location, sizeof(location));
    return bytes;
}

std::shared_ptr<const NativeCodeTemplate> DeserializeNativeCodeTemplate(
    std::span<const std::uint8_t> bytes) noexcept
{
    if (pin_readers) {
        pinned.release();
        unpin.acquire();
    }
    std::uint64_t location{};
    if (bytes.size() < sizeof(location)) return {};
    std::memcpy(&location, bytes.data(), sizeof(location));
    return std::make_shared<TestTemplate>(location, bytes.size());
}
} // namespace Dynarmic::A32

namespace {
using namespace ilemu;
using Tag = std::array<std::byte, 32>;
std::optional<Tag> authenticate(std::span<const std::byte> input)
{
    Tag tag{};
    unsigned length{};
    if (!HMAC(EVP_sha256(), "test", 4, reinterpret_cast<const unsigned char*>(input.data()),
            input.size(), reinterpret_cast<unsigned char*>(tag.data()), &length) ||
        length != tag.size()) return {};
    return tag;
}
JitArtifactKey key(unsigned id)
{
    JitArtifactKey k;
    k.content_identity.digest[0] = k.layout_identity.digest[0] = std::byte{1};
    k.location_descriptor = k.guest_pc = id * 4;
    k.host_isa = JitHostIsa::Arm64;
    return k;
}
auto artifact(unsigned id, std::size_t size)
{
    JitArtifactData data;
    data.implicit_native_page_dependency = true;
    data.native_template = std::make_shared<Dynarmic::A32::TestTemplate>(
        key(id).location_descriptor, size);
    return std::make_shared<const BlockArtifact>(BlockArtifact{key(id), std::move(data)});
}

// Inspect both real partitions without filling a large pack. Capture the same
// startup diagnostics used on device, including the independent LRU budget.
void check_budgets(std::size_t requested, std::size_t resident,
    std::size_t data, std::size_t disk, std::size_t groups)
{
    // The two diagnostic lines should not depend on the host's /tmp quota.
    auto* log = ::fdopen(::memfd_create("jit-cache-log", MFD_CLOEXEC), "w+");
    assert(log);
    const auto saved = ::dup(STDERR_FILENO);
    assert(saved >= 0 && ::dup2(::fileno(log), STDERR_FILENO) >= 0);
    auto cache = JitNativeCache::open("fixture", requested, resident);
    assert(std::fflush(stderr) == 0);
    assert(::dup2(saved, STDERR_FILENO) >= 0 && ::close(saved) == 0);
    assert(cache && cache->indexed_records() == 0);
    std::rewind(log);
    for (bool ui : {false, true}) {
        char buffer[1024];
        assert(std::fgets(buffer, sizeof(buffer), log));
        const std::string line{buffer};
        const auto check = [&](const char* field, std::size_t total) {
            const auto part = ui ? total / 3U : total - total / 3U;
            assert(line.find(field + std::to_string(part) + " ") != std::string::npos);
        };
        check(" quota-bytes=", data);
        check(" disk-limit=", disk);
        check(" group-budget=", groups);
        assert(line.find(" write-reason=ok groups=0 serialized-index-bytes=40 ") != std::string::npos);
        assert(line.find(" free-disk-bytes=") != std::string::npos);
    }
    assert(std::fclose(log) == 0);
}

// Repack four writer-generated records into one legacy 128 KiB group and
// sign it with the fixture key. The reader must rebuild its missing sidecar.
void legacy_group(const std::filesystem::path& pack, std::size_t header)
{
    constexpr int group_size = 128 * 1024;
    std::vector<char> logical(group_size);
    std::ifstream input(pack, std::ios::binary);
    input.seekg(static_cast<std::streamoff>(header));
    for (unsigned i = 0; i < 4; ++i) {
        std::uint32_t raw{}, stored{};
        input.read(reinterpret_cast<char*>(&raw), sizeof(raw));
        input.read(reinterpret_cast<char*>(&stored), sizeof(stored));
        assert(input && raw == group_size / 4 && stored <= 2 * raw);
        std::vector<char> compressed(stored);
        input.read(compressed.data(), stored);
        assert(input && LZ4_decompress_safe(compressed.data(), logical.data() + i * raw,
            static_cast<int>(stored), static_cast<int>(raw)) == static_cast<int>(raw));
    }
    input.close();
    std::vector<char> compressed(static_cast<std::size_t>(LZ4_compressBound(group_size)));
    const int stored = LZ4_compress_default(logical.data(), compressed.data(),
        group_size, static_cast<int>(compressed.size()));
    assert(stored > 0);
    std::filesystem::resize_file(pack, header);
    {
        std::ofstream out(pack, std::ios::app | std::ios::binary);
        out.write(reinterpret_cast<const char*>(&group_size), 4);
        out.write(reinterpret_cast<const char*>(&stored), 4);
        out.write(compressed.data(), stored);
        assert(out);
    }
    const auto digest = sha256_file(pack).value();
    const std::uint64_t length = std::filesystem::file_size(pack);
    const std::string hint = "fixture";
    const auto id = sha256(std::as_bytes(std::span{hint}));
    std::string message = "iLEmu/native-jit-cache/commit/v1";
    message.append(reinterpret_cast<const char*>(id.digest.data()), id.digest.size());
    message.append(reinterpret_cast<const char*>(&length), sizeof(length));
    message.append(reinterpret_cast<const char*>(digest.digest.data()), digest.digest.size());
    const auto tag = authenticate(std::as_bytes(std::span{message})).value();
    auto manifest = pack;
    std::ofstream commit(manifest.replace_extension(".commit"), std::ios::binary);
    commit.write("ILNCM001", 8);
    commit.write(reinterpret_cast<const char*>(&length), sizeof(length));
    commit.write(reinterpret_cast<const char*>(digest.digest.data()), digest.digest.size());
    commit.write(reinterpret_cast<const char*>(tag.data()), tag.size());
    assert(commit);
    assert(std::filesystem::remove(pack.string() + ".idx"));
}
}

int main()
{
    using namespace ilemu;
    namespace fs = std::filesystem;
    // Keep test storage on the build filesystem rather than /tmp (which may be
    // a constrained tmpfs or have host-specific permissions).
    auto name = (fs::current_path() / "ilemu-native-XXXXXX").string();
    assert(::mkdtemp(name.data()));
    const fs::path path{name};
    configure_jit_native_cache(path, authenticate);
    constexpr std::size_t mib = 1024U * 1024U;
    constexpr auto quota = mib;
    const auto open = [&] {
        auto cache = JitNativeCache::open("fixture", quota);
        assert(cache);
        return cache;
    };
    // Retry only writer contention. A quota or policy rejection must never
    // turn a missing fixture into an apparent persistence failure.
    const auto admit = [](const auto& cache, const auto& block, bool interactive = true) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        for (;;) {
            const auto result = cache->offer(block, interactive);
            if (result != JitNativeCache::Admission::Busy)
                return result == JitNativeCache::Admission::Accepted;
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
    };
    const auto wait_for_saturation = [](const auto& cache) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (!cache->writer_stats().saturated) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
    };
    const auto check_size = [&] {
        std::uintmax_t size = 0;
        for (const auto& entry : fs::directory_iterator(path))
            size += entry.file_size();
        assert(size <= mib);
    };
    constexpr auto metadata = 4 * JitNativeCache::commit_metadata_bytes;
    check_budgets(256 * mib, 16 * mib, 256 * mib - metadata, 256 * mib - metadata, 8 * mib);
    check_budgets(SIZE_MAX, 0, 256 * mib, 288 * mib - metadata, 32 * mib);
    check_budgets(quota, 64 * mib, quota - metadata, quota - metadata, 16 * mib);
    fs::path background;
    std::size_t header{};
    constexpr std::size_t record_overhead = sizeof(JitArtifactKey) + 28;
    {
        auto cache = open();
        for (const auto& entry : fs::directory_iterator(path))
            if (entry.path().extension() == ".pack" && !entry.path().string().ends_with(".ui.pack"))
                background = entry.path();
        header = fs::file_size(background);
        for (unsigned id = 1; id <= 4; ++id)
            assert(admit(cache, artifact(id, 32 * 1024 - record_overhead), false));
    }
    legacy_group(background, header);
    const auto legacy_end = fs::file_size(background);
    {
        auto cache = open();
        for (unsigned id = 1; id <= 4; ++id) assert(cache->lookup(key(id)));
        // Force a single batch containing four half-groups after an outlier.
        Dynarmic::A32::pause_codec = true;
        assert(admit(cache, artifact(5, 64 * 1024 - record_overhead), false));
        assert(Dynarmic::A32::encoding.try_acquire_for(std::chrono::seconds{5}));
        for (unsigned id = 6; id <= 9; ++id)
            assert(admit(cache, artifact(id, 16 * 1024 - record_overhead), false));
        Dynarmic::A32::resume_encoding.release();
    }
    {
        std::ifstream in(background, std::ios::binary);
        in.seekg(static_cast<std::streamoff>(legacy_end));
        for (auto kib : {64U, 32U, 32U}) {
            std::uint32_t raw{}, stored{};
            in.read(reinterpret_cast<char*>(&raw), 4);
            in.read(reinterpret_cast<char*>(&stored), 4);
            assert(in && raw == kib * 1024 && stored > 0);
            in.seekg(stored, std::ios::cur);
        }
        assert(in.peek() == std::char_traits<char>::eof());
    }
    for (bool rebuild : {false, true}) {
        if (rebuild) assert(fs::remove(background.string() + ".idx"));
        auto cache = open();
        assert(cache->indexed_records() == 9);
        for (unsigned id = 1; id <= 9; ++id) assert(cache->lookup(key(id)));
        if (rebuild) assert(cache->discard_persistence());
    }
    {
        // The background namespace uses exactly the legacy format. Create
        // a committed prefix too large for the new partition and no UI data.
        auto legacy = JitNativeCache::open("fixture", 2 * mib);
        assert(legacy);
        for (unsigned i = 1; i <= 10; ++i)
            assert(admit(legacy, artifact(i, 99000), false));
    }
    for (const auto& entry : fs::directory_iterator(path))
        if (entry.path().filename().string().find(".ui.") != std::string::npos)
            fs::remove(entry.path());
    {
        auto cache = open();
        assert(cache->lookup(key(1)));
        assert(!cache->lookup(key(100)));
        // Exercise group splitting and quota isolation in both directions.
        for (unsigned i = 20; i < 60; ++i)
            if (!admit(cache, artifact(i, 49000), false)) break;
        assert(admit(cache, artifact(99, 400000)));
        assert(admit(cache, artifact(100, 40000)));
        assert(!admit(cache, artifact(100, 40000))); // Pending or already produced.
    }
    check_size();
    {
        auto cache = open();
        assert(cache->lookup(key(100)) && !cache->lookup(key(99)));
        assert(cache->lookup(key(1)));
        std::vector<std::jthread> readers;
        for (unsigned i = 0; i < 4; ++i)
            readers.emplace_back([cache] {
                for (unsigned n = 0; n < 100; ++n)
                    assert(cache->lookup(key(100)) && cache->lookup(key(1)));
            });
        for (unsigned i = 101; i < 130; ++i)
            if (!admit(cache, artifact(i, 48000))) break;
    }
    check_size();
    {
        // If a process was interrupted after appending, the authenticated
        // prefix remains authoritative. Never consume the uncommitted tail.
        for (const auto& entry : fs::directory_iterator(path))
            if (entry.path().string().ends_with(".ui.pack"))
                std::ofstream(entry.path(), std::ios::app | std::ios::binary) << "uncommitted";
        auto cache = open();
        assert(cache->lookup(key(100)));
        assert(!cache->lookup(key(129)));
        check_size();
    }
    bool damaged = false;
    for (const auto& entry : fs::directory_iterator(path)) {
        if (!entry.path().string().ends_with(".ui.commit")) continue;
        std::fstream stream(entry.path(), std::ios::binary | std::ios::in | std::ios::out);
        stream.seekg(-1, std::ios::end);
        const auto byte = stream.get();
        stream.seekp(-1, std::ios::end);
        stream.put(static_cast<char>(byte ^ 1));
        assert(stream);
        damaged = true;
    }
    assert(damaged);
    {
        auto cache = open();
        assert(!cache->lookup(key(100)) && cache->lookup(key(1)));
        assert(cache->discard_persistence());
    }
    for (const auto& entry : fs::directory_iterator(path))
        assert(entry.path().extension() == ".lock");
    // Calibrate with the actual codec, independent of LZ4 version and ABI.
    const auto ui_size = [&]() -> std::size_t {
        for (const auto& entry : fs::directory_iterator(path))
            if (entry.path().string().ends_with(".ui.pack"))
                return entry.file_size();
        throw std::runtime_error{"missing interactive pack"};
    };
    const auto seed = artifact(200, 220000);
    {
        auto cache = open();
        assert(admit(cache, seed));
    }
    const auto pack = ui_size();
    constexpr std::size_t single_index = 40 + 44 + 20;
    const auto exact = 3 * (pack + single_index) + 4 * JitNativeCache::commit_metadata_bytes;
    assert(pack * 100 > (pack + single_index) * 99);
    {
        auto cache = open();
        assert(cache->lookup(key(200)));
        assert(cache->discard_persistence());
    }
    {
        // Pause one in-flight record to guarantee there is queued work at
        // saturation, without relying on scheduling or a codec speed race.
        auto cache = JitNativeCache::open("fixture", exact);
        assert(cache && !cache->writer_stats().saturated);
        Dynarmic::A32::pause_codec = true;
        assert(admit(cache, seed));
        assert(Dynarmic::A32::encoding.try_acquire_for(std::chrono::seconds{5}));
        assert(admit(cache, artifact(201, 2048)));
        assert(cache->writer_stats().queued_bytes > 0);
        Dynarmic::A32::resume_encoding.release();
        wait_for_saturation(cache);
        const auto stats = cache->writer_stats();
        assert(!stats.queued_bytes && !stats.pending_keys && stats.dropped_saturated == 1);
        assert(!cache->writer_stats(false).saturated);
        const auto calls = Dynarmic::A32::footprint_calls.load();
        for (unsigned i = 0; i < 1000; ++i)
            assert(cache->offer(seed) == JitNativeCache::Admission::Rejected);
        assert(Dynarmic::A32::footprint_calls == calls);
    }
    for (unsigned i = 0; i < 4; ++i) {
        auto cache = JitNativeCache::open("fixture", exact);
        assert(cache && cache->indexed_records() == 1 && ui_size() == pack);
        assert(cache->writer_stats().saturated && cache->lookup(key(200)));
        assert(!cache->lookup(key(201)) && !admit(cache, artifact(202, 1024)));
    }
    {
        // Close a residual tail while an authenticated startup index is live.
        auto cache = JitNativeCache::open("fixture", exact + 3 * 2048);
        assert(cache && !cache->writer_stats().saturated);
        for (unsigned i = 0; i < 32; ++i)
            assert(admit(cache, artifact(300 + i, 4096)));
        wait_for_saturation(cache);
        assert(cache->writer_stats().dropped_oversize == 32);
        assert(cache->lookup(key(200)) && !cache->lookup(key(300)));
    }
    {
        // With space for a small record, the first oversized singleton in a
        // split group must not veto its smaller sibling or the existing hit.
        constexpr std::size_t larger = 21000, smaller = 8000, remaining = 14000;
        static_assert(larger + smaller + 2 * record_overhead <= 32 * 1024);
        auto cache = JitNativeCache::open("fixture", exact + 3 * remaining);
        assert(cache && !cache->writer_stats().saturated);
        // Block the writer on a separate outlier so both siblings are in
        // the same follow-up batch, even on a heavily loaded test host.
        Dynarmic::A32::pause_codec = true;
        assert(admit(cache, artifact(205, 60000)));
        assert(Dynarmic::A32::encoding.try_acquire_for(std::chrono::seconds{5}));
        assert(admit(cache, artifact(203, larger)));
        assert(admit(cache, artifact(204, smaller)));
        Dynarmic::A32::resume_encoding.release();
        assert(cache->lookup(key(200)));
    }
    for (unsigned i = 0; i < 3; ++i) {
        const auto current = ui_size();
        const auto tight = 3 * (current + 40 + 2 * (44 + 20)) +
            4 * JitNativeCache::commit_metadata_bytes;
        auto cache = JitNativeCache::open("fixture", tight);
        assert(cache && cache->indexed_records() == 2 && ui_size() == current);
        assert(cache->writer_stats().saturated && !cache->lookup(key(203)));
        assert(cache->lookup(key(200)) && cache->lookup(key(204)));
    }
    // Drop below the headroom needed for the next chunk while the codec is
    // paused. A previous complete chunk can be published only if its manifest
    // fits. Neither closure may discard the original authenticated hits.
    constexpr std::uint64_t floor = 128 * mib;
    constexpr auto manifest = JitNativeCache::commit_metadata_bytes;
    const auto wait_for_drain = [](const auto& cache, bool interactive = true) {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (cache->writer_stats(interactive).pending_keys) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
    };
    for (bool fits : {false, true}) {
        {
            auto cache = open();
            assert(cache->lookup(key(200)));
            assert(admit(cache, artifact(400, 1024)));
            wait_for_drain(cache);
            const auto appended = ui_size();
            Dynarmic::A32::pause_codec = true;
            assert(admit(cache, artifact(401, 16000)));
            assert(Dynarmic::A32::encoding.try_acquire_for(std::chrono::seconds{5}));
            assert(admit(cache, artifact(402, 1024)));
            available_bytes = floor + manifest - (fits ? 0U : 1U);
            Dynarmic::A32::resume_encoding.release();
            wait_for_drain(cache);
            const auto stats = cache->writer_stats();
            assert(!stats.saturated && !stats.queued_bytes && !stats.dropped_saturated);
            assert(!admit(cache, artifact(403, 1024)));
            assert(ui_size() == appended && cache->lookup(key(204)));
        }
        available_bytes = floor;
        {
            auto cache = open();
            assert(cache->lookup(key(200)) && cache->lookup(key(204)));
            assert(static_cast<bool>(cache->lookup(key(400))) == fits);
            assert(!cache->lookup(key(401)) && !cache->lookup(key(402)));
            assert(!admit(cache, artifact(404, 1024)));
        }
        available_bytes = UINT64_MAX;
    }

    // A replacement sidecar needs more space than the manifest. Leave the
    // old sidecar untouched and rebuild it from the verified pack on reopen.
    {
        auto cache = open();
        const auto index = background.parent_path() / (background.stem().string() + ".ui.pack.idx");
        const auto old_index = sha256_file(index).value();
        assert(admit(cache, artifact(405, 1024)));
        wait_for_drain(cache);
        available_bytes = floor + manifest;
        cache.reset();
        assert(sha256_file(index) == old_index);
        auto readonly = open();
        assert(readonly->lookup(key(405)) && readonly->lookup(key(400)));
        assert(!fs::exists(index) && !admit(readonly, artifact(406, 1024)));
        readonly.reset();
        available_bytes = UINT64_MAX;
        auto restored = open();
        assert(restored->lookup(key(405)) && fs::exists(index));
        assert(sha256_file(index) != old_index);
    }
    {
        // Each record occupies its own group. The scan is over twice the
        // smallest background partition and uses the normal writer format.
        auto cache = JitNativeCache::open("scan", 32 * mib, 16 * mib);
        assert(cache);
        for (unsigned id = 1; id <= 96; ++id) {
            if (id % 16 == 0) wait_for_drain(cache, false);
            const auto kib = id == 96 ? 256U : 128U;
            assert(admit(cache, artifact(id, kib * 1024 - record_overhead), false));
        }
    }
    {
        auto cache = JitNativeCache::open("scan", 32 * mib, 16 * mib);
        assert(cache && cache->indexed_records() == 96);
        const auto simultaneous = [&](unsigned id, ReadFailure failure) {
            const auto before = cache->group_stats();
            constexpr unsigned lanes = 12;
            pause_read = true;
            failure_mode = failure;
            std::vector<std::jthread> threads;
            for (unsigned lane = 0; lane < lanes; ++lane)
                threads.emplace_back([cache, id, failure] {
                    const auto hit = cache->lookup(key(id));
                    if (failure != ReadFailure::None) assert(!hit);
                    else assert(hit && hit->key == key(id) &&
                        hit->data.native_template->LocationDescriptor() == key(id).location_descriptor);
                });
            assert(reading.try_acquire_for(std::chrono::seconds{5}));
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
            while (cache->group_stats().joined - before.joined != lanes - 1) {
                assert(std::chrono::steady_clock::now() < deadline);
                std::this_thread::yield();
            }
            resume_read.release();
            threads.clear();
            failure_mode = ReadFailure::None;
            const auto after = cache->group_stats();
            assert(after.inflations == before.inflations + (failure == ReadFailure::None ? 1U : 0U));
            assert(!after.reserved_bytes && after.peak_bytes <= after.budget);
        };
        simultaneous(1, ReadFailure::Io);
        simultaneous(1, ReadFailure::None); // A transient error allows a retry.
        simultaneous(2, ReadFailure::Decompression);
        simultaneous(2, ReadFailure::None);
        for (unsigned pass = 0; pass < 8; ++pass)
            for (unsigned id = 1; id <= 4; ++id) assert(cache->lookup(key(id)));
        for (unsigned id = 5; id <= 96; ++id) assert(cache->lookup(key(id)));
        const auto scanned = cache->group_stats();
        assert(scanned.inflations == 96 && scanned.budget == 8 * mib - 8 * mib / 3);
        assert(scanned.resident_bytes <= scanned.peak_bytes && scanned.peak_bytes <= scanned.budget);
        for (unsigned id = 1; id <= 4; ++id) assert(cache->lookup(key(id)));
        assert(cache->group_stats().inflations == scanned.inflations);
        assert(cache->lookup(key(5))); // Probation was actually evicted.
        assert(cache->group_stats().inflations == scanned.inflations + 1);
        std::vector<std::jthread> readers;
        for (unsigned lane = 0; lane < 6; ++lane)
            readers.emplace_back([cache, lane] {
                for (unsigned n = 0; n < 200; ++n) {
                    assert(cache->lookup(key(1 + (n * 13 + lane) % 96)));
                    assert(cache->lookup(key(1)));
                }
            });
        readers.clear();
        assert(cache->group_stats().peak_bytes <= scanned.budget);
        // Quarantine invalidates the pack manifest. Run on an independent
        // fixture so the remaining tests still use authenticated cold reads.
        cache.reset();
        cache = JitNativeCache::open("corrupt", 32 * mib, 16 * mib);
        assert(cache && admit(cache, artifact(1, 16384), false));
        cache.reset();
        cache = JitNativeCache::open("corrupt", 32 * mib, 16 * mib);
        assert(cache && cache->indexed_records() == 1);
        simultaneous(1, ReadFailure::Checksum);
        assert(!cache->lookup(key(1)));
    }
    {
        // Pin every resident buffer at the real record decoding boundary.
        // When all victims are pinned, a cold miss must decline admission.
        auto cache = JitNativeCache::open("scan", 32 * mib, 16 * mib);
        assert(cache);
        const auto groups = static_cast<unsigned>(cache->group_stats().budget / (128 * 1024));
        assert(groups && groups < 64);
        pin_readers = true;
        std::vector<std::jthread> readers;
        for (unsigned id = 1; id < groups; ++id)
            readers.emplace_back([cache, id] { assert(cache->lookup(key(id))); });
        for (unsigned i = 1; i < groups; ++i)
            assert(pinned.try_acquire_for(std::chrono::seconds{5}));
        pin_readers = false;
        assert(cache->lookup(key(groups)));
        const auto full = cache->group_stats();
        assert(full.resident_bytes == groups * 128U * 1024U);
        // One unpinned 128 KiB group cannot make room for a 256 KiB
        // expansion. Declining it must preserve the smaller resident hit.
        assert(!cache->lookup(key(96)));
        assert(cache->group_stats().resident_bytes == full.resident_bytes);
        pin_readers = true;
        readers.emplace_back([cache, groups] { assert(cache->lookup(key(groups))); });
        assert(pinned.try_acquire_for(std::chrono::seconds{5}));
        pin_readers = false;
        assert(cache->group_stats().inflations == full.inflations);
        assert(!cache->lookup(key(groups + 1)));
        assert(cache->group_stats().resident_bytes == full.resident_bytes);
        unpin.release(groups);
        readers.clear();
        assert(cache->lookup(key(groups + 1)));
        assert(cache->group_stats().peak_bytes <= full.budget);
    }
    {
        // Stop one leader under the descriptor's shared lock and another
        // after decompression while it still owns an expansion reservation.
        auto cache = JitNativeCache::open("scan", 32 * mib, 16 * mib);
        assert(cache && cache->lookup(key(1)));
        pause_read = true;
        std::jthread reader([cache] { assert(!cache->lookup(key(2))); });
        assert(reading.try_acquire_for(std::chrono::seconds{5}));
        assert(cache->lookup(key(1)) && cache->lookup(key(3)));
        const auto before = cache->group_stats();
        pause_expansion = true;
        std::jthread leader([cache] { assert(!cache->lookup(key(4))); });
        assert(expanding.try_acquire_for(std::chrono::seconds{5}));
        assert(cache->group_stats().reserved_bytes == 128 * 1024);
        std::jthread joiner([cache] { assert(!cache->lookup(key(4))); });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
        while (cache->group_stats().joined == before.joined) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        std::atomic_bool retired{};
        std::jthread retire([cache, &retired] {
            assert(cache->discard_persistence());
            retired = true;
        });
        while (!cache->group_stats().retiring) {
            assert(std::chrono::steady_clock::now() < deadline);
            std::this_thread::yield();
        }
        assert(!retired && cache->lookup(key(1)) && !cache->lookup(key(5)));
        resume_read.release();
        retire.join();
        reader.join();
        assert(retired && cache->group_stats().reserved_bytes == 128 * 1024);
        resume_expansion.release();
        leader.join();
        joiner.join();
        const auto after = cache->group_stats();
        assert(!after.reserved_bytes && after.inflations == before.inflations &&
            after.resident_bytes == before.resident_bytes);
        assert(cache->lookup(key(1)) && !cache->lookup(key(2)) && !cache->lookup(key(4)));
    }
    configure_jit_native_cache({}, nullptr);
    fs::remove_all(path);
}
