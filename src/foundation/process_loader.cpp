// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Map guest executables and libraries and construct their initial
// execution state.

#include "foundation/host_process_image.hpp"

#include "foundation/executable_catalog.hpp"
#include "foundation/rootfs_path_resolver.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace ilemu {

// Internal to the ARM32 loader and parser. Public parse() still returns an
// independently mutable value for callers that apply their own load slide.
std::shared_ptr<const MachOImage> cached_process_image(const std::filesystem::path& path,
    ArmArchitectureVersion architecture, const GuestFileGeneration& generation,
    const ContentIdentity& identity);

namespace {

    constexpr std::uint32_t mh_execute = 0x2U;
    constexpr std::uint32_t mh_pie = 0x00200000U;
    constexpr std::uint64_t page_mask = AddressSpace::page_size - 1U;

    struct ImageRange {
        std::uint64_t begin = std::uint64_t { 1 } << 32U;
        std::uint64_t end = 0;
    };

    ImageRange mapped_range(const MachOImage& image)
    {
        ImageRange range;
        for (const auto& segment : image.segments()) {
            if (segment.name == "__PAGEZERO" || !segment.vm_size)
                continue;
            const auto base = std::uint64_t { segment.vm_address };
            range.begin = std::min(range.begin, base & ~page_mask);
            range.end = std::max(range.end,
                (base + segment.vm_size + page_mask) & ~page_mask);
        }
        return range;
    }

    constexpr std::size_t maximum_interpreter_depth = 4;
    constexpr std::string_view launch_services_directory_name {
        "LS_DATABASE_DIR="
    };
    constexpr std::array<std::string_view, 2> adaptive_ogl_names {
        "CA_AUTO_ENABLE_OGL=",
        "LK_AUTO_ENABLE_OGL=",
    };
    constexpr std::array<std::string_view, 2> adaptive_ogl_settings {
        "CA_AUTO_ENABLE_OGL=1",
        "LK_AUTO_ENABLE_OGL=1",
    };
    constexpr std::string_view core_animation_ogl_name { "CA_ENABLE_OGL=" };
    constexpr std::string_view core_animation_ogl_setting { "CA_ENABLE_OGL=1" };

    struct InterpreterDirective {
        std::string path;
        std::optional<std::string> argument;
    };

    [[maybe_unused]] std::array<std::byte, 4> little_endian_word(std::uint32_t value)
    {
        return {
            static_cast<std::byte>(value & 0xffU),
            static_cast<std::byte>((value >> 8U) & 0xffU),
            static_cast<std::byte>((value >> 16U) & 0xffU),
            static_cast<std::byte>((value >> 24U) & 0xffU),
        };
    }

    InterpreterDirective interpreter_directive(
        const std::filesystem::path& path, const std::string& prefix)
    {
        const auto newline = std::find(prefix.begin() + 2, prefix.end(), '\n');
        if (newline == prefix.end()) {
            throw std::runtime_error { "interpreter directive is too long: " +
                                       path.string() };
        }
        std::string_view directive { prefix.data() + 2,
            static_cast<std::size_t>(newline - (prefix.begin() + 2)) };
        if (!directive.empty() && directive.back() == '\r') {
            directive.remove_suffix(1);
        }
        const auto trim_left = [](std::string_view value) {
            const auto first = value.find_first_not_of(" \t");
            return first == std::string_view::npos ? std::string_view { }
                                                   : value.substr(first);
        };
        directive = trim_left(directive);
        const auto separator = directive.find_first_of(" \t");
        const auto interpreter = directive.substr(0, separator);
        if (interpreter.empty() || interpreter.front() != '/') {
            throw std::runtime_error { "invalid interpreter directive: " +
                                       path.string() };
        }
        InterpreterDirective result { std::string { interpreter },
            std::nullopt };
        if (separator != std::string_view::npos) {
            const auto argument = trim_left(directive.substr(separator));
            if (!argument.empty()) {
                result.argument = std::string { argument };
            }
        }
        return result;
    }

} // namespace

ProcessImageAbi select_process_image_abi(
    const std::filesystem::path& executable,
    ArmArchitectureVersion device_architecture)
{
    return device_architecture == ArmArchitectureVersion::Armv8 &&
            MachOImage64::supports(executable)
        ? ProcessImageAbi::Arm64
        : ProcessImageAbi::Arm32;
}

