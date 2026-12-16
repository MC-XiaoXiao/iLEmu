// SPDX-License-Identifier: MPL-2.0
#include "foundation/address_space.hpp"
#include "foundation/cpu.hpp"
#include "foundation/dyld_shared_cache.hpp"
#include "foundation/output.hpp"
#include "foundation/userland_hle.hpp"

#include <cassert>
#include <cstring>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace {
using namespace ilemu;
constexpr std::uint32_t page = AddressSpace::page_size;
constexpr std::uint32_t preferred = page * 2;
constexpr auto architecture = ArmArchitectureVersion::Armv7;

// Synthetic single-member generation. Use the real Mach-O, plan, patch and
// dispatch code, without requiring a firmware image or a device installation.
DyldSharedCache fixture(std::uint32_t entry, std::uint32_t instruction = 0,
    std::string_view symbol = "_run")
{
    DyldSharedCache cache;
    auto bytes = std::make_shared<std::vector<std::byte>>(page);
    const auto words = [&](std::size_t offset, std::initializer_list<std::uint32_t> values) {
        std::memcpy(bytes->data() + offset, values.begin(), values.size() * sizeof(std::uint32_t));
    };
    constexpr std::uint32_t header = 28, segment = 56, symtab = 24;
    constexpr auto symbols = header + segment + symtab;
    constexpr auto strings = symbols + 2 * 12;
    constexpr char names[] = "\0_run\0_value";
    assert(symbol.size() == 4);
    words(0, { 0xfeedface, 12, 0, 6, 2, segment + symtab, 0 });
    words(header, { 1, segment, 0, 0, 0, 0, preferred, page, 0, page, 7, 5, 0, 0 });
    words(header + segment, { 2, symtab, symbols, 2, strings, sizeof(names) });
    words(symbols, { 1, 0x10f, preferred + entry, 6, 0x10f, preferred + page / 2 });
    std::memcpy(bytes->data() + strings, names, sizeof(names));
    std::memcpy(bytes->data() + strings + 1, symbol.data(), symbol.size());
    words(entry, { instruction });
    auto& member = cache.files_.emplace_back();
    member.path = "synthetic-member";
    member.file_size = page;
    member.file_generation = GuestFileGeneration { .file_size = page };
    member.immutable_snapshot = bytes;
    member.content_identity = cache.generation_identity_ = sha256(*bytes);
    auto& mapping = member.mappings.emplace_back();
    mapping.address = preferred;
    mapping.size = page;
    auto& image = cache.images_.emplace_back();
    image.path = "/fixture";
    image.unslid_load_address = preferred;
    image.executable_ranges.push_back(mapping);
    cache.image_range_index_.resize(1);
    cache.image_range_index_[0].push_back({ 0, page, page, 0, 0 });
    return cache;
}

struct Client {
    std::unique_ptr<AddressSpace> memory = std::make_unique<AddressSpace>();
    CpuCluster cpus { 1, *memory };
    UserlandHleRegistry registry;
    unsigned invocations{};

    explicit Client(Output& output, std::string symbol = "_run")
        : registry { *memory, output }
    {
        registry.register_function("/fixture", std::move(symbol),
            [this](UserlandHleCall& call) { call.set_return(++invocations); });
        registry.register_guest_data_symbol("/fixture", "_value");
    }

    auto install(const DyldSharedCache& cache, std::uint32_t base, std::uint32_t entry,
        std::string_view symbol = "_run")
    {
        assert(memory->map(base, page, MemoryPermission::Read | MemoryPermission::Write |
            MemoryPermission::Execute));
        const auto& file = cache.files_.front();
        assert(memory->copy_in(base, *file.immutable_snapshot));
        const auto slice = cache.installation_images(0, 0, page);
        assert(slice->size() == 1 && slice == cache.installation_images(0, 0, page));
        const auto& image = slice->front();
        const auto known = registry.symbol_address("_value").has_value();
        assert(registry.resolve_mapped_shared_cache_data_symbols(file.path, base, page, 0) ==
            (known ? 0U : 1U));
        assert(registry.symbol_address("_value") == base + page / 2);
        auto& cpu = cpus.cpu(0);
        const auto process = static_cast<std::uint32_t>(::getpid());
        assert(registry.install_mapped_shared_cache_image(cpu, process, image.path,
            file.path, image.header_offset, base, page, 0, file.content_identity, architecture,
            {}, 0, image.index) == 1);
        assert(registry.image_loaded(image.path));
        assert(registry.symbol_address(symbol) == base + entry);
        assert(registry.installed_calls_.size() == 1);
        const auto& call = registry.installed_calls_.at(base + entry);
        assert(call.symbol == symbol && call.original.size() == sizeof(std::uint32_t));
        assert(std::memcmp(call.original.data(), file.immutable_snapshot->data() + entry,
            call.original.size()) == 0);
        const auto svc = userland_hle_svc_namespace | call.id;
        assert(memory->read32(base + entry) == (0xef000000U | svc));
        cpu.registers()[15] = base + entry + sizeof(std::uint32_t);
        assert(registry.dispatch(cpu, process, svc));
        assert(cpu.registers()[0] == invocations && invocations > 0);
        return memory->read_bytes(base, page).value();
    }
};

