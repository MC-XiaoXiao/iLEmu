// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Map guest executables and libraries and construct their initial
// execution state.

#include "foundation/process_loader.hpp"

#include "foundation/executable_catalog.hpp"
#include "foundation/rootfs_path_resolver.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace ilemu {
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

    constexpr std::size_t maximum_interpreter_line = 256;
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

    std::optional<InterpreterDirective> read_interpreter_directive(
        const std::filesystem::path& path, ArmArchitectureVersion architecture,
        std::shared_ptr<const MachOImage>& cached)
    {
        const auto close_file = [](std::FILE* file) { std::fclose(file); };
        std::unique_ptr<std::FILE, decltype(close_file)> input {
            std::fopen(path.c_str(), "rb"), close_file };
        if (!input) {
            throw std::runtime_error { "cannot open executable: " +
                                       path.string() };
        }
        cached = MachOImage::cached_executable(path, ::fileno(input.get()), architecture);
        if (cached)
            return std::nullopt;
        std::array<char, maximum_interpreter_line> prefix { };
        const auto count = std::fread(prefix.data(), 1, prefix.size(), input.get());
        if (count < 2 || prefix[0] != '#' || prefix[1] != '!') {
            return std::nullopt;
        }
        const auto newline = std::find(prefix.begin() + 2,
            prefix.begin() + static_cast<std::ptrdiff_t>(count), '\n');
        if (newline == prefix.begin() + static_cast<std::ptrdiff_t>(count)) {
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

std::filesystem::path ProcessImageLoader::host_path(
    const std::string& guest_path) const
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
    return RootfsPathResolver { rootfs_ }.resolve(guest_path);
}

MachOImage ProcessImageLoader::parse_catalogued(
    const std::filesystem::path& path) const
{
    const auto* entry = catalog_ ? catalog_->find_path(path) : nullptr;
    if (!entry || !entry->file_size || !entry->uuid)
        return MachOImage::parse(path, architecture_);
    // Compare the recorded generation with fstat inside the parser instead
    // of normalizing, looking up and statting the same path again here.
    const auto record = std::ranges::find(entry->file_generations, path,
        &ExecutableCatalogPathGeneration::path);
    if (record == entry->file_generations.end())
        return MachOImage::parse(path, architecture_);
    const auto& g = record->generation;
    auto image = MachOImage::parse(path, architecture_, entry->content_identity,
        ImmutableSnapshotKind::RuntimeHot, std::nullopt, {},
        GuestFileGeneration { g.device, g.inode, g.file_size, g.modified_seconds,
            g.modified_nanoseconds, g.changed_seconds, g.changed_nanoseconds });
    if (image.file_size() != entry->file_size || image.uuid() != entry->uuid) {
        return MachOImage::parse(path, architecture_);
    }
    return image;
}

PreparedProcessImage ProcessImageLoader::prepare(std::string guest_executable,
    std::vector<std::string> arguments) const
{
    const auto requested_path = guest_executable;
    auto invocation =
        resolve_invocation(std::move(guest_executable), std::move(arguments));
    auto mapped_executable = std::move(invocation.executable_path);
    arguments = std::move(invocation.arguments);

    auto executable = invocation.cached ? *invocation.cached
                                        : parse_catalogued(invocation.host_executable);
    executable.require_supported_encryption();
    if (!executable.dynamic_linker() || !executable.entry_point()) {
        throw std::runtime_error {
            "executable lacks LC_LOAD_DYLINKER or LC_UNIXTHREAD"
        };
    }
    auto dynamic_linker =
        parse_catalogued(host_path(*executable.dynamic_linker()));
    dynamic_linker.require_supported_encryption();
    if (!dynamic_linker.entry_point()) {
        throw std::runtime_error { "dynamic linker lacks LC_UNIXTHREAD" };
    }
    return { requested_path, std::move(mapped_executable), std::move(arguments),
        std::move(executable), std::move(dynamic_linker), { } };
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
    auto mapped_executable = std::move(prepared.executable_path);
    auto arguments = std::move(prepared.arguments);
    auto executable = std::move(prepared.executable);
    auto dynamic_linker = std::move(prepared.dynamic_linker);
    executable.require_supported_encryption();
    dynamic_linker.require_supported_encryption();
    if (catalog_) {
        static_cast<void>(catalog_->register_image(executable));
        static_cast<void>(catalog_->register_image(dynamic_linker));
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

    std::vector<AddressSpace::CopyInOperation> stack_writes;
    stack_writes.reserve(arguments.size() + environment.size() + 2U);
    std::uint32_t string_cursor = stack_top;
    auto push_string = [&](const std::string& value) {
        const auto bytes = static_cast<std::uint32_t>(value.size() + 1);
        if (bytes > string_cursor - stack_base) {
            throw std::runtime_error {
                "initial stack strings exceed stack mapping"
            };
        }
        string_cursor -= bytes;
        const auto* data = reinterpret_cast<const std::byte*>(value.c_str());
        stack_writes.push_back({ string_cursor, { data, bytes } });
        return string_cursor;
    };

    std::vector<std::uint32_t> argument_pointers;
    argument_pointers.reserve(arguments.size());
    for (auto it = arguments.rbegin(); it != arguments.rend(); ++it) {
        argument_pointers.push_back(push_string(*it));
    }
    std::reverse(argument_pointers.begin(), argument_pointers.end());

    std::vector<std::uint32_t> environment_pointers;
    environment_pointers.reserve(environment.size());
    for (auto it = environment.rbegin(); it != environment.rend(); ++it) {
        environment_pointers.push_back(push_string(*it));
    }
    std::reverse(environment_pointers.begin(), environment_pointers.end());
    const auto apple_vector_executable_path =
        (version_ >= DarwinGeneration::Ios4)
            ? mapped_executable
            : "executable_path=" + mapped_executable;
    const auto executable_path = push_string(apple_vector_executable_path);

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

    std::vector<std::uint32_t> words;
    words.reserve(6 + argument_pointers.size() + environment_pointers.size());
    words.push_back(main_header); // dyld's ARM start shim consumes this first.
    words.push_back(static_cast<std::uint32_t>(argument_pointers.size()));
    words.insert(
        words.end(), argument_pointers.begin(), argument_pointers.end());
    words.push_back(0);
    words.insert(
        words.end(), environment_pointers.begin(), environment_pointers.end());
    words.push_back(0);
    words.push_back(executable_path);
    words.push_back(0);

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
    stack_writes.push_back({ stack_pointer, std::as_bytes(std::span { words }) });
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

ProcessImageLoader::ResolvedInvocation ProcessImageLoader::resolve_invocation(
    std::string guest_executable, std::vector<std::string> arguments) const
{
    if (arguments.empty()) {
        arguments.push_back(guest_executable);
    }
    auto mapped_executable = guest_executable;
    auto host = host_path(mapped_executable);
    std::shared_ptr<const MachOImage> cached;
    for (std::size_t depth = 0; depth < maximum_interpreter_depth; ++depth) {
        const auto directive = read_interpreter_directive(host, architecture_, cached);
        if (!directive) {
            break;
        }
        std::vector<std::string> interpreter_arguments;
        interpreter_arguments.reserve(arguments.size() + 2U);
        interpreter_arguments.push_back(directive->path);
        if (directive->argument) {
            interpreter_arguments.push_back(*directive->argument);
        }
        interpreter_arguments.push_back(mapped_executable);
        if (arguments.size() > 1U) {
            interpreter_arguments.insert(interpreter_arguments.end(),
                arguments.begin() + 1, arguments.end());
        }
        arguments = std::move(interpreter_arguments);
        mapped_executable = directive->path;
        host = host_path(mapped_executable);
        if (depth + 1U == maximum_interpreter_depth &&
            read_interpreter_directive(host, architecture_, cached)) {
            throw std::runtime_error { "interpreter nesting limit exceeded: " +
                                       guest_executable };
        }
    }
    return ResolvedInvocation { std::move(mapped_executable),
        std::move(arguments), std::move(host), std::move(cached) };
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
