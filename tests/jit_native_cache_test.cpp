// SPDX-License-Identifier: MPL-2.0
#include "foundation/jit_native_cache.hpp"
#include "foundation/jit_artifact.hpp"
#include "dynarmic/interface/A32/native_code_template.h"
#include <openssl/hmac.h>
#include <cassert>
#include <atomic>
#include <semaphore>
#include <chrono>
#include <cstring>
#include <fstream>
#include <random>
#include <thread>
#include <unistd.h>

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
        auto cache = JitNativeCache::open("fixture", exact + 3 * 50000);
        assert(cache && !cache->writer_stats().saturated);
        // Block the writer on a separate outlier so both siblings are in
        // the same follow-up batch, even on a heavily loaded test host.
        Dynarmic::A32::pause_codec = true;
        assert(admit(cache, artifact(205, 60000)));
        assert(Dynarmic::A32::encoding.try_acquire_for(std::chrono::seconds{5}));
        assert(admit(cache, artifact(203, 85000)));
        assert(admit(cache, artifact(204, 20000)));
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
    configure_jit_native_cache({}, nullptr);
    fs::remove_all(path);
}