void check_fork_ordinals(Output& output, std::uint32_t entry)
{
    auto cache = fixture(entry);
    Client parent(output), child(output, "_alt");
    const auto unused = [](UserlandHleCall&) { assert(false); };
    parent.registry.register_function("/fixture", "_alt", unused);
    child.registry.register_function("/fixture", "_run", unused);
    parent.registry.prepare_shared_cache_plan(cache, architecture);
    parent.install(cache, preferred, entry);
    const auto& file = cache.files_.front();
    const auto& parsed = parent.registry.cached_image("/fixture", file.path, 0,
        file.content_identity, architecture, cache.parse_image(0, architecture));
    assert(!parsed.mapped_symbols.empty());

    // Equal ordinals retain the parent's patch, but dispatch the child's handler.
    Client compatible(output);
    compatible.registry.register_function("/fixture", "_alt", unused);
    compatible.registry.inherit_mappings(parent.registry);
    assert(compatible.registry.parsed_image_cache_.size() == 1);
    assert(compatible.registry.prepared_cache_ == parent.registry.prepared_cache_);
    auto& cpu = compatible.cpus.cpu(0);
    cpu.registers()[15] = preferred + entry + sizeof(std::uint32_t);
    const auto id = compatible.registry.installed_calls_.at(preferred + entry).id;
    assert(compatible.registry.dispatch(cpu, static_cast<std::uint32_t>(::getpid()),
        userland_hle_svc_namespace | id));
    assert(compatible.invocations == 1 && parent.invocations == 1);

    // A plan may be absent for standalone mappings. Check both cases and
    // ensure the rejection precedes any mutation of the child.
    for (const bool standalone : { false, true }) {
        if (standalone)
            parent.registry.prepared_cache_.reset();
        bool rejected = false;
        try {
            child.registry.inherit_mappings(parent.registry);
        } catch (const std::logic_error&) {
            rejected = true;
        }
        assert(rejected && child.registry.installed_calls_.empty());
        assert(child.registry.parsed_image_cache_.empty());
        assert(!child.registry.image_loaded("/fixture"));
    }
}

void check_remap(Output& output, std::uint32_t entry)
{
    Client client(output);
    auto& registry = client.registry;
    registry.register_function("/fixture", "_alt", [&](UserlandHleCall& call) {
        client.invocations += 10;
        call.set_return(client.invocations);
    });
    const auto address = preferred + entry;
    auto initial = fixture(entry, 0xe1a00000);
    registry.prepare_shared_cache_plan(initial, architecture);
    client.install(initial, preferred, entry);
    const auto first_id = registry.installed_calls_.at(address).id;
    const auto& file = initial.files_.front();
    const auto original = registry.installed_calls_.at(address).original;
    // Repeating installation over our own SVC must preserve the fallback.
    assert(registry.install_mapped_shared_cache_image(client.cpus.cpu(0),
        static_cast<std::uint32_t>(::getpid()), "/fixture", file.path, 0, preferred,
        page, 0, file.content_identity, architecture, {}, 0, 0) == 0);
    assert(registry.installed_calls_.at(address).original == original);

    // Change only the instruction, then only the registration. Neither
    // replacement clears the registry or its trampoline map.
    for (const auto symbol : { "_run", "_alt" }) {
        registry.persistent_trampolines_[address] = preferred + page;
        assert(client.memory->unmap(preferred, page));
        auto replacement = fixture(entry, 0xe1a01001, symbol);
        registry.prepare_shared_cache_plan(replacement, architecture);
        client.install(replacement, preferred, entry, symbol);
        assert(!registry.persistent_trampolines_.contains(address));
    }
    assert(registry.installed_calls_.at(address).id != first_id);
    assert(!registry.symbol_address("_run"));
    assert(client.invocations == 12);
}

