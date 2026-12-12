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
    };
    struct GuestSource {
        std::uint32_t handle, pitch, format, flags;
    };
    struct GuestState {
        std::uint32_t owner_tls, active_blend, blend_feature;
        GuestBlend blend[2];
        std::uint32_t owner_stack_page, active_source;
        GuestSource source[2];
    };
    static_assert(offsetof(GuestState, owner_stack_page) == 52 &&
                  offsetof(GuestState, blend) == 12);
    constexpr std::uint32_t cached_handles = 256;
    static_assert(offsetof(GuestState, source) == 60 && sizeof(GuestState) == 92);
    static_assert(AddressSpace::page_size == 4096 &&
                  sizeof(GuestState) + cached_handles * 4 <= AddressSpace::page_size);

#ifdef __ANDROID__
    constexpr std::uint8_t guest_code[] {
#include "mbx_guest.inc"
    };
    constexpr std::string_view guest_symbols[] {
        "_mbx2DSetBlendEquation", "_mbx2DSetBlendEquationComplex",
        "_mbx2DEnable", "_mbx2DDisable", "_mbx2DSetSourceSurface"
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
    struct Context {
        GuestState state;
        std::uint32_t handles[cached_handles];
    } empty {};
    empty.state.owner_tls = call.cpu().cthread_self().value_or(0);
    empty.state.owner_stack_page = call.cpu().registers()[13] / AddressSpace::page_size;
    owner_processor = call.cpu().processor_id();
    if (mapping.valid() && call.memory().copy_to_user(
            data, std::as_bytes(std::span { &empty, 1 })))
        return true;
    mapping = {};
    return false;
}

bool Mbx2dHle::GuestFrontend::snapshot(AddressSpace& memory, Mbx2dHle& host)
{
    GuestState guest;
    if (!mapping.valid() ||
        !memory.copy_out(data, std::as_writable_bytes(std::span { &guest, 1 })) ||
        guest.active_blend > 2 || guest.blend_feature > 2 || guest.active_source > 2)
        return false;
    auto& state = host.state_;
    if (guest.active_blend) {
        const auto& input = guest.blend[guest.active_blend - 1];
        const BlendState blend { input.source, input.destination, input.operation,
            static_cast<std::uint8_t>(input.alpha), input.complex != 0 };
        if (input.complex > 1 || input.alpha > 255 || !blend.valid())
            return false;
        state.blend = blend;
    }
    if (guest.blend_feature == 2)
        state.enabled_features.insert(mbx2d_abi::feature_blend);
    else if (guest.blend_feature == 1)
        state.enabled_features.erase(mbx2d_abi::feature_blend);
    if (guest.active_source) {
        const auto& source = guest.source[guest.active_source - 1];
        // Guest cache entries are hints. A release can invalidate a handle
        // between its selection and the draw, and no pointers cross the ABI.
        if (source.handle && host.surfaces_.contains(source.handle))
            state.source = Binding { source.handle, source.pitch, source.format, source.flags };
        else
            state.source.reset();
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
    const std::uint32_t offset = field == Field::Source ? offsetof(GuestState, active_source)
        : field == Field::BlendFeature ? offsetof(GuestState, blend_feature)
                                       : offsetof(GuestState, active_blend);
    auto& memory = call.memory();
    if (!mapping.valid() || !memory.write32(data + offset, 0))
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