std::optional<ProcessImageAbi> select_process_image_abi(
    const std::filesystem::path& executable,
    ArmArchitectureVersion device_architecture,
    std::span<const std::uint32_t> binary_preferences)
{
    constexpr std::uint32_t cpu_type_any = 0xffffffffU;
    if (binary_preferences.empty() || binary_preferences.front() == 0)
        return select_process_image_abi(executable, device_architecture);

    for (const auto preference : binary_preferences) {
        if (preference == 0)
            break;
        if (preference == cpu_type_any)
            return select_process_image_abi(executable, device_architecture);
        if (preference == arm64_mach_cpu_type &&
            device_architecture == ArmArchitectureVersion::Armv8 &&
            MachOImage64::supports(executable))
            return ProcessImageAbi::Arm64;
        if (preference == arm_mach_cpu_type &&
            MachOImage::supports_arm32(executable, device_architecture))
            return ProcessImageAbi::Arm32;
    }
    return std::nullopt;
}

ProcessImageLoader::ProcessImageLoader(std::filesystem::path rootfs,
    ArmArchitectureVersion architecture, ExecutableCatalog* catalog)
    : rootfs_ { std::move(rootfs) }
    , architecture_ { architecture }
    , catalog_ { catalog }
{
}

ProcessLoader::ProcessLoader(std::filesystem::path rootfs, AddressSpace& memory,
    ArmArchitectureVersion architecture, ExecutableCatalog* catalog,
    DarwinVersion version, std::uint32_t minimum_pie_address)
    : images_ { std::move(rootfs), architecture, catalog }
    , memory_ { memory }
    , catalog_ { catalog }
    , version_ { version }
    , minimum_pie_address_ { minimum_pie_address }
{
}

static void validate_image_path(const std::string& guest_path)
{
    std::filesystem::path relative { guest_path };
    if (relative.is_absolute()) {
        relative = relative.relative_path();
    }
    if (relative.empty()) {
        throw std::runtime_error { "guest path is empty" };
    }
    for (const auto& component : relative) {
        if (component == "..") {
            throw std::runtime_error {
                "guest path escapes the root filesystem"
            };
        }
    }
}

std::filesystem::path ProcessImageLoader::host_path(const std::string& guest_path) const
{
    validate_image_path(guest_path);
    return RootfsPathResolver { rootfs_ }.resolve(guest_path);
}

namespace {
// Keep LRU hits immutable through interpreter resolution and validation.
// Only successful preparations need an independently slideable value.
struct ProcessImage {
    std::variant<MachOImage, std::shared_ptr<const MachOImage>> storage;

    const MachOImage& view() const
    {
        if (const auto* owned = std::get_if<MachOImage>(&storage))
            return *owned;
        return *std::get<std::shared_ptr<const MachOImage>>(storage);
    }

