// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Adapt guest CoreSurface allocation, sharing and pixel-access
// operations.

#include "kernel/core_surface_hle.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "foundation/address_space.hpp"
#include "foundation/application_display.hpp"
#include "foundation/application_path.hpp"
#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "foundation/scene_coordinator.hpp"
#include "foundation/userland_hle.hpp"
#include "graphics/core_surface_abi.hpp"
#include "graphics/display.hpp"
#include "graphics/presentation_tracker.hpp"
#include "graphics/surface_store.hpp"
#include "kernel/iokit_abi.hpp"
#include "kernel/kernel_iokit_camera.hpp"
#include "kernel/kernel_shared_state.hpp"
#include "surface_plane_reader.hpp"
#include "surface_transport_hle.hpp"
#include "video_transform_hle.hpp"

namespace ilemu {
namespace {

    constexpr std::string_view core_surface_image {
        "/CoreSurface.framework/CoreSurface"
    };
    constexpr std::string_view io_surface_image {
        "/IOSurface.framework/IOSurface"
    };
    constexpr std::string_view core_foundation_image {
        "/CoreFoundation.framework/CoreFoundation"
    };
    constexpr std::string_view client_buffer_prefix {
        "_CoreSurfaceClientBuffer"
    };
    constexpr std::string_view client_buffer_alloc {
        "_CoreSurfaceClientBufferAlloc"
    };
    constexpr std::string_view client_buffer_wrap_image {
        "_CoreSurfaceClientBufferWrapClientImage"
    };
    constexpr std::string_view client_buffer_wrap_image_transport {
        "__coreSurfaceClientBufferWrapClientImage"
    };

    // A serial core may migrate between threads. Invalidate old thread-local
    // observations before a Release can suspend or recycle a client address.
    constexpr std::size_t metadata_slots = 16;
    std::array<std::atomic_uint64_t, metadata_slots> client_epochs {};
    std::atomic_uint64_t transport_epoch {};
    std::size_t metadata_slot(std::uint32_t client)
    {
        return ((client >> 4) ^ (client >> 10)) % metadata_slots;
    }

    void invalidate_metadata()
    {
        transport_epoch.fetch_add(1, std::memory_order_release);
        for (auto& epoch : client_epochs)
            epoch.fetch_add(1, std::memory_order_release);
    }

    constexpr std::size_t client_buffer_alignment = 16;
    constexpr std::size_t pixel_buffer_alignment = 64;
    constexpr std::size_t maximum_unsupported_traces = 32;
    constexpr std::uint64_t maximum_surface_bytes = 256ULL * 1024ULL * 1024ULL;
    constexpr std::uint32_t cf_number_sint32_type = 3;

    enum CreateProperty : std::size_t {
        client_address,
        allocation_size,
        width,
        height,
        pitch,
        pixel_format,
        data_offset,
    };

    std::uint32_t property_key(UserlandHleCall& call, std::string_view symbol)
    {
        if (symbol.empty())
            return 0;
        const auto variable = call.symbol_address(symbol);
        return variable ? call.memory().read32(*variable).value_or(0) : 0;
    }

    // Bytes in guest memory are B,G,R,A; when read as a little-endian uint32_t
    // this is the DisplayState 0xAARRGGBB representation without conversion.
    constexpr std::uint32_t success = 0;

    std::optional<ApplicationDisplay> application_display_for_process(
        const std::shared_ptr<KernelSharedState>& shared_state,
        std::uint32_t process_id)
    {
        if (!shared_state)
            return std::nullopt;
        std::lock_guard lock { shared_state->mach_mutex };
        const auto process = shared_state->processes.find(process_id);
        return process == shared_state->processes.end()
                   ? std::nullopt
                   : std::optional<ApplicationDisplay> {
                         process->second.application_display };
    }

