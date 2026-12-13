// SPDX-License-Identifier: MPL-2.0
#include "kernel/mbx2d_hle.hpp"

#include "foundation/cpu.hpp"
#include "foundation/output.hpp"

namespace ilemu {
namespace {
    // Data-only ABI with mbx_guest.S. An interrupted setter leaves the
    // previously published record intact until the final aligned store.
    struct GuestBlend {
        std::uint32_t source, destination, operation, alpha, complex;

        bool decode(auto& blend, bool expected_complex) const
        {
            blend = { source, destination, operation,
                static_cast<std::uint8_t>(alpha), expected_complex };
            return complex == (expected_complex ? 1U : 0U) && alpha <= 255 &&
                   blend.valid() &&
                   (expected_complex ||
                       (source & mbx2d_abi::simple_source_factor_mask) !=
                           mbx2d_abi::simple_source_factor_mask);
        }
    };
    struct GuestBinding {
        std::uint32_t handle, pitch, format, flags;
    };
    struct GuestState {
        std::uint32_t owner_tls, active_simple_blend, blend_feature;
        // The simple publication combines its slot index (bits 0/1) and
        // complex selection (bit 2). Selecting complex retains the last simple
        // parameters, even when no host snapshot occurred between setters.
        GuestBlend simple_blend[2];
        std::uint32_t active_complex_blend;
        GuestBlend complex_blend[2];
        std::uint32_t owner_stack_page, active_source;
        GuestBinding source[2];
        std::uint32_t active_destination;
        GuestBinding destination[2];
        std::uint32_t active_scale, scale[2][2], active_rotation, rotation[2];
        // A halfword store can disable rotation and clipping atomically.
        // The scissor byte is 0 for host state, 1/2 for a slot, 3 for off.
        std::uint8_t active_scissor, rotation_feature;
        std::uint16_t reserved;
        std::int32_t scissor[2][4];
        std::uint32_t publication_busy;
    };
    static_assert(sizeof(GuestBlend) == 20 &&
                  offsetof(GuestBlend, complex) == 16 && sizeof(GuestBinding) == 16);
    constexpr std::uint32_t cached_handles = 256;
    static_assert(offsetof(GuestState, active_simple_blend) == 4 &&
                  offsetof(GuestState, blend_feature) == 8 &&
                  offsetof(GuestState, simple_blend) == 12 &&
                  offsetof(GuestState, active_complex_blend) == 52 &&
                  offsetof(GuestState, complex_blend) == 56 &&
                  offsetof(GuestState, owner_stack_page) == 96 &&
                  offsetof(GuestState, active_source) == 100 &&
                  offsetof(GuestState, source) == 104 &&
                  offsetof(GuestState, active_destination) == 136 &&
                  offsetof(GuestState, destination) == 140 &&
                  offsetof(GuestState, active_scale) == 172 &&
                  offsetof(GuestState, scale) == 176 &&
                  offsetof(GuestState, active_rotation) == 192 &&
                  offsetof(GuestState, rotation) == 196 &&
                  offsetof(GuestState, active_scissor) == 204 &&
                  offsetof(GuestState, rotation_feature) == 205 &&
                  offsetof(GuestState, scissor) == 208 &&
                  offsetof(GuestState, publication_busy) == 240 && sizeof(GuestState) == 244);
    static_assert(AddressSpace::page_size == 4096 &&
                  sizeof(GuestState) + cached_handles * 4 <= AddressSpace::page_size);

#ifdef __ANDROID__
    constexpr std::uint8_t guest_code[] {
#include "mbx_guest.inc"
    };
    constexpr std::string_view guest_symbols[] {
        "_mbx2DSetBlendEquation", "_mbx2DSetBlendEquationComplex",
        "_mbx2DEnable", "_mbx2DDisable", "_mbx2DSetSourceSurface",
        "_mbx2DSetDestinationSurface", "_mbx2DSetScaleFactor", "_mbx2DSetRotation",
        "_mbx2DSetScissor"
    };
#endif
} // namespace

bool Mbx2dHle::BlendState::valid() const
{
    if (complex) {
        return (source_factor & mbx2d_abi::complex_source_factor_mask) &&
               (destination_factor & mbx2d_abi::complex_destination_factor_mask) &&
               (operation & mbx2d_abi::complex_operation_mask);
    }
    constexpr auto src = mbx2d_abi::simple_source_factor_mask;
    constexpr auto dst = mbx2d_abi::simple_destination_factor_mask;
    return operation == 0 &&
           ((source_factor & src) == src) == ((destination_factor & dst) == dst);
}

void Mbx2dHle::GuestFrontend::install(UserlandHleCall& call)
{
#ifdef __ANDROID__
    if (attempted)
        return;
    attempted = true;
    GuestState initial {};
    initial.owner_tls = call.cpu().cthread_self().value_or(0);
    // Some guest threads never set TPIDRURO. In that case only calls
    // from the installing stack page may publish state without a trap.
    initial.owner_stack_page = call.cpu().registers()[13] / AddressSpace::page_size;
    owner_processor = call.cpu().processor_id();
    auto address = call.install_arm_frontend(guest_symbols, guest_code,
        std::as_bytes(std::span { &initial, 1 }));
    if (!address)
        address = call.install_arm_frontend(std::span { guest_symbols }.first<8>(),
            guest_code, std::as_bytes(std::span { &initial, 1 }));
    extended = address.has_value();
    // Older images may expose only the original subset of ARM entries.
    if (!address)
        address = call.install_arm_frontend(std::span { guest_symbols }.first<5>(),
            guest_code, std::as_bytes(std::span { &initial, 1 }));
    if (!address)
        return;
    data = *address;
    mapping = call.memory().observe_mapping(data, AddressSpace::page_size);
    call.output().write("[native-a32] MBX guest state pid=" +
                        std::to_string(call.process_id()) + "\n");
#else
    static_cast<void>(call);
#endif
}

bool Mbx2dHle::GuestFrontend::clear(UserlandHleCall& call)
{
    target = {};
    inputs = {};
    struct Context {
        GuestState state;
        std::uint32_t handles[cached_handles];
    } empty {};
    if (!mapping.valid())
        return false;
    const bool interrupted = call.memory().read32(
        data + offsetof(GuestState, publication_busy)).value_or(1) != 0;
    if (!interrupted) {
        empty.state.owner_tls = call.cpu().cthread_self().value_or(0);
        empty.state.owner_stack_page = call.cpu().registers()[13] / AddressSpace::page_size;
        owner_processor = call.cpu().processor_id();
    }
    if (call.memory().copy_to_user(data, std::as_bytes(std::span { &empty, 1 }))) {
        // An older setter may still publish its slot after Terminate. Disarm
        // both owner hints and use the installed SVC fallback for this image.
        if (interrupted) {
            data = 0;
            extended = false;
            mapping = {};
        }
        return true;
    }
    mapping = {};
    return false;
}

bool Mbx2dHle::GuestFrontend::snapshot(
    AddressSpace& memory, Mbx2dHle& host, bool destination_only)
{
    GuestState guest;
    if (!mapping.valid() ||
        !memory.copy_out(data, std::as_writable_bytes(std::span { &guest, 1 })) ||
        (extended && guest.active_destination > 2))
        return false;
    auto& state = host.state_;
    // Handles in the guest table are hints. A release can invalidate either
    // binding before consumption. Never retain a guest pointer across a yield.
    const auto bind = [&](const GuestBinding& input, std::optional<Binding>& binding) {
        if (input.handle && host.surfaces_.contains(input.handle))
            binding = Binding { input.handle, input.pitch, input.format, input.flags };
        else
            binding.reset();
    };
    const auto bind_destination = [&] {
        if (extended && guest.active_destination)
            bind(guest.destination[guest.active_destination - 1], state.destination);
    };
    if (destination_only) {
        bind_destination();
        return true;
    }
    const auto simple_slot = guest.active_simple_blend & 3U;
    if (guest.active_simple_blend > 6 || simple_slot > 2 ||
        guest.active_complex_blend > 2 || guest.blend_feature > 2 ||
        guest.active_source > 2 ||
        guest.active_scissor > 3 || guest.rotation_feature > 2 ||
        (extended && (guest.active_scale > 2 || guest.active_rotation > 2)))
        return false;
    if (simple_slot) {
        const auto& input = guest.simple_blend[simple_slot - 1];
        BlendState blend;
        if (!input.decode(blend, false))
            return false;
        state.simple_blend = blend;
    }
    if (guest.active_simple_blend)
        state.use_complex_blend = (guest.active_simple_blend & 4U) != 0;
    if (guest.active_complex_blend) {
        const auto& input = guest.complex_blend[guest.active_complex_blend - 1];
        BlendState blend;
        if (!input.decode(blend, true))
            return false;
        state.complex_blend = blend;
    }
    bind_destination();
    if (guest.blend_feature == 2)
        state.enabled_features.insert(mbx2d_abi::feature_blend);
    else if (guest.blend_feature == 1)
        state.enabled_features.erase(mbx2d_abi::feature_blend);
    if (guest.rotation_feature == 2)
        state.enabled_features.insert(mbx2d_abi::feature_rotation);
    else if (guest.rotation_feature == 1)
        state.enabled_features.erase(mbx2d_abi::feature_rotation);
    if (guest.active_scissor == 3) {
        state.scissor.enabled = false;
    } else if (guest.active_scissor) {
        const auto& rectangle = guest.scissor[guest.active_scissor - 1];
        state.scissor = { rectangle[0], rectangle[1], rectangle[2], rectangle[3], true };
    }
    if (guest.active_source)
        bind(guest.source[guest.active_source - 1], state.source);
    if (extended && guest.active_scale) {
        state.scale_x_bits = guest.scale[guest.active_scale - 1][0];
        state.scale_y_bits = guest.scale[guest.active_scale - 1][1];
    }
    if (extended && guest.active_rotation)
        state.rotation = guest.rotation[guest.active_rotation - 1];
    return true;
}

bool Mbx2dHle::GuestFrontend::preserve_simple_blend(
    AddressSpace& memory, BlendState& simple_blend)
{
    GuestState guest;
    if (!mapping.valid() ||
        !memory.copy_out(data, std::as_writable_bytes(std::span { &guest, 1 })))
        return false;
    const auto slot = guest.active_simple_blend & 3U;
    if (guest.active_simple_blend > 6 || slot > 2)
        return false;
    if (slot) {
        BlendState blend;
        if (!guest.simple_blend[slot - 1].decode(blend, false))
            return false;
        simple_blend = blend;
    }
    return true;
}

void Mbx2dHle::GuestFrontend::cache_source(
    AddressSpace& memory, std::uint32_t handle, bool available)
{
    if (!mapping.valid())
        return;
    const auto slot = data + static_cast<std::uint32_t>(sizeof(GuestState)) +
                      (handle % cached_handles) * 4U;
    if (available || memory.read32(slot) == handle)
        memory.write32(slot, available ? handle : 0);
}

bool Mbx2dHle::GuestFrontend::host_override(UserlandHleCall& call, Field field)
{
    // A different guest thread, or an entry reinstalled by the loader,
    // still uses the synchronous handler. Its successful update supersedes
    // just that part of the guest snapshot.
    if (!data) {
        install(call);
        return true;
    }
    constexpr std::uint32_t offsets[] {
        offsetof(GuestState, active_simple_blend),
        offsetof(GuestState, active_complex_blend), offsetof(GuestState, blend_feature),
        offsetof(GuestState, active_source), offsetof(GuestState, active_destination),
        offsetof(GuestState, active_scale), offsetof(GuestState, active_rotation)
    };
    if (!mapping.valid())
        return false;
    auto& memory = call.memory();
    const auto clear_field = [&] {
        switch (field) {
        case Field::Scissor:
            return memory.write8(data + offsetof(GuestState, active_scissor), 0);
        case Field::EnableRotation:
            return memory.write8(data + offsetof(GuestState, rotation_feature), 0);
        case Field::DisableRotation:
            return memory.write16(data + offsetof(GuestState, active_scissor), 0);
        default:
            return memory.write32(data + offsets[static_cast<std::size_t>(field)], 0);
        }
    };
    if (!clear_field())
        return false;
    // Only the original caller may move the TLS-less stack hint. A stack
    // page change first takes the ordinary synchronous HLE path.
    if (owner_processor == call.cpu().processor_id() && !call.cpu().cthread_self().value_or(0)) {
        memory.write32(data + offsetof(GuestState, owner_stack_page),
            call.cpu().registers()[13] / AddressSpace::page_size);
    }
    return true;
}
} // namespace ilemu