    MachOImage take() &&
    {
        if (auto* owned = std::get_if<MachOImage>(&storage))
            return std::move(*owned);
        return view();
    }
};

GuestFileGeneration file_generation(const ExecutableCatalogFileGeneration& g)
{
    return { g.device, g.inode, g.file_size, g.modified_seconds,
        g.modified_nanoseconds, g.changed_seconds, g.changed_nanoseconds };
}

ProcessImage parse_catalogued(const std::filesystem::path& path,
    ArmArchitectureVersion architecture, ExecutableCatalog* catalog)
{
    const auto* entry = catalog ? catalog->find_path(path) : nullptr;
    if (!entry || !entry->file_size || !entry->uuid)
        return { MachOImage::parse(path, architecture) };
    // Compare the recorded generation with fstat inside the parser instead
    // of normalizing, looking up and statting the same path again here.
    const auto record = std::ranges::find(entry->file_generations, path,
        &ExecutableCatalogPathGeneration::path);
    if (record == entry->file_generations.end())
        return { MachOImage::parse(path, architecture) };
    const auto generation = file_generation(record->generation);
    if (auto cached = cached_process_image(path, architecture, generation, entry->content_identity);
        cached && cached->file_size() == entry->file_size && cached->uuid() == entry->uuid)
        return { std::move(cached) };
    auto image = MachOImage::parse(path, architecture, entry->content_identity,
        ImmutableSnapshotKind::RuntimeHot, std::nullopt, {}, generation);
    // A generation mismatch already discarded the catalog hint inside
    // read_file_snapshot. Keep that pinned snapshot across path replacement.
    if (image.file_generation() == generation &&
        (image.file_size() != entry->file_size || image.uuid() != entry->uuid))
        return { MachOImage::parse(path, architecture) };
    return { std::move(image) };
}

void register_if_changed(ExecutableCatalog& catalog, const MachOImage& image)
{
    // register_image detaches the entire catalog and rebuilds the entry-point
    // set. Reuse only complete metadata for this path, slice and generation.
    // Old manifests have empty entry-point lists and must be refreshed.
    const auto* entry = catalog.find_path(image.path());
    if (entry && image.file_generation() && image.uuid() && entry->uuid == image.uuid() &&
        entry->content_identity == image.content_identity() &&
        entry->file_size == image.file_size() && entry->file_type == image.file_type() &&
        entry->cpu_type == image.cpu_type() && entry->cpu_subtype == image.cpu_subtype() &&
        entry->fat_container == image.fat_container() && !entry->reliable_entry_points.empty() &&
        !entry->kinds.empty() &&
        !entry->kinds.contains(ExecutableCatalogKind::DynamicMapping) &&
        std::ranges::any_of(entry->file_generations, [&](const auto& record) {
            return record.path == image.path() &&
                file_generation(record.generation) == *image.file_generation();
        }) && std::ranges::all_of(image.segments(), [&](const auto& segment) {
            if (!(segment.initial_protection & 4) || !segment.file_size)
                return true;
            return std::ranges::find(entry->mappings, ExecutableMappingIdentity {
                segment.file_offset, segment.file_size, segment.vm_address, segment.vm_size
            }) != entry->mappings.end();
        }))
        return;
    static_cast<void>(catalog.register_image(image));
}
} // namespace

PreparedProcessImage ProcessImageLoader::prepare(std::string guest_executable,
    std::vector<std::string> arguments) const
{
    auto host = host_path(guest_executable);
    return prepare_resolved_process_image(rootfs_, architecture_, catalog_,
        std::move(guest_executable), std::move(host), std::move(arguments));
}

PreparedProcessImage prepare_resolved_process_image(
    const std::filesystem::path& rootfs, ArmArchitectureVersion architecture,
    ExecutableCatalog* catalog, std::string guest, std::filesystem::path host,
    std::vector<std::string> arguments)
{
    validate_image_path(guest);
    const RootfsPathResolver resolver { rootfs };
    if (arguments.empty())
        arguments.push_back(guest);
    auto mapped_executable = guest;
    auto executable = [&]() -> ProcessImage {
        for (std::size_t depth = 0;; ++depth) {
            try {
                return parse_catalogued(host, architecture, catalog);
            } catch (const InterpreterScript& script) {
                const auto directive = interpreter_directive(host, script.prefix);
                if (depth == maximum_interpreter_depth)
                    throw std::runtime_error { "interpreter nesting limit exceeded: " + guest };
                std::vector<std::string> next;
                next.reserve(arguments.size() + 1U + directive.argument.has_value());
                next.push_back(directive.path);
                if (directive.argument)
                    next.push_back(*directive.argument);
                next.push_back(mapped_executable);
                std::move(arguments.begin() + 1, arguments.end(), std::back_inserter(next));
                arguments = std::move(next);
                mapped_executable = directive.path;
                validate_image_path(mapped_executable);
                host = resolver.resolve(mapped_executable);
            }
        }
    }();
    const auto& main = executable.view();
    main.require_supported_encryption();
    if (!main.dynamic_linker() || !main.entry_point()) {
        throw std::runtime_error {
            "executable lacks LC_LOAD_DYLINKER or LC_UNIXTHREAD"
        };
    }
    validate_image_path(*main.dynamic_linker());
    auto dynamic_linker = parse_catalogued(resolver.resolve(*main.dynamic_linker()),
        architecture, catalog);
    dynamic_linker.view().require_supported_encryption();
    if (!dynamic_linker.view().entry_point()) {
        throw std::runtime_error { "dynamic linker lacks LC_UNIXTHREAD" };
    }
    return { std::move(guest), std::move(mapped_executable), std::move(arguments),
        std::move(executable).take(), std::move(dynamic_linker).take(), { } };
}

LoadedProcess ProcessLoader::load(std::string guest_executable,
    std::vector<std::string> arguments, std::vector<std::string> environment)
{
    return load(images_.prepare(std::move(guest_executable),
                    std::move(arguments)), std::move(environment));
}