    DisplayGeometry display_geometry_for_process(
        const std::shared_ptr<KernelSharedState>& shared_state,
        std::uint32_t process_id, DisplayGeometry output)
    {
        const auto profile =
            application_display_for_process(shared_state, process_id);
        return profile ? application_display_geometry(*profile, output) : output;
    }

} // namespace

CoreSurfaceHle::CoreSurfaceHle(UserlandHleRegistry& registry,
    std::shared_ptr<DisplayState> display,
    std::shared_ptr<SurfaceStore> surfaces,
    std::shared_ptr<PresentationTracker> presentations)
    : display_ { std::move(display) }
    , surfaces_ { surfaces ? std::move(surfaces)
                           : std::make_shared<SurfaceStore>() }
    , presentation_tracker_ { std::move(presentations) }
{
    invalidate_metadata();
    registry.register_prefix(core_surface_image, client_buffer_prefix,
        [this](UserlandHleCall& call) { dispatch(call); });
    registry.register_prefix(io_surface_image, surface_transport::io_surface_client.symbol_prefix,
        [this](UserlandHleCall& call) { dispatch(call); });
    // These public helpers construct the firmware's client wrapper around a
    // transport identifier. Keep that native object lifecycle and intercept
    // only the private transport transaction that would otherwise require
    // the unavailable CoreSurface kernel user client.
    for (const auto symbol :
        { client_buffer_alloc, client_buffer_wrap_image }) {
        registry.register_function(core_surface_image, symbol,
            [](UserlandHleCall& call) { call.resume_original_persistently(); });
    }
    registry.register_function(core_surface_image, client_buffer_wrap_image_transport,
        [this](UserlandHleCall& call) { dispatch(call); });
    const auto register_property_symbols =
        [&registry](const surface_transport::ClientAbi& profile) {
            for (const auto symbol : profile.create_property_symbols) {
                if (!symbol.empty()) {
                    registry.register_guest_data_symbol(profile.image_suffix, symbol);
                }
            }
        };
    register_property_symbols(surface_transport::core_surface_client_buffer);
    register_property_symbols(surface_transport::io_surface_client);
    registry.register_guest_data_symbol(io_surface_image, "_kIOSurfaceIsGlobal");
    registry.register_guest_data_symbol("/CoreFoundation.framework/CoreFoundation", "_kCFBooleanFalse");
    SurfacePlaneReader::register_symbols(registry);
    VideoTransform::install(registry, surfaces_);
    registry.register_guest_function(core_foundation_image, "_CFDataCreate");
    registry.register_guest_function(core_foundation_image, "_CFDictionaryGetValue");
    registry.register_guest_function(core_foundation_image, "_CFNumberGetValue");
}

void CoreSurfaceHle::reset()
{
    invalidate_metadata();
    property_keys_ = {};
    buffers_.clear();
    clients_by_id_.clear();
    free_client_buffers_.clear();
    surface_mappings_.clear();
    deferred_mapping_releases_.clear();
    free_imported_mappings_.clear();
    unsupported_trace_count_ = 0;
    discard_default_scanout();
    last_scanout_publication_ = 0;
    last_scanout_gpu_generation_ = 0;
    last_scanout_generation_.reset();
    last_scanout_pixels_.clear();
    surfaces_->reset();
}

void CoreSurfaceHle::inherit_state(const CoreSurfaceHle& parent)
{
    invalidate_metadata();
    property_keys_ = {};
    buffers_ = parent.buffers_;
    for (auto& [client, buffer] : buffers_) {
        static_cast<void>(client);
        buffer.identity = std::make_shared<BufferLifetime>();
    }
    clients_by_id_ = parent.clients_by_id_;
    free_client_buffers_ = parent.free_client_buffers_;
    surface_mappings_ = parent.surface_mappings_;
    deferred_mapping_releases_ = parent.deferred_mapping_releases_;
    free_imported_mappings_ = parent.free_imported_mappings_;
    discard_default_scanout();
    last_scanout_publication_ = parent.last_scanout_publication_;
    last_scanout_gpu_generation_ = parent.last_scanout_gpu_generation_;
    last_scanout_generation_ = parent.last_scanout_generation_;
    last_scanout_pixels_ = parent.last_scanout_pixels_;
    presentation_tracker_ = parent.presentation_tracker_;
    surfaces_->inherit_state(*parent.surfaces_);
}

void CoreSurfaceHle::set_display(std::shared_ptr<DisplayState> display)
{
    if (display_ != display) {
        discard_default_scanout();
        last_scanout_generation_.reset();
    }
    display_ = std::move(display);
}

void CoreSurfaceHle::set_presentation_tracker(
    std::shared_ptr<PresentationTracker> presentations)
{
    presentation_tracker_ = std::move(presentations);
}

void CoreSurfaceHle::set_shared_state(
    std::shared_ptr<KernelSharedState> shared_state)
{
    shared_state_ = std::move(shared_state);
}

void CoreSurfaceHle::set_scene_coordinator(
    std::shared_ptr<SceneCoordinator> scenes)
{
    scene_coordinator_ = std::move(scenes);
}

void CoreSurfaceHle::set_surface_port_handlers(
    CreateSurfacePortHandler create, LookupSurfacePortHandler lookup)
{
    create_surface_port_ = std::move(create);
    lookup_surface_port_ = std::move(lookup);
}

std::uint32_t CoreSurfaceHle::cached_property_key(UserlandHleCall& call,
    surface_transport::Kind transport, std::size_t index)
{
    const auto& profile = surface_transport::for_kind(transport);
    if (index >= profile.create_property_symbols.size())
        return 0;
    const auto symbol = profile.create_property_symbols[index];
    if (symbol.empty())
        return 0;
#if defined(__ANDROID__)
    // The native adapter owns the nine-address cache, including privacy
    // and plane keys. The scalar fallback may run without that adapter.
    return property_key(call, symbol);
#else
    auto& cached = property_keys(transport);
    const auto generation = call.symbol_generation();
    if (cached.generation != generation) {
        cached.addresses = {};
        cached.generation = generation;
    }
    // The symbol address is stable within a generation. Its guest value
    // can still change as the framework initializes its CFString objects.
    auto& address = cached.addresses[index];
    if (!address)
        address = call.symbol_address(symbol).value_or(0);
    return address ? call.memory().read32(address).value_or(0) : 0;
#endif
}

CoreSurfaceHle::Buffer* CoreSurfaceHle::find(std::uint32_t client)
{
    const auto found = buffers_.find(client);
    return found == buffers_.end() ? nullptr : &found->second;
}

void CoreSurfaceHle::create_from_dictionary(UserlandHleCall& call,
    std::uint32_t dictionary, surface_transport::Kind transport)
{
    if (dictionary == 0) {
        call.set_return(create_default_buffer(call, 0, transport));
        return;
    }
    auto request = std::make_shared<CreateRequest>();
    request->dictionary = dictionary;
    request->transport = transport;
    request->number_output =
        call.allocate_data(sizeof(std::uint32_t), alignof(std::uint32_t));
    if (request->number_output == 0) {
        call.set_return(0);
        return;
    }
#if defined(__ANDROID__)
    if (call.memory().supports_native_anywhere_search()) {
        const auto lookup = call.guest_function_pointer("_CFDictionaryGetValue");
        const auto convert = call.guest_function_pointer("_CFNumberGetValue");
        if (lookup && convert) {
            // Snapshot the exported CFString constants, not the dictionary
            // values. The firmware performs every lookup and conversion.
            const auto count = request->properties.size();
            std::array<std::uint32_t, std::tuple_size_v<decltype(request->properties)> + 2> keys {};
            const auto& profile = surface_transport::for_kind(transport);
            auto& cached = property_keys(transport);
            const auto generation = call.symbol_generation();
            if (cached.generation != generation) {
                for (std::size_t i = 0; i < count; ++i) {
                    const auto symbol = profile.create_property_symbols[i];
                    cached.addresses[i] = symbol.empty() ? 0 : call.symbol_address(symbol).value_or(0);
                }
                if (transport != surface_transport::Kind::CoreSurfaceClientBuffer) {
                    cached.addresses[count] = call.symbol_address("_kIOSurfaceIsGlobal").value_or(0);
                    cached.addresses[count + 1] = call.symbol_address("_kIOSurfacePlaneInfo").value_or(0);
                }
                cached.generation = generation;
            }
            {
                const AddressSpace::ExclusiveAccess access { call.memory() };
                for (std::size_t i = 0; i < keys.size(); ++i)
                    if (cached.addresses[i])
                        keys[i] = call.memory().read32(cached.addresses[i]).value_or(0);
            }
            static constexpr std::uint8_t code[] {
#include "surface_properties.inc"
            };
            // Six saved registers. The adapter replaces keys in place.
            if (call.call_arm_frontend(code, std::as_bytes(std::span { keys }), 24U,
                    [this, request, count, global = keys[count]](UserlandHleCall& result, std::uint32_t stack) {
                        decltype(keys) values {};
                        if (!result.memory().copy_out(stack, std::as_writable_bytes(std::span { values }))) {
                            result.set_return(0);
                            return;
                        }
                        std::copy_n(values.begin(), count, request->properties.begin());
                        request->non_global = global && (!values[count] ||
                            values[count] == property_key(result, "_kCFBooleanFalse"));
                        if (!values[count + 1])
                            return finish_create_from_dictionary(result, request);
                        SurfacePlaneReader::read_array(result, values[count + 1],
                            request->number_output, [this, request](UserlandHleCall& completed,
                                std::vector<SurfacePlane> planes) {
                                request->planes = std::move(planes);
                                finish_create_from_dictionary(completed, request);
                            });
                    })) {
                auto& registers = call.cpu().registers();
                registers[0] = dictionary;
                registers[1] = *lookup;
                registers[2] = *convert;
                registers[3] = static_cast<std::uint32_t>(count);
                return;
            }
        }
    }
#endif
    read_next_create_property(call, request);
}

void CoreSurfaceHle::read_next_create_property(
    UserlandHleCall& call, const std::shared_ptr<CreateRequest>& request)
{
    const auto& profile = surface_transport::for_kind(request->transport);
    if (request->property_index >= profile.create_property_symbols.size()) {
        if (request->transport ==
            surface_transport::Kind::CoreSurfaceClientBuffer) {
            finish_create_from_dictionary(call, request);
        } else {
            // A missing symbol is unknown, while an absent dictionary key
            // means the IOSurface default (non-global). CFBoolean is not a
            // CFNumber. Compare its canonical singleton without conversion.
            if (request->property_index == profile.create_property_symbols.size()) {
                ++request->property_index;
                if (const auto global = property_key(call, "_kIOSurfaceIsGlobal")) {
                    call.cpu().registers()[0] = request->dictionary;
                    call.cpu().registers()[1] = global;
                    if (call.call_guest_function("_CFDictionaryGetValue",
                            [this, request](UserlandHleCall& result) {
                                const auto value = result.cpu().registers()[0];
                                request->non_global = !value || value == property_key(result, "_kCFBooleanFalse");
                                read_next_create_property(result, request);
                            }))
                        return;
                }
            }
            SurfacePlaneReader::read(call, request->dictionary,
                request->number_output,
                [this, request](UserlandHleCall& completed,
                    std::vector<SurfacePlane> planes) {
                    request->planes = std::move(planes);
                    finish_create_from_dictionary(completed, request);
                });
        }
        return;
    }
    const auto key = cached_property_key(call, request->transport, request->property_index);
    if (key == 0) {
        ++request->property_index;
        read_next_create_property(call, request);
        return;
    }
    call.cpu().registers()[0] = request->dictionary;
    call.cpu().registers()[1] = key;
    if (!call.call_guest_function("_CFDictionaryGetValue",
            [this, request](UserlandHleCall& value_call) {
                const auto value = value_call.cpu().registers()[0];
                if (value == 0) {
                    ++request->property_index;
                    read_next_create_property(value_call, request);
                    return;
                }
                if (!value_call.memory().write32(request->number_output, 0)) {
                    value_call.set_return(0);
                    return;
                }
                value_call.cpu().registers()[0] = value;
                value_call.cpu().registers()[1] = cf_number_sint32_type;
                value_call.cpu().registers()[2] = request->number_output;
                if (!value_call.call_guest_function("_CFNumberGetValue",
                        [this, request](UserlandHleCall& number_call) {
                            if (number_call.cpu().registers()[0] != 0) {
                                request->properties[request->property_index] =
                                    number_call.memory()
                                        .read32(request->number_output)
                                        .value_or(0);
                            }
                            ++request->property_index;
                            read_next_create_property(number_call, request);
                        })) {
                    value_call.set_return(0);
                }
            })) {
        call.set_return(0);
    }
}

void CoreSurfaceHle::finish_create_from_dictionary(
    UserlandHleCall& call, const std::shared_ptr<CreateRequest>& request)
{
    const auto address = request->properties[client_address];
    auto size = request->properties[allocation_size];
    auto surface_width = request->properties[width];
    auto surface_height = request->properties[height];
    auto bytes_per_row = request->properties[pitch];
    auto format = request->properties[pixel_format];
    const auto offset = request->properties[data_offset];

    if (format == 0)
        format = surface_pixel_format_bgra;
    // Bi-planar CoreVideo buffers can describe their stride and allocation
    // entirely in IOSurfacePlaneInfo. Keep any leading header and plane gaps.
    if (surface_is_nv12(format) && request->planes.size() == 2) {
        const auto& luma = request->planes.front();
        if (!surface_width)
            surface_width = luma.width;
        if (!surface_height)
            surface_height = luma.height;
        if (!bytes_per_row)
            bytes_per_row = luma.bytes_per_row;
        std::uint64_t end = 0;
        for (auto& plane : request->planes) {
            const auto extent =
                std::uint64_t(plane.bytes_per_row) * plane.height;
            if (!plane.size && extent <= maximum_surface_bytes)
                plane.size = static_cast<std::uint32_t>(extent);
            end = std::max(end, std::uint64_t(plane.offset) + plane.size);
        }
        if (!size && end + offset <= maximum_surface_bytes)
            size = static_cast<std::uint32_t>(end + offset);
    }
    const auto bytes_per_pixel = surface_bytes_per_pixel(format);
    const auto decoded_row_bytes =
        static_cast<std::uint64_t>(surface_width) * bytes_per_pixel;
    if (bytes_per_row == 0 && bytes_per_pixel != 0U &&
        decoded_row_bytes <= std::numeric_limits<std::uint32_t>::max()) {
        bytes_per_row = static_cast<std::uint32_t>(decoded_row_bytes);
    }
    // For layouts without a host pixel interpretation, a supplied pitch
    // describes the full row. A compressed payload may have no rows at all.
    const auto row_bytes = bytes_per_pixel == 0U
                               ? static_cast<std::uint64_t>(bytes_per_row)
                               : decoded_row_bytes;
    const auto required =
        surface_height == 0
            ? 0
            : static_cast<std::uint64_t>(surface_height - 1U) * bytes_per_row +
                  row_bytes;
    if (size == 0 && required <= std::numeric_limits<std::uint32_t>::max()) {
        size = static_cast<std::uint32_t>(required);
    }
    const auto valid_offset = offset <= size;
    const auto usable_size = valid_offset ? size - offset : 0;
    const auto valid_address =
        address <= std::numeric_limits<std::uint32_t>::max() - offset;
    const auto base = valid_address ? address + offset : 0;

    // The CoreSurface compatibility wrapper can forward a framebuffer request
    // whose dictionary contains only the pixel format.  The native transport
    // supplies the display geometry for that form; keep the same implicit
    // default instead of returning a null client that the firmware will use.
    if (address == 0 && size == 0 && surface_width == 0 &&
        surface_height == 0 && bytes_per_row == 0 && offset == 0 &&
        format == surface_pixel_format_bgra) {
        call.set_return(create_default_buffer(call, 0, request->transport));
        return;
    }

    // Encoded data (for example a JPEG bitstream) specifies only a format
    // and byte count. Preserve the absent geometry, including on import.
    const auto byte_buffer = bytes_per_pixel == 0 && surface_width == 0 &&
                             surface_height == 0 && bytes_per_row == 0 &&
                             request->planes.empty();
    const auto valid_rows = surface_width != 0 && surface_height != 0 &&
                            bytes_per_row != 0 && row_bytes <= bytes_per_row &&
                            required != 0 && required <= usable_size;
    if ((!byte_buffer && !valid_rows) || usable_size == 0 ||
        usable_size > maximum_surface_bytes) {
        call.output().write("[coresurface-hle] invalid create properties\n");
        call.set_return(0);
        return;
    }

    for (const auto& plane : request->planes) {
        if (!plane.fits(usable_size)) {
            call.output().write(
                "[coresurface-hle] invalid plane layout offset=" +
                std::to_string(plane.offset) +
                " width=" + std::to_string(plane.width) +
                " height=" + std::to_string(plane.height) +
                " pitch=" + std::to_string(plane.bytes_per_row) +
                " size=" + std::to_string(plane.size) +
                " element=" + std::to_string(plane.bytes_per_element) + "\n");
            call.set_return(0);
            return;
        }
    }

    if (address) {
        call.set_return(valid_address && call.memory().mapped(base, usable_size)
                ? create_buffer(call, base, usable_size, surface_width,
                      surface_height, bytes_per_row, format, false, 0, true,
                      request->transport, request->planes)
                : 0);
        return;
    }

    // Own complete pages for the lifetime of each surface. Capture sessions
    // discard entire buffer pools when switching lenses or modes. Recycle
    // their address ranges, leaving any exported page backings intact.
    constexpr auto mask = AddressSpace::page_size - 1U;
    const auto mapped_size = (usable_size + mask) & ~mask;
    const auto storage = acquire_imported_mapping(call, mapped_size);
    if (!storage)
        return call.set_return(0);
    const auto token =
        call.memory().map_anonymous_with_lease(storage, mapped_size, { });
    if (!token) {
        recycle_imported_mapping(storage, mapped_size);
        return call.set_return(0);
    }
    const auto client = create_buffer(call, storage, usable_size,
        surface_width, surface_height, bytes_per_row, format, true, 0, true,
        request->transport, request->planes, request->non_global);
    if (const auto* buffer = find(client)) {
        surface_mappings_.emplace(
            storage, SurfaceMapping { mapped_size, token, { buffer->id } });
    } else {
        release_imported_mapping(call.memory(), storage, mapped_size, token);
    }
    call.set_return(client);
}

std::uint32_t CoreSurfaceHle::create_default_buffer(UserlandHleCall& call,
    std::uint32_t requested_id, surface_transport::Kind transport)
{
    const auto geometry = display_geometry_for_process(shared_state_,
        call.process_id(),
        display_ ? display_->geometry() : default_display_geometry);
    const auto width = geometry.width;
    const auto height = geometry.height;
    const auto pitch = width * core_surface_abi::bytes_per_bgra_pixel;
    const auto size = pitch * height;
    const auto base = call.allocate_data(size, pixel_buffer_alignment);
    if (base == 0)
        return 0;
    return create_buffer(call, base, size, width, height, pitch,
        surface_pixel_format_bgra, true, requested_id, true, transport);
}

std::uint32_t CoreSurfaceHle::wrap_client_memory(UserlandHleCall& call,
    std::uint32_t base, std::uint32_t size, surface_transport::Kind transport)
{
    if (base == 0 || size < core_surface_abi::bytes_per_bgra_pixel ||
        !call.memory().mapped(base, size)) {
        return 0;
    }
    const auto geometry = display_geometry_for_process(shared_state_,
        call.process_id(),
        display_ ? display_->geometry() : default_display_geometry);
    const auto full_screen_size = geometry.width * geometry.height *
                                  core_surface_abi::bytes_per_bgra_pixel;
    const auto width =
        size >= full_screen_size
            ? geometry.width
            : std::max(1U, size / core_surface_abi::bytes_per_bgra_pixel);
    const auto height = size >= full_screen_size ? geometry.height : 1U;
    return create_buffer(call, base, size, width, height,
        width * core_surface_abi::bytes_per_bgra_pixel,
        surface_pixel_format_bgra, false, 0, true, transport);
}

std::uint32_t CoreSurfaceHle::lookup_buffer(UserlandHleCall& call,
    std::uint32_t requested_id, surface_transport::Kind transport, bool resolved_port)
{
    const auto lookup = resolved_port ? SurfaceStore::Lookup::ResolvedMachPort
                                      : SurfaceStore::Lookup::NumericId;
    if (requested_id == 0)
        return 0;
    const auto client_key = std::pair { requested_id, transport };
    auto client = clients_by_id_.find(client_key);
    const auto retain_existing = client != clients_by_id_.end();
    if (client == clients_by_id_.end()) {
        std::uint32_t created = 0;
        if (auto local = surfaces_->retain_backing(requested_id)) {
            // A different transport ABI (or MBX alone) already holds this
            // local backing. Each new client must balance its own release.
            created = create_buffer(call, local->base, local->allocation_size,
                local->width, local->height, local->bytes_per_row,
                local->pixel_format, false, requested_id, false, transport,
                std::move(local->planes));
            if (!created)
                surfaces_->release(requested_id);
            else
                deferred_mapping_releases_.erase(requested_id);
        } else if (const auto shared =
                       surfaces_->shared_mapping(requested_id, lookup)) {
            const auto mapping_address =
                acquire_imported_mapping(call, shared->mapping_size);
            if (mapping_address != 0) {
                std::uint64_t mapping_lease_token = 0;
                if (auto imported = surfaces_->import(call.memory(),
                        *shared, mapping_address, &mapping_lease_token, lookup)) {
                    created = create_buffer(call, imported->base,
                        imported->allocation_size, imported->width,
                        imported->height, imported->bytes_per_row,
                        imported->pixel_format, false, requested_id, false,
                        transport, std::move(imported->planes));
                    if (created) {
                        surface_mappings_.emplace(mapping_address,
                            SurfaceMapping { shared->mapping_size,
                                mapping_lease_token, { requested_id } });
                    } else {
                        surfaces_->release(requested_id);
                        release_imported_mapping(call.memory(), mapping_address,
                            shared->mapping_size, mapping_lease_token);
                    }
                } else {
                    // import() installs the complete page range or nothing.
                    // Do not unmap on failure: the guest may have occupied
                    // this candidate after the availability check.
                    recycle_imported_mapping(
                        mapping_address, shared->mapping_size);
                }
            }
        } else {
            created = create_default_buffer(call, requested_id, transport);
        }
        if (created == 0)
            return 0;
        client = clients_by_id_.find(client_key);
    }
    auto* buffer = find(client->second);
    if (buffer && retain_existing) {
        const auto& profile = surface_transport::for_kind(transport);
        ++buffer->references;
        static_cast<void>(call.memory().write32(
            buffer->client + profile.reference_count_offset,
            buffer->references));
    }
    return client->second;
}

std::uint32_t CoreSurfaceHle::create_mach_port(
    UserlandHleCall& call, const Buffer& buffer)
{
    const auto port = create_surface_port_
        ? create_surface_port_(call.process_id(), buffer.id) : 0U;
    if (port)
        surfaces_->mark_externally_shared(buffer.id);
    return port;
}

std::uint32_t CoreSurfaceHle::lookup_from_mach_port(UserlandHleCall& call,
    std::uint32_t port_name, surface_transport::Kind transport)
{
    if (!lookup_surface_port_ || port_name == 0)
        return 0;
    const auto surface_id = lookup_surface_port_(call.process_id(), port_name);
    return surface_id ? lookup_buffer(call, *surface_id, transport, true) : 0U;
}

std::uint32_t CoreSurfaceHle::create_buffer(UserlandHleCall& call,
    std::uint32_t base, std::uint32_t size, std::uint32_t width,
    std::uint32_t height, std::uint32_t bytes_per_row,
    std::uint32_t pixel_format, bool owns_memory, std::uint32_t requested_id,
    bool publish, surface_transport::Kind transport,
    std::vector<SurfacePlane> planes, bool non_global)
{
    const auto& profile = surface_transport::for_kind(transport);
    const auto client = acquire_client_buffer(call, profile);
    if (client == 0)
        return 0;
    const auto id =
        requested_id == 0 ? surfaces_->allocate_identifier() : requested_id;
    const std::pair<std::uint32_t, std::uint32_t> fields[] {
        { profile.reference_count_offset, 1 },
        { profile.identifier_offset, id },
        { profile.base_address_offset, base },
        { profile.allocation_size_offset, size },
        { profile.width_offset, width },
        { profile.height_offset, height },
        { profile.bytes_per_row_offset, bytes_per_row },
        { profile.data_offset_offset, 0 },
        { profile.pixel_format_offset, pixel_format },
        { profile.plane_count_offset,
            static_cast<std::uint32_t>(planes.size()) },
    };
    // Publish the complete little-endian client header and zero tail with
    // one guest write, including on reuse of a retired client address.
    constexpr auto capacity = std::max({ surface_transport::core_surface_client_buffer.client_structure_size,
        surface_transport::io_surface_client.client_structure_size,
        surface_transport::io_surface_client_extended_metadata.client_structure_size });
    std::array<std::byte, capacity> storage {};
    for (const auto& [offset, value] : fields) {
        for (unsigned byte = 0; byte < 4; ++byte)
            storage[offset + byte] = static_cast<std::byte>(value >> (8 * byte));
    }
    if (!call.memory().copy_in(client, std::span { storage }.first(profile.client_structure_size))) {
        recycle_client_buffer(client, profile);
        return 0;
    }
    // Only the legacy continuously scanned display surface needs per-store
    // generations. Ordinary CoreSurface/IOSurface buffers publish completed
    // CPU writes at their explicit synchronization boundary instead.
    if (pixel_format == surface_pixel_format_bgra &&
        id == iokit_abi::mobile_framebuffer_default_surface_id &&
        !call.memory().track_write_generation(base, size)) {
        recycle_client_buffer(client, profile);
        return 0;
    }
    if (publish && !surfaces_->publish(call.memory(), { id, base, size, width, height,
            bytes_per_row, pixel_format, { call.process_id(), 0, !owns_memory, non_global }, planes })) {
        recycle_client_buffer(client, profile);
        return 0;
    }
    const auto application_viewport_minimum_height =
        display_ ? display_->height() -
                       std::min(display_->height(), std::uint32_t { 64 })
                 : 0U;
    if (publish && pixel_format == surface_pixel_format_bgra && shared_state_ &&
        display_ && width == display_->width() &&
        height >= application_viewport_minimum_height &&
        height <= display_->height() &&
        bytes_per_row ==
            display_->width() * core_surface_abi::bytes_per_bgra_pixel) {
        const auto published = surfaces_->provenance(id);
        if (published && published->publication_sequence != 0U) {
            std::lock_guard lock { shared_state_->mach_mutex };
            const auto process =
                shared_state_->processes.find(call.process_id());
            if (process != shared_state_->processes.end() &&
                is_application_path(
                    process->second.executable_path)) {
                const auto publication_sequence =
                    published->publication_sequence;
                shared_state_
                    ->application_fullscreen_surface_publications[call
                            .process_id()]
                    .insert(publication_sequence);
                if (shared_state_
                        ->suppress_future_application_fullscreen_surface_processes
                        .contains(call.process_id())) {
                    shared_state_
                        ->suppressed_application_fullscreen_surface_publications
                        .emplace(call.process_id(), publication_sequence);
                    shared_state_
                        ->application_fullscreen_surface_suppression_active
                        .store(true, std::memory_order_release);
                }
            }
        }
    }
    if (publish && !owns_memory)
        update_mapping_references(call.memory(), id, base, size, true);
    client_epochs[metadata_slot(client)].fetch_add(1, std::memory_order_release);
    buffers_.insert_or_assign(client, Buffer { client, id, base, size, width, height,
        bytes_per_row, pixel_format, 1, 1, transport, owns_memory, { },
        std::move(planes) });
    clients_by_id_[{ id, transport }] = client;
    if (call.output().enabled("[coresurface-hle] create "))
        call.output().write(
            "[coresurface-hle] create pid=" + std::to_string(call.process_id()) +
            " id=" + std::to_string(id) + " client=" + std::to_string(client) +
            " base=" + std::to_string(base) + " size=" + std::to_string(size) +
            " planes=" + std::to_string(buffers_[client].planes.size()) + "\n");
    return client;
}

std::uint32_t CoreSurfaceHle::acquire_client_buffer(
    UserlandHleCall& call, const surface_transport::ClientAbi& profile)
{
    constexpr auto permissions =
        MemoryPermission::Read | MemoryPermission::Write;
    auto& free_clients = free_client_buffers_[profile.client_structure_size];
    while (!free_clients.empty()) {
        const auto client = free_clients.back();
        free_clients.pop_back();
        if (!call.memory().accessible(
                client, profile.client_structure_size, permissions)) {
            continue;
        }
        return client;
    }

    return call.allocate_data(profile.client_structure_size, client_buffer_alignment);
}

void CoreSurfaceHle::recycle_client_buffer(
    std::uint32_t client, const surface_transport::ClientAbi& profile)
{
    if (client != 0)
        free_client_buffers_[profile.client_structure_size].push_back(client);
}

std::uint32_t CoreSurfaceHle::acquire_imported_mapping(
    UserlandHleCall& call, std::uint32_t size)
{
    if (size == 0 || size % AddressSpace::page_size != 0)
        return 0;

    // MBX can release its independent local reference outside this HLE.
    // Reap just those deferred ranges before growing the monotonic arena.
    std::erase_if(deferred_mapping_releases_, [&](const auto& entry) {
        if (surfaces_->find(entry.first))
            return false;
        update_mapping_references(call.memory(), entry.first,
            entry.second.base, entry.second.size, false);
        return true;
    });

    auto selected = free_imported_mappings_.end();
    for (auto candidate = free_imported_mappings_.begin();
        candidate != free_imported_mappings_.end();) {
        bool occupied = false;
        for (std::uint64_t page = candidate->first;
            page <
            static_cast<std::uint64_t>(candidate->first) + candidate->second;
            page += AddressSpace::page_size) {
            if (call.memory().mapped(static_cast<std::uint32_t>(page))) {
                occupied = true;
                break;
            }
        }
        if (occupied) {
            candidate = free_imported_mappings_.erase(candidate);
            continue;
        }
        if (candidate->second < size) {
            ++candidate;
            continue;
        }
        if (selected == free_imported_mappings_.end() ||
            candidate->second < selected->second) {
            selected = candidate;
        }
        ++candidate;
    }
    if (selected != free_imported_mappings_.end()) {
        const auto address = selected->first;
        const auto available = selected->second;
        free_imported_mappings_.erase(selected);
        if (available > size) {
            free_imported_mappings_.emplace(address + size, available - size);
        }
        return address;
    }

    const auto address = call.allocate_data(size, AddressSpace::page_size);
    if (address == 0 || !call.memory().unmap(address, size))
        return 0;
    return address;
}

void CoreSurfaceHle::recycle_imported_mapping(
    std::uint32_t base, std::uint32_t size)
{
    if (base == 0 || size == 0 || base % AddressSpace::page_size != 0 ||
        size % AddressSpace::page_size != 0 ||
        size > std::numeric_limits<std::uint32_t>::max() - base) {
        return;
    }

    auto merged_base = base;
    auto merged_end = static_cast<std::uint64_t>(base) + size;
    auto next = free_imported_mappings_.lower_bound(base);
    if (next != free_imported_mappings_.begin()) {
        const auto previous = std::prev(next);
        const auto previous_end =
            static_cast<std::uint64_t>(previous->first) + previous->second;
        if (previous_end >= merged_base) {
            merged_base = previous->first;
            merged_end = std::max(merged_end, previous_end);
            free_imported_mappings_.erase(previous);
        }
    }
    next = free_imported_mappings_.lower_bound(merged_base);
    while (next != free_imported_mappings_.end() && next->first <= merged_end) {
        merged_end = std::max(
            merged_end, static_cast<std::uint64_t>(next->first) + next->second);
        next = free_imported_mappings_.erase(next);
    }
    free_imported_mappings_.emplace(
        merged_base, static_cast<std::uint32_t>(merged_end - merged_base));
}

void CoreSurfaceHle::update_mapping_references(AddressSpace& memory,
    std::uint32_t id, std::uint32_t base, std::uint32_t size, bool retain)
{
    // A wrapped subrange may start inside a lease or span adjacent leases.
    const auto end = std::uint64_t(base) + size;
    auto next = surface_mappings_.lower_bound(base);
    if (next != surface_mappings_.begin())
        --next;
    while (next != surface_mappings_.end() && next->first < end) {
        const auto current = next++;
        auto& mapping = current->second;
        if (std::uint64_t(current->first) + mapping.size <= base)
            continue;
        if (retain) {
            mapping.surface_ids.push_back(id);
        } else if (std::erase(mapping.surface_ids, id) &&
                   mapping.surface_ids.empty()) {
            release_imported_mapping(
                memory, current->first, mapping.size, mapping.token);
            surface_mappings_.erase(current);
        }
    }
}

void CoreSurfaceHle::release_imported_mapping(AddressSpace& memory,
    std::uint32_t base, std::uint32_t size, std::uint64_t mapping_lease_token)
{
    if (base != 0 && size != 0 &&
        memory.unmap_mapping_lease(mapping_lease_token)) {
        recycle_imported_mapping(base, size);
    }
}

void CoreSurfaceHle::submit(Buffer& buffer, UserlandHleCall& call)
{
    // After the first transactional presentation, Unlock only publishes
    // backing writes. SwapEnd owns scanout, so skip process and scene locks.
    if (!display_ || (presentation_tracker_ && presentation_tracker_->has_presented_frame()))
        return;
    const auto output_geometry = display_->geometry();
    const auto guest_geometry = display_geometry_for_process(shared_state_,
        call.process_id(), output_geometry);
    if (buffer.width != guest_geometry.width ||
        buffer.height != guest_geometry.height ||
        buffer.bytes_per_row !=
            guest_geometry.width * core_surface_abi::bytes_per_bgra_pixel) {
        return;
    }
    std::optional<ApplicationDisplay> profile;
    if (shared_state_) {
        std::lock_guard lock { shared_state_->mach_mutex };
        const auto process = shared_state_->processes.find(call.process_id());
        if (process != shared_state_->processes.end() &&
            is_application_path(process->second.executable_path)) {
            if (!active_application_owns_display_locked(*shared_state_,
                call.process_id(),
                scene_coordinator_
                    ? std::optional<bool> { scene_coordinator_
                              ->client_scene_presentable(call.process_id()) }
                    : std::nullopt)) {
                return;
            }
            if (process->second.application_display.kind !=
                ApplicationDisplayMode::Native) {
                profile = process->second.application_display;
            }
        }
    }
    // Presentation can start while we are resolving the process geometry.
    if (presentation_tracker_ && presentation_tracker_->has_presented_frame())
        return;
    const auto bytes =
        call.memory().read_bytes(buffer.base, buffer.allocation_size);
    if (!bytes || bytes->size() < static_cast<std::size_t>(guest_geometry.width) *
                                      guest_geometry.height *
                                      core_surface_abi::bytes_per_bgra_pixel) {
        return;
    }
    std::vector<std::uint32_t> pixels(guest_geometry.pixel_count());
    for (std::size_t index = 0; index < pixels.size(); ++index) {
        const auto offset = index * core_surface_abi::bytes_per_bgra_pixel;
        pixels[index] =
            std::to_integer<std::uint32_t>((*bytes)[offset]) |
            (std::to_integer<std::uint32_t>((*bytes)[offset + 1U]) << 8U) |
            (std::to_integer<std::uint32_t>((*bytes)[offset + 2U]) << 16U) |
            (std::to_integer<std::uint32_t>((*bytes)[offset + 3U]) << 24U);
    }
    if (profile)
        pixels = compose_application_display_pixels(*profile,
            guest_geometry, output_geometry, pixels);
    if (profile && pixels.empty())
        return;
    display_->replace_pixels(std::move(pixels), call.process_id());
}

void CoreSurfaceHle::dispatch(UserlandHleCall& call)
{
    const auto symbol = call.symbol();
    if (symbol == client_buffer_wrap_image_transport) {
        const auto width = call.argument(0);
        const auto height = call.argument(1);
        const auto pixel_format = call.argument(2);
        const auto bytes_per_row = call.argument(3);
        const auto allocation_size = call.argument(4);
        const auto base = call.argument(5);
        const auto output = call.argument(6);
        const auto bytes_per_pixel = surface_bytes_per_pixel(pixel_format);
        const auto row_bytes =
            static_cast<std::uint64_t>(width) * bytes_per_pixel;
        const auto required =
            height == 0
                ? 0
                : static_cast<std::uint64_t>(height - 1U) * bytes_per_row +
                      row_bytes;
        if (output == 0 ||
            !call.memory().mapped(output, sizeof(std::uint32_t)) || base == 0 ||
            width == 0 || height == 0 || bytes_per_pixel == 0 ||
            row_bytes > bytes_per_row || required == 0 ||
            required > allocation_size ||
            allocation_size > maximum_surface_bytes ||
            !call.memory().mapped(base, allocation_size)) {
            call.set_return(1);
            return;
        }
        const auto client = create_buffer(call, base, allocation_size, width,
            height, bytes_per_row, pixel_format, false);
        const auto* buffer = find(client);
        // The firmware's CoreSurfaceClientBufferAlloc owns the public wrapper
        // and expects the transport transaction to return its numeric object
        // identifier. Keep the HLE client private to the transport layer.
        if (buffer == nullptr || !call.memory().write32(output, buffer->id)) {
            call.set_return(1);
            return;
        }
        call.set_return(success);
        return;
    }
    const bool iosurface = symbol.starts_with(surface_transport::io_surface_client.symbol_prefix);
    const auto prefix = iosurface ? surface_transport::io_surface_client.symbol_prefix : client_buffer_prefix;
    if (!iosurface && !symbol.starts_with(prefix))
        return call.set_return(0);
    const auto operation = symbol.substr(prefix.size());
    const auto argument = call.argument(0);
    // Live wrappers already carry the ABI selected at creation. Probe the
    // firmware accessors only for new clients and unresolved native wrappers.
    const auto transport_kind = [&] {
        if (!iosurface)
            return surface_transport::Kind::CoreSurfaceClientBuffer;
        // Lookup uses the firmware layout even for a previously seen ID.
        // Cache only the decoded ABI. Neither guest bytes nor pins survive
        // this scope. Reset, symbol changes and remaps invalidate the hint.
        struct Abi {
            const CoreSurfaceHle* owner {};
            std::uint64_t epoch {}, symbols {}, code {};
            surface_transport::Kind kind {};
        };
        static thread_local Abi abi;
        const auto epoch = transport_epoch.load(std::memory_order_acquire);
        const auto symbols = call.symbol_generation();
        auto& memory = call.memory();
        if (abi.owner == this && abi.epoch == epoch && abi.symbols == symbols &&
            abi.code == memory.executable_content_generation())
            return abi.kind;
        const auto width = call.symbol_address("_IOSurfaceClientGetWidth");
        const auto height = call.symbol_address("_IOSurfaceClientGetHeight");
        if (!width || !height) {
            abi = { this, epoch, symbols, memory.executable_content_generation(),
                surface_transport::Kind::IOSurfaceClient };
            return abi.kind;
        }
        const AddressSpace::ExclusiveAccess access { memory };
        const auto w = call.original_function_code("_IOSurfaceClientGetWidth", 8);
        const auto h = call.original_function_code("_IOSurfaceClientGetHeight", 8);
        if (!w || !h)
            return surface_transport::Kind::IOSurfaceClient;
        const auto kind = surface_transport::io_surface_kind(*w, *h);
        const auto stable = [&](std::uint32_t address) {
            return address % AddressSpace::page_size <= AddressSpace::page_size - 8 &&
                memory.pin_immutable_executable_page(address).has_value();
        };
        if (stable(*width) && stable(*height))
            abi = { this, epoch, symbols, memory.executable_content_generation(), kind };
        return kind;
    };

    // unordered_map preserves node addresses across rehash. Only cache direct
    // host clients, never a guest wrapper whose identifier can change. A weak
    // lifetime alone is insufficient because pending CPU accesses retain it.
    struct Metadata {
        const CoreSurfaceHle* owner {};
        std::uint32_t client {};
        std::uint64_t epoch {};
        std::weak_ptr<const BufferLifetime> generation;
        Buffer* buffer {};
    };
    static thread_local std::array<Metadata, metadata_slots> metadata;
    Buffer* buffer = nullptr;
    // Only cache the node. Base addresses, planes and seeds are read live.
    const bool getter = operation.starts_with("Get");
    if (iosurface && (getter || operation == "Lock" || operation == "Unlock" ||
            operation == "LockPlane" || operation == "UnlockPlane")) {
        const auto slot = metadata_slot(argument);
        const auto epoch = client_epochs[slot].load(std::memory_order_acquire);
        auto& entry = metadata[slot];
        if (entry.owner == this && entry.client == argument && entry.epoch == epoch &&
            !entry.generation.expired()) {
            buffer = entry.buffer;
        } else {
            buffer = find(argument);
            // Never refill during a deferred final release. Its continuation
            // can erase the node without another dispatch.
            if (buffer && buffer->identity.use_count() == 1)
                entry = { this, argument, epoch, buffer->identity, buffer };
        }
    } else {
        if (operation == "Create") {
            create_from_dictionary(call, argument, transport_kind());
            return;
        }
        if (operation == "WrapClientMemory") {
            call.set_return(wrap_client_memory(
                call, argument, call.argument(1), transport_kind()));
            return;
        }
        if (operation == "WrapClientImage") {
            const auto width = argument;
            const auto height = call.argument(1);
            const auto pixel_format = call.argument(2);
            const auto bytes_per_row = call.argument(3);
            const auto allocation_size = call.argument(4);
            const auto base = call.argument(5);
            const auto bytes_per_pixel = surface_bytes_per_pixel(pixel_format);
            const auto row_bytes =
                static_cast<std::uint64_t>(width) * bytes_per_pixel;
            const auto required =
                height == 0
                    ? 0
                    : static_cast<std::uint64_t>(height - 1U) * bytes_per_row +
                          row_bytes;
            call.set_return(
                base == 0 || width == 0 || height == 0 || bytes_per_pixel == 0 ||
                        row_bytes > bytes_per_row || required == 0 ||
                        required > allocation_size ||
                        allocation_size > maximum_surface_bytes ||
                        !call.memory().mapped(base, allocation_size)
                    ? 0
                    : create_buffer(call, base, allocation_size, width, height,
                          bytes_per_row, pixel_format, false, 0, true, transport_kind()));
            return;
        }
        if (operation == "Lookup") {
            call.set_return(lookup_buffer(call, argument, transport_kind()));
            return;
        }
        if (operation == "LookupFromMachPort") {
            call.set_return(
                lookup_from_mach_port(call, argument, transport_kind()));
            return;
        }
        buffer = find(argument);
    }
    if (buffer == nullptr) {
        const auto transport = transport_kind();
        const auto& profile = surface_transport::for_kind(transport);
        // Also accept a direct transport identifier or a native client object
        // carrying that identifier at its profile-defined offset.
        auto client = clients_by_id_.find({ argument, transport });
        if (client == clients_by_id_.end() &&
            argument <= std::numeric_limits<std::uint32_t>::max() -
                            profile.identifier_offset) {
            if (const auto identifier = call.memory().read32(
                    argument + profile.identifier_offset)) {
                client = clients_by_id_.find({ *identifier, transport });
            }
        }
        if (client != clients_by_id_.end()) {
            buffer = find(client->second);
        }
    }
    if (buffer == nullptr) {
        call.set_return(0);
        return;
    }
    if (getter) {
        // Exact suffix checks keep unknown and plane operations on the
        // ordinary ABI path without a chain of unrelated comparisons.
        switch (operation.size()) {
        case 5:
            if (operation == "GetID")
                return call.set_return(buffer->id);
            break;
        case 7:
            if (operation == "GetSeed")
                return call.set_return(buffer->seed);
            break;
        case 8:
            if (operation == "GetWidth")
                return call.set_return(buffer->width);
            break;
        case 9:
            if (operation == "GetHeight")
                return call.set_return(buffer->height);
            break;
        case 12:
            if (operation == "GetAllocSize")
                return call.set_return(buffer->allocation_size);
            break;
        case 14:
            if (operation == "GetBytesPerRow")
                return call.set_return(buffer->bytes_per_row);
            if (operation == "GetBaseAddress")
                return call.set_return(buffer->base);
            if (operation == "GetPixelFormat")
                return call.set_return(buffer->pixel_format);
            break;
        case 18:
            if (operation == "GetPixelFormatType")
                return call.set_return(buffer->pixel_format);
            break;
        }
    }
    if (operation == "Lock" || operation == "LockPlane") {
        synchronize_buffer(call, *buffer, false);
    } else if (operation == "Unlock" || operation == "UnlockPlane") {
        import_buffer(call, *buffer, false);
    } else if (operation == "CreateMachPort") {
        call.set_return(create_mach_port(call, *buffer));
    } else if (operation == "Retain") {
        ++buffer->references;
        const auto& buffer_abi = surface_transport::for_kind(buffer->transport);
        static_cast<void>(call.memory().write32(
            buffer->client + buffer_abi.reference_count_offset,
            buffer->references));
        call.set_return(argument);
    } else if (operation == "Release") {
        if (buffer->references <= 1)
            client_epochs[metadata_slot(buffer->client)].fetch_add(1, std::memory_order_release);
        release_buffer(call, *buffer);
    } else if (operation == "GetPlaneCount") {
        call.set_return(static_cast<std::uint32_t>(buffer->planes.size()));
    } else if (!buffer->planes.empty() &&
               (operation == "GetWidthOfPlane" ||
                   operation == "GetHeightOfPlane" ||
                   operation == "GetBytesPerRowOfPlane" ||
                   operation == "GetBaseAddressOfPlane" ||
                   operation == "GetOffsetOfPlane" ||
                   operation == "GetBytesPerElementOfPlane" ||
                   operation == "GetElementWidthOfPlane" ||
                   operation == "GetElementHeightOfPlane")) {
        const auto index = call.argument(1);
        if (index >= buffer->planes.size()) {
            call.set_return(0);
            return;
        }
        const auto& plane = buffer->planes[index];
        if (operation == "GetWidthOfPlane")
            call.set_return(plane.width);
        else if (operation == "GetHeightOfPlane")
            call.set_return(plane.height);
        else if (operation == "GetBytesPerRowOfPlane")
            call.set_return(plane.bytes_per_row);
        else if (operation == "GetBaseAddressOfPlane")
            call.set_return(buffer->base + plane.offset);
        else if (operation == "GetOffsetOfPlane")
            call.set_return(plane.offset);
        else if (operation == "GetBytesPerElementOfPlane")
            call.set_return(plane.bytes_per_element);
        else if (operation == "GetElementWidthOfPlane")
            call.set_return(plane.element_width);
        else
            call.set_return(plane.element_height);
    } else if (operation == "GetWidthOfPlane") {
        call.set_return(call.argument(1) == 0 ? buffer->width : 0);
    } else if (operation == "GetHeightOfPlane") {
        call.set_return(call.argument(1) == 0 ? buffer->height : 0);
    } else if (operation == "GetBytesPerRowOfPlane") {
        call.set_return(call.argument(1) == 0 ? buffer->bytes_per_row : 0);
    } else if (operation == "GetBaseAddressOfPlane") {
        call.set_return(call.argument(1) == 0 ? buffer->base : 0);
    } else if (operation == "GetSeedOfPlane") {
        call.set_return(buffer->seed);
    } else if (operation == "GetOffset" || operation == "GetOffsetOfPlane") {
        call.set_return(0);
    } else if (operation == "GetBytesPerElement" ||
               operation == "GetBytesPerElementOfPlane") {
        call.set_return(core_surface_abi::bytes_per_bgra_pixel);
    } else if (operation == "GetElementWidth" ||
               operation == "GetElementHeight" ||
               operation == "GetElementWidthOfPlane" ||
               operation == "GetElementHeightOfPlane" ||
               operation == "GetBlockWidthOfPlane" ||
               operation == "GetBlockHeightOfPlane") {
        call.set_return(1);
    } else if (operation == "GetBitsPerBlock" ||
               operation == "GetBitsPerBlockOfPlane") {
        call.set_return(32);
    } else if (operation == "IsGlobal") {
        const auto backing = surfaces_->provenance(buffer->id);
        call.set_return(!backing || !backing->non_global);
    } else if (operation == "FlushProcessorCaches") {
        import_buffer(call, *buffer, true);
    } else if ((operation == "CopyValue" || operation == "RemoveValue") &&
               shared_state_ &&
               shared_state_->camera_profile.isp_generation ==
                   CameraIspGeneration::H3 &&
               call.objc_string_argument(1, 64) == "H3ISPFrameMetaData") {
        const auto surface = surfaces_->find(buffer->id);
        if (!surface)
            return call.set_return(0);
        const auto bytes =
            kernel_iokit::camera::h3_metadata(*shared_state_, call.process_id(),
                buffer->id, surface->provenance.publication_sequence,
                operation == "RemoveValue");
        // Use per-call guest stack storage only until CFDataCreate copies
        // the bytes. The native receiver releases the returned object.
        auto& regs = call.cpu().registers();
        const auto sp = regs[13];
        const auto size = static_cast<std::uint32_t>(bytes.size());
        if (!size || sp < size || !call.memory().copy_to_user(sp - size, bytes))
            return call.set_return(0);
        regs[13] = sp - size;
        regs[0] = 0;
        regs[1] = sp - size;
        regs[2] = size;
        if (!call.call_guest_function(
                "_CFDataCreate", [sp](UserlandHleCall& result) {
                    result.cpu().registers()[13] = sp;
                    result.set_return(result.argument(0));
                })) {
            regs[13] = sp;
            call.set_return(0);
        }
    } else if (operation == "CopyAllValues") {
        // The transport has no stored attachments yet. Return a retained,
        // empty firmware CFDictionary so native CoreVideo can enumerate it.
        call.cpu().registers()[0] = 0;
        call.cpu().registers()[1] = 0;
        call.cpu().registers()[2] = 0;
        call.cpu().registers()[3] = 0;
        if (!call.call_guest_function(
                "_CFDictionaryCreateMutable", [](UserlandHleCall& created) {
                    created.set_return(created.argument(0));
                })) {
            call.set_return(0);
        }
    } else if (operation == "GetYCbCrMatrix" || operation == "CopyProperty" ||
               operation == "CopyValue") {
        call.set_return(0);
    } else if (operation == "SetYCbCrMatrix" || operation == "SetProperty" ||
               operation == "RemoveProperty" || operation == "SetValue" ||
               operation == "RemoveValue" || operation == "IncrementUseCount" ||
               operation == "DecrementUseCount" || operation == "BindAccel" ||
               operation == "BindAccelOnPlane") {
        call.set_return(success);
    } else if (operation == "GetUseCount" || operation == "IsInUse") {
        call.set_return(0);
    } else {
        if (unsupported_trace_count_ < maximum_unsupported_traces) {
            call.output().write(
                "[coresurface-hle] deferred symbol=" + std::string { symbol } +
                " pid=" + std::to_string(call.process_id()) + "\n");
            ++unsupported_trace_count_;
        }
        call.set_return(0);
    }
}

} // namespace ilemu