void check_parse_retry(Output& output, std::uint32_t entry)
{
    auto cache = fixture(entry, 0xe1a02002);
    auto& file = cache.files_.front();
    // Temporarily withhold the generation required by the immutable snapshot.
    // The content identity, configuration and backing bytes remain identical.
    const auto generation = file.file_generation;
    file.file_generation.reset();
    Client first(output), second(output);
    const auto builds = userland_hle_stats().generation_plan_artifact_builds;
    // Exercise the code-plan failure independently of data-symbol resolution.
    // Never publish a successful artifact for this separate fixture, so even
    // repeated runs take the cold builder path.
    auto unavailable = fixture(entry, 0xe1a03003);
    unavailable.files_.front().file_generation.reset();
    UserlandHleRegistry code_only(*first.memory, output);
    code_only.register_function("/fixture", "_run", [](UserlandHleCall&) {});
    code_only.prepare_shared_cache_plan(unavailable, architecture);
    const auto failed = code_only.prepared_cache_;
    code_only.prepare_shared_cache_plan(unavailable, architecture);
    assert(failed && failed != code_only.prepared_cache_);

    first.registry.prepare_shared_cache_plan(cache, architecture);
    const auto partial = first.registry.prepared_cache_;
    assert(partial && first.registry.resolve_mapped_shared_cache_data_symbols(
        file.path, preferred, page, 0) == 0);
    assert(userland_hle_stats().generation_plan_artifact_builds == builds);
    file.file_generation = generation;
    second.registry.prepare_shared_cache_plan(cache, architecture);
    assert(second.registry.prepared_cache_ != partial);
    second.install(cache, preferred, entry);
    first.registry.prepare_shared_cache_plan(cache, architecture);
    assert(first.registry.prepared_cache_ == second.registry.prepared_cache_);
    first.install(cache, preferred, entry);
}
} // namespace

int main()
{
    std::ostringstream trace;
    Output output(trace);
    constexpr auto entry = page / 4;
    check_fork_ordinals(output, entry);
    check_remap(output, entry);
    check_parse_retry(output, entry);
    auto cache = fixture(entry);
    Client first(output), second(output), different(output, "_other");
    first.registry.prepare_shared_cache_plan(cache, architecture);
    const auto plan = first.registry.prepared_cache_;
    assert(plan);
    const auto before = DyldSharedCache::parse_stats();
    const auto hits = userland_hle_stats().generation_plan_hits;
    first.registry.prepare_shared_cache_plan(cache, architecture);
    assert(first.registry.prepared_cache_ == plan);
    second.registry.prepare_shared_cache_plan(cache, architecture);
    assert(second.registry.prepared_cache_ == plan);
    assert(userland_hle_stats().generation_plan_hits == hits + 1);
    const auto after = DyldSharedCache::parse_stats();
    assert(before.image_hits == after.image_hits && before.image_builds == after.image_builds);
    // The slide is applied at install only. No bound address survives a remap.
    const auto reference = first.install(cache, preferred, entry);
    auto expected = *cache.files_.front().immutable_snapshot;
    const auto instruction = 0xef000000U | userland_hle_svc_namespace |
        first.registry.registrations_.front().id;
    std::memcpy(expected.data() + entry, &instruction, sizeof(instruction));
    assert(reference == expected);
    assert(second.install(cache, preferred + page, entry) == reference);
    assert(first.invocations == 1 && second.invocations == 1);
    second.registry.reset_mappings();
    second.registry.prepare_shared_cache_plan(cache, architecture);
    assert(second.install(cache, preferred + 2 * page, entry) == reference);
    const auto full = cache.installation_images(0, 0, page);
    assert(cache.installation_images(0, page, page)->empty());
    const auto partial = cache.installation_images(0, page / 2, page / 2);
    assert(partial->size() == 1 && partial->front().header_offset == 0);
    assert(cache.installation_images(0, 0, page) == full);
    different.registry.prepare_shared_cache_plan(cache, architecture);
    assert(different.registry.prepared_cache_ != plan);
    second.registry.inherit_mappings(first.registry);
    assert(second.registry.prepared_cache_ == plan);
    second.registry.reset_mappings();
    second.registry.prepare_shared_cache_plan(cache, ArmArchitectureVersion::Armv6K);
    assert(second.registry.prepared_cache_ != plan);
    second.registry.prepare_shared_cache_plan(cache, architecture);
    assert(second.registry.prepared_cache_ == plan);
    second.registry.register_guest_function("/fixture", "_other");
    second.registry.prepare_shared_cache_plan(cache, architecture);
    assert(second.registry.prepared_cache_ != plan);
    auto replaced = fixture(entry + sizeof(std::uint32_t));
    first.registry.reset_mappings();
    first.registry.prepare_shared_cache_plan(replaced, architecture);
    assert(first.registry.prepared_cache_ != plan);
    assert(first.install(replaced, preferred + page, entry + sizeof(std::uint32_t)) != reference);
}