LoadedProcess ProcessLoader::load(PreparedProcessImage prepared,
    std::vector<std::string> environment)
{
    auto& mapped_executable = prepared.executable_path;
    auto& arguments = prepared.arguments;
    auto& executable = prepared.executable;
    auto& dynamic_linker = prepared.dynamic_linker;
    executable.require_supported_encryption();
    dynamic_linker.require_supported_encryption();
    if (catalog_) {
        register_if_changed(*catalog_, executable);
        register_if_changed(*catalog_, dynamic_linker);
    }
    const auto bounds = darwin_address_bounds(version_);
    const auto first_reserved = std::min<std::uint64_t>(
        bounds.stack_top - initial_user_stack_size, bounds.shared_region_base);
    const auto dyld_without_load_address = std::any_of(
        dynamic_linker.segments().begin(), dynamic_linker.segments().end(),
        [](const MachSegment& segment) {
            return segment.vm_address == 0U && segment.file_offset == 0U &&
                   segment.file_size != 0U;
        });
    const auto main_range = mapped_range(executable);
    const auto dyld_range = mapped_range(dynamic_linker);
    auto main_end = main_range.end;
    if (executable.file_type() == mh_execute && (executable.flags() & mh_pie) &&
        main_range.begin < minimum_pie_address_) {
        // Keep the catalog and in-memory load commands at link-time addresses.
        // The guest dyld derives the slide from the actual header on the stack
        // and applies its own rebases. Retain the original layout if moving the
        // image would displace another mapping or crowd out dyld.
        const auto begin = (minimum_pie_address_ + page_mask) & ~page_mask;
        const auto slide = begin - main_range.begin;
        const auto end = main_range.end + slide;
        const auto layout_end =
            dyld_without_load_address ? end + dyld_range.end : end;
        if (layout_end <= first_reserved &&
            (dyld_without_load_address || end <= dyld_range.begin ||
                begin >= dyld_range.end)) {
            const auto next = memory_.mapping_region_at_or_after(
                static_cast<std::uint32_t>(begin));
            if (!next || next->address >= layout_end) {
                executable.apply_load_slide(static_cast<std::uint32_t>(slide));
                main_end = end;
            }
        }
    }
    // XNU places a dyld whose header segment declares vmaddr zero just after
    // the main image. Fixed-address dyld images retain their declared VMAs.
    if (dyld_without_load_address) {
        if (!main_end || main_end + dyld_range.end > first_reserved)
            throw std::runtime_error { "no address space for dynamic linker" };
        dynamic_linker.apply_load_slide(static_cast<std::uint32_t>(main_end));
    }
    // The executable and dyld backing contexts track independent generations.
    FileMappingBatchContext executable_mapping_context;
    executable.map_into(memory_, &executable_mapping_context);
    FileMappingBatchContext dynamic_linker_mapping_context;
    dynamic_linker.map_into(memory_, &dynamic_linker_mapping_context);
    const auto stack_top = bounds.stack_top;
    const auto stack_base = stack_top - initial_user_stack_size;
    if (!memory_.map(stack_base, initial_user_stack_size,
            MemoryPermission::Read | MemoryPermission::Write)) {
        throw std::runtime_error { "failed to map initial user stack" };
    }

    if (environment.empty()) {
        environment = {
            "PATH=/usr/bin:/bin:/usr/sbin:/sbin",
            "HOME=/var/root",
            "SHELL=/bin/sh",
        };
    }
    // LaunchServices accepts a persistent database-directory override. Its
    // native fallback can retain a pointer to a temporary path buffer across
    // database reloads. Supply the firmware's default through the process
    // environment so both the service and its clients retain stable storage.
    if (std::none_of(environment.begin(), environment.end(),
            [](const std::string& variable) {
                return variable.starts_with(launch_services_directory_name);
            })) {
        environment.emplace_back("LS_DATABASE_DIR=/var/mobile/Library/Caches");
    }
    // CoreAnimation and its LayerKit predecessor use aliases for the same
    // adaptive renderer switch. Preserve an explicit guest choice through
    // either alias; otherwise allow complex updates to select GLES while
    // ordinary composition remains on the firmware's MBX2D fast path.
    const auto adaptive_ogl_is_explicit = std::any_of(environment.begin(),
        environment.end(), [](const std::string& variable) {
            return std::any_of(adaptive_ogl_names.begin(),
                adaptive_ogl_names.end(), [&variable](std::string_view name) {
                    return variable.starts_with(name);
                });
        });
    if (!adaptive_ogl_is_explicit) {
        for (const auto setting : adaptive_ogl_settings)
            environment.emplace_back(setting);
    }
    // The public EAGL bridge accepts the firmware's programmable compositor
    // inputs and forwards them through the host renderer. Prefer that path to
    // the firmware's CPU rasterizer; an explicit guest setting remains
    // authoritative.
    const auto core_animation_ogl_is_explicit = std::any_of(environment.begin(),
        environment.end(), [](const std::string& variable) {
            return variable.starts_with(core_animation_ogl_name);
        });
    if (!core_animation_ogl_is_explicit)
        environment.emplace_back(core_animation_ogl_setting);

    std::uint32_t string_cursor = stack_top;
    auto push_string = [&](const std::string& value) {
        if (value.size() >= string_cursor - stack_base) {
            throw std::runtime_error {
                "initial stack strings exceed stack mapping"
            };
        }
        string_cursor -= static_cast<std::uint32_t>(value.size() + 1);
        return string_cursor;
    };

    // Fill the final dyld vector directly. Its zero-initialized gaps terminate
    // argv, envp and apple. Preserve the original reverse string placement.
    const auto env_begin = 3U + arguments.size();
    std::vector<std::uint32_t> words(6U + arguments.size() + environment.size());
    words[1] = static_cast<std::uint32_t>(arguments.size());
    for (auto i = arguments.size(); i != 0; --i)
        words[1U + i] = push_string(arguments[i - 1U]);
    for (auto i = environment.size(); i != 0; --i)
        words[env_begin + i - 1U] = push_string(environment[i - 1U]);
    std::string legacy_path;
    if (version_ < DarwinGeneration::Ios4)
        legacy_path = "executable_path=" + mapped_executable;
    const auto& apple_path = legacy_path.empty() ? mapped_executable : legacy_path;
    words[words.size() - 2U] = push_string(apple_path);

    const auto text_segment = std::find_if(executable.segments().begin(),
        executable.segments().end(), [](const MachSegment& segment) {
            return segment.file_offset == 0 && segment.file_size != 0;
        });
    if (text_segment == executable.segments().end()) {
        throw std::runtime_error {
            "cannot locate the main Mach-O header mapping"
        };
    }
    const auto main_header = text_segment->vm_address;

    words[0] = main_header; // dyld's ARM start shim consumes this first.

    const auto word_bytes =
        static_cast<std::uint32_t>(words.size() * sizeof(std::uint32_t));
    if (word_bytes > string_cursor - stack_base) {
        throw std::runtime_error {
            "initial stack vectors exceed stack mapping"
        };
    }
    auto stack_pointer = (string_cursor - word_bytes) & ~7U;
    if (stack_pointer < stack_base) {
        throw std::runtime_error {
            "initial stack vectors exceed stack mapping"
        };
    }
    if constexpr (std::endian::native != std::endian::little) {
        for (auto& word : words)
            word = std::bit_cast<std::uint32_t>(little_endian_word(word));
    }
    // The descending placements above form one contiguous string block.
    // Prepare each stack page once per block instead of once per variable.
    // Leave the alignment gap between the strings and the vector untouched.
    std::string strings;
    strings.reserve(stack_top - string_cursor);
    const auto append = [&](const std::string& value) {
        strings.append(value.c_str(), value.size() + 1);
    };
    append(apple_path);
    for (const auto& variable : environment)
        append(variable);
    for (const auto& argument : arguments)
        append(argument);
    const std::array<AddressSpace::CopyInOperation, 2> stack_writes {{
        { string_cursor, std::as_bytes(std::span { strings }) },
        { stack_pointer, std::as_bytes(std::span { words }) },
    }};
    if (!memory_.copy_in_batch(stack_writes))
        throw std::runtime_error { "failed to write initial stack vector" };

    const auto dyld_entry = *dynamic_linker.entry_point();
    return LoadedProcess {
        std::move(executable),
        std::move(dynamic_linker),
        std::move(mapped_executable),
        std::move(arguments),
        dyld_entry,
        stack_pointer,
        main_header,
    };
}

bool ProcessLoader::validate(std::string guest_executable) const
{
    try {
        static_cast<void>(images_.prepare(std::move(guest_executable)));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace ilemu
