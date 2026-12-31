// SPDX-License-Identifier: MPL-2.0
#include "kernel/opengles_hle.hpp"

#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "graphics/gles_vertex_format.hpp"
#include "opengles_dispatch_hle.hpp"

#include <bit>
#include <cstring>
#include <ranges>
#include <utility>

namespace ilemu {
namespace {
    // GLI packs up to 128 float2s, still capped at 1024 bytes per attribute.
    constexpr unsigned max_vertices = 128;
    constexpr unsigned max_indices = 512;
    constexpr unsigned max_snapshot = 3584;

    // One synchronous gate invocation only. A new drain or suspension cancels
    // the hint. It never certifies guest memory, which is checked again below.
    struct NeutralDrain {
        const UserlandHleCall* call {};
        const OpenGlesHle* owner {};
        std::uint32_t generation {}, cursor {};
    };
    thread_local NeutralDrain neutral_drain;

    constexpr bool neutral_setter(std::string_view symbol)
    {
        return symbol.starts_with("_glUniform") || symbol == "_glBindTexture" ||
            symbol == "_glEnable" || symbol == "_glDisable" || symbol == "_glScissor" ||
            symbol == "_glViewport" || symbol == "_glActiveTexture" || symbol == "_glColorMask" ||
            symbol == "_glClearColor" || symbol == "_glPixelStorei" ||
            symbol == "_glTexParameteri" || symbol == "_glTexParameterf" ||
            symbol.starts_with("_glBlend") || symbol == "_glDepthMask" ||
            symbol == "_glDepthFunc" || symbol == "_glFrontFace" || symbol == "_glCullFace";
    }

    // GLI uses all 16 slots for attributes. Legacy slots 0..15 are ES2, 16..18 vertex/normal/color and
    // 19..26 the per-client-texture-unit coordinates. ARM walks high to low.
    struct Array {
        std::uint32_t pointer, width, stride, readable_page;
    };
    struct Prefix {
        std::uint32_t owner_tls, owner_stack_page, enabled, publication_busy;
        std::uint32_t write_offset, has_program, draws, arrays, buffered;
        std::uint32_t array_buffer, element_buffer, texture_slot, texture_limit;
        std::uint32_t index_page, generation, vertex_array;
    };
    struct Header {
        Prefix prefix;
        std::array<Array, 27> slots;
        std::uint32_t second_index_page, third_index_page;
        std::array<std::uint32_t, 3> vertex_pages;
        std::uint32_t scratch_stack_page;
        std::array<std::uint32_t, 32> linked_programs;
    };
    struct GliHeader {
        Prefix prefix;
        std::array<Array, 16> slots;
        std::uint32_t third_index_page;
        std::array<std::uint32_t, 3> vertex_pages;
        std::array<std::uint32_t, 32> linked_programs;
        std::uint32_t scratch_stack_page;
    };
    static_assert(offsetof(GliHeader, linked_programs) == 336 &&
                  offsetof(GliHeader, scratch_stack_page) == 464 &&
                  offsetof(Header, second_index_page) == 496 &&
                  offsetof(Header, linked_programs) == 520);
    static_assert(offsetof(Prefix, enabled) == 8 &&
                  offsetof(Prefix, write_offset) == 16 &&
                  offsetof(Prefix, draws) == 24 &&
                  offsetof(Prefix, array_buffer) == 36 &&
                  offsetof(Prefix, index_page) == 52 &&
                  offsetof(Header, slots) == 64 && offsetof(GliHeader, slots) == 64 &&
                  sizeof(Array) == 16);
    static_assert(gles_abi::maximum_vertex_attributes >= 16 &&
                  gles_abi::programmable_texture_unit_count == 8);

    // Neither producer captures integer or per-instance attributes.
    bool supported_arrays(const auto& context)
    {
        const auto& arrays = context.vertex_arrays();
        if (arrays.point_size_array.enabled || arrays.matrix_index_array.enabled ||
            arrays.weight_array.enabled)
            return false;
        for (const auto& [index, array] : arrays.generic_arrays)
            if ((index >= 16U && array.enabled) || array.divisor || array.integer)
                return false;
        return true;
    }

    void visit_arrays(const auto& context, bool gli, auto visit)
    {
        const auto& arrays = context.vertex_arrays();
        if (!gli) {
            for (auto i = arrays.texture_arrays.size(); i-- > 0;)
                visit(static_cast<unsigned>(19 + i), arrays.texture_arrays[i]);
            visit(18, arrays.color_array);
            visit(17, arrays.normal_array);
            visit(16, arrays.vertex_array);
        }
        for (const auto& [index, array] : std::views::reverse(arrays.generic_arrays))
            if (index < 16U)
                visit(index, array);
    }

    std::uint32_t snapshot_width(const auto& array)
    {
        if (!array.size || array.size > 4)
            return 0;
        const auto width = gles_vertex_width(array.type, array.size);
        return width % 4 == 0 ? width : 0;
    }

#ifdef __ANDROID__
    constexpr std::uint8_t guest_code[] {
#include "gles_guest.inc"
    };
    constexpr std::uint8_t guest_gli_code[] {
#include "gles_guest_gli.inc"
    };
    static_assert(sizeof(guest_gli_code) <= 2 * AddressSpace::page_size);
    static_assert(sizeof(guest_code) <= AddressSpace::page_size);
#endif
} // namespace

constexpr OpenGlesHle::GuestFrontend::Command
    OpenGlesHle::GuestFrontend::gli_commands[] {
        { "_glActiveTexture", 1, &OpenGlesHle::set_active_texture },
        { "_glEnable", 1, &OpenGlesHle::set_enable },
        { "_glDisable", 1, &OpenGlesHle::set_disable },
        { "_glDepthMask", 1, &OpenGlesHle::set_depth_mask },
        { "_glFrontFace", 1, &OpenGlesHle::set_front_face },
        { "_glCullFace", 1, &OpenGlesHle::set_cull_face },
        { "_glLineWidth", 1, &OpenGlesHle::set_line_width },
        { "_glStencilMask", 1, &OpenGlesHle::set_stencil_mask },
        { "_glDepthFunc", 1, &OpenGlesHle::set_depth_func },
        { "_glUseProgram", 1, &OpenGlesHle::set_use_program },
        { "_glEnableVertexAttribArray", 1, &OpenGlesHle::set_attribute_enabled },
        { "_glDisableVertexAttribArray", 1, &OpenGlesHle::set_attribute_enabled },
        { "_glBlendEquation", 1, &OpenGlesHle::set_blend_equation },
        { "_glClearDepthf", 1, nullptr },
        { "_glClearStencil", 1, nullptr },
        { "_glBindTexture", 2, &OpenGlesHle::set_bind_texture },
        { "_glBindBuffer", 2, &OpenGlesHle::set_bind_buffer },
        { "_glBlendFunc", 2, &OpenGlesHle::set_blend_func },
        { "_glPixelStorei", 2, &OpenGlesHle::set_pixel_storei },
        { "_glBlendEquationSeparate", 2, &OpenGlesHle::set_blend_equation },
        { "_glBindFramebuffer", 2, &OpenGlesHle::set_bind_framebuffer },
        { "_glBindFramebufferOES", 2, &OpenGlesHle::set_bind_framebuffer },
        { "_glBindRenderbuffer", 2, &OpenGlesHle::set_bind_renderbuffer },
        { "_glBindRenderbufferOES", 2, &OpenGlesHle::set_bind_renderbuffer },
        { "_glBindSampler", 2, nullptr },
        { "_glDepthRangef", 2, nullptr },
        { "_glPolygonOffset", 2, nullptr },
        { "_glStencilMaskSeparate", 2, nullptr },
        { "_glVertexAttrib1f", 2, &OpenGlesHle::set_current_attribute },
        { "_glUniform1f", 2, nullptr },
        { "_glUniform1i", 2, nullptr },
        { "_glTexParameteri", 3, &OpenGlesHle::set_tex_parameteri },
        { "_glTexParameterf", 3, &OpenGlesHle::set_tex_parameterf },
        { "_glStencilFunc", 3, nullptr },
        { "_glStencilOp", 3, nullptr },
        { "_glVertexAttrib2f", 3, &OpenGlesHle::set_current_attribute },
        { "_glUniform2f", 3, nullptr },
        { "_glUniform2i", 3, nullptr },
        { "_glClearColor", 4, &OpenGlesHle::set_clear_color },
        { "_glViewport", 4, &OpenGlesHle::set_viewport },
        { "_glScissor", 4, &OpenGlesHle::set_scissor },
        { "_glColorMask", 4, &OpenGlesHle::set_color_mask },
        { "_glBlendColor", 4, nullptr },
        { "_glBlendFuncSeparate", 4, &OpenGlesHle::set_blend_func },
        { "_glBlendFuncSeparateOES", 4, &OpenGlesHle::set_blend_func },
        { "_glStencilFuncSeparate", 4, nullptr },
        { "_glStencilOpSeparate", 4, nullptr },
        { "_glVertexAttrib3f", 4, &OpenGlesHle::set_current_attribute },
        { "_glUniform3f", 4, nullptr },
        { "_glUniform3i", 4, nullptr },
        { "_glVertexAttrib4f", 5, &OpenGlesHle::set_current_attribute },
        { "_glUniform4f", 5, nullptr },
        { "_glUniform4i", 5, nullptr },
        { "_glVertexAttribPointer", 6, &OpenGlesHle::set_attribute_pointer },
        { "_glUniform1fv", 3, nullptr },
        { "_glUniform2fv", 4, nullptr },
        { "_glUniform3fv", 5, nullptr },
        { "_glUniform4fv", 6, nullptr },
        { "_glUniform1iv", 3, nullptr },
        { "_glUniform2iv", 4, nullptr },
        { "_glUniform3iv", 5, nullptr },
        { "_glUniform4iv", 6, nullptr },
        { "_glUniformMatrix2fv", 7, nullptr },
        { "_glUniformMatrix3fv", 12, nullptr },
        { "_glUniformMatrix4fv", 19, nullptr },
        { "_glClear", 1, nullptr },
        { "_glLoadIdentity", 0, &OpenGlesHle::set_load_identity },
        { "_glPushMatrix", 0, &OpenGlesHle::set_push_matrix },
        { "_glPopMatrix", 0, &OpenGlesHle::set_pop_matrix },
        { "_glClientActiveTexture", 1, &OpenGlesHle::set_client_active_texture },
        { "_glMatrixMode", 1, &OpenGlesHle::set_matrix_mode },
        { "_glEnableClientState", 1, &OpenGlesHle::set_client_array },
        { "_glDisableClientState", 1, &OpenGlesHle::set_client_array },
        { "_glShadeModel", 1, nullptr },
        { "_glAlphaFunc", 2, &OpenGlesHle::set_alpha_func },
        { "_glFogf", 2, &OpenGlesHle::set_parameter },
        { "_glHint", 2, nullptr },
        { "_glTexEnvi", 3, &OpenGlesHle::set_tex_envi },
        { "_glTexEnvf", 3, &OpenGlesHle::set_tex_envf },
        { "_glTranslatef", 3, &OpenGlesHle::transform },
        { "_glScalef", 3, &OpenGlesHle::transform },
        { "_glNormalPointer", 3, &OpenGlesHle::set_normal_pointer },
        { "_glColor4f", 4, &OpenGlesHle::set_color4f },
        { "_glColor4ub", 4, &OpenGlesHle::set_color4ub },
        { "_glRotatef", 4, &OpenGlesHle::transform },
        { "_glVertexPointer", 4, &OpenGlesHle::set_vertex_pointer },
        { "_glColorPointer", 4, &OpenGlesHle::set_color_pointer },
        { "_glTexCoordPointer", 4, &OpenGlesHle::set_tex_coord_pointer },
        { "_glOrthof", 6, &OpenGlesHle::projection },
        { "_glFrustumf", 6, &OpenGlesHle::projection },
        { "_glLoadMatrixf", 16, &OpenGlesHle::matrix_data },
        { "_glMultMatrixf", 16, &OpenGlesHle::matrix_data },
        { "_glFogfv", 5, &OpenGlesHle::set_parameter },
        { "_glDrawArrays", 3, nullptr },
        { "_glDrawElements", 4, nullptr },
    };

std::span<const std::uint8_t> OpenGlesHle::GuestFrontend::gli_image()
{
#ifdef __ANDROID__
    return guest_gli_code;
#else
    return EaglContextFirstArm32Profile::guest_frontend();
#endif
}

// Indexed by the opcode in gles_guest.S. TexEnvfv has a variable tail.
constexpr OpenGlesHle::GuestFrontend::Command
    OpenGlesHle::GuestFrontend::commands[] {
        { "_glLoadIdentity", 0, &OpenGlesHle::set_load_identity },
        { "_glPushMatrix", 0, &OpenGlesHle::set_push_matrix },
        { "_glPopMatrix", 0, &OpenGlesHle::set_pop_matrix },
        { "_glActiveTexture", 1, &OpenGlesHle::set_active_texture },
        { "_glClientActiveTexture", 1,
            &OpenGlesHle::set_client_active_texture },
        { "_glEnable", 1, &OpenGlesHle::set_enable },
        { "_glDisable", 1, &OpenGlesHle::set_disable },
        { "_glMatrixMode", 1, &OpenGlesHle::set_matrix_mode },
        { "_glDepthMask", 1, &OpenGlesHle::set_depth_mask },
        { "_glFrontFace", 1, &OpenGlesHle::set_front_face },
        { "_glCullFace", 1, &OpenGlesHle::set_cull_face },
        { "_glEnableClientState", 1, &OpenGlesHle::set_client_array },
        { "_glDisableClientState", 1, &OpenGlesHle::set_client_array },
        { "_glBindTexture", 2, &OpenGlesHle::set_bind_texture },
        { "_glBlendFunc", 2, &OpenGlesHle::set_blend_func },
        { "_glPixelStorei", 2, &OpenGlesHle::set_pixel_storei },
        { "_glBindBuffer", 2, &OpenGlesHle::set_bind_buffer },
        { "_glAlphaFunc", 2, &OpenGlesHle::set_alpha_func },
        { "_glTranslatef", 3, &OpenGlesHle::transform },
        { "_glScalef", 3, &OpenGlesHle::transform },
        { "_glTexParameteri", 3, &OpenGlesHle::set_tex_parameteri },
        { "_glTexParameterf", 3, &OpenGlesHle::set_tex_parameterf },
        { "_glTexEnvi", 3, &OpenGlesHle::set_tex_envi },
        { "_glTexEnvf", 3, &OpenGlesHle::set_tex_envf },
        { "_glNormalPointer", 3, &OpenGlesHle::set_normal_pointer },
        { "_glRotatef", 4, &OpenGlesHle::transform },
        { "_glClearColor", 4, &OpenGlesHle::set_clear_color },
        { "_glViewport", 4, &OpenGlesHle::set_viewport },
        { "_glScissor", 4, &OpenGlesHle::set_scissor },
        { "_glColorMask", 4, &OpenGlesHle::set_color_mask },
        { "_glColor4f", 4, &OpenGlesHle::set_color4f },
        { "_glColor4ub", 4, &OpenGlesHle::set_color4ub },
        { "_glVertexPointer", 4, &OpenGlesHle::set_vertex_pointer },
        { "_glColorPointer", 4, &OpenGlesHle::set_color_pointer },
        { "_glTexCoordPointer", 4, &OpenGlesHle::set_tex_coord_pointer },
        { "_glOrthof", 6, &OpenGlesHle::projection },
        { "_glFrustumf", 6, &OpenGlesHle::projection },
        { "_glLoadMatrixf", 16, &OpenGlesHle::matrix_data },
        { "_glMultMatrixf", 16, &OpenGlesHle::matrix_data },
        { "_glTexEnvfv", 3, &OpenGlesHle::set_tex_envfv },
        { "_glLineWidth", 1, &OpenGlesHle::set_line_width },
        { "_glStencilMask", 1, &OpenGlesHle::set_stencil_mask },
        { "_glBlendEquationOES", 1, &OpenGlesHle::set_blend_equation },
        { "_glDepthFunc", 1, &OpenGlesHle::set_depth_func },
        { "_glUseProgram", 1, &OpenGlesHle::set_use_program },
        { "_glEnableVertexAttribArray", 1, &OpenGlesHle::set_attribute_enabled },
        { "_glDisableVertexAttribArray", 1, &OpenGlesHle::set_attribute_enabled },
        { "_glBlendEquation", 1, &OpenGlesHle::set_blend_equation },
        { "_glBlendEquationSeparate", 2, &OpenGlesHle::set_blend_equation },
        { "_glBlendEquationSeparateOES", 2, &OpenGlesHle::set_blend_equation },
        { "_glBlendFuncSeparate", 4, &OpenGlesHle::set_blend_func },
        { "_glBlendFuncSeparateOES", 4, &OpenGlesHle::set_blend_func },
        { "_glUniform1i", 2, nullptr },
        { "_glUniform1f", 2, nullptr },
        { "_glUniform4f", 5, nullptr },
        { "_glVertexAttribPointer", 6, &OpenGlesHle::set_attribute_pointer },
        { "_glVertexAttrib4f", 5, &OpenGlesHle::set_current_attribute },
        { "_glUniform1fv", 3, nullptr },
        { "_glUniform2fv", 4, nullptr },
        { "_glUniform3fv", 5, nullptr },
        { "_glUniform4fv", 6, nullptr },
        { "_glUniformMatrix3fv", 12, nullptr },
        { "_glUniformMatrix4fv", 19, nullptr },
    };

constexpr OpenGlesHle::GuestFrontend::Command
    OpenGlesHle::GuestFrontend::extensions[] {
        { "_glUniformMatrix2fv", 7, nullptr },
        { "_glUniform2f", 3, nullptr },
        { "_glUniform3f", 4, nullptr },
        { "_glBindFramebuffer", 2, &OpenGlesHle::set_bind_framebuffer },
        { "_glBindFramebufferOES", 2, &OpenGlesHle::set_bind_framebuffer },
        { "_glBindRenderbuffer", 2, &OpenGlesHle::set_bind_renderbuffer },
        { "_glBindRenderbufferOES", 2, &OpenGlesHle::set_bind_renderbuffer },
        { "_glUniform1iv", 3, nullptr },
        { "_glUniform2iv", 4, nullptr },
        { "_glUniform3iv", 5, nullptr },
        { "_glUniform4iv", 6, nullptr },
        { "_glDrawArrays", 3, nullptr },
        { "_glDrawElements", 4, nullptr },
    };

std::span<const std::uint8_t> OpenGlesHle::GuestFrontend::image()
{
#ifdef __ANDROID__
    return guest_code;
#else
    return {};
#endif
}

// Called under ExclusiveAccess. The full observation is removed before read
// guards run, so the flag that disables publication needs its own observation.
void OpenGlesHle::GuestFrontend::observe(AddressSpace& memory)
{
    const auto code = extended ? code_size : 0U;
    mapping = memory.observe_mapping(data - code, code + capacity());
    if (extended) {
        header_guard = memory.observe_mapping(data, AddressSpace::page_size);
        if (mapping.valid())
            guard_producer(memory);
    }
}

void OpenGlesHle::GuestFrontend::guard_producer(AddressSpace& memory) const
{
    constexpr auto page = AddressSpace::page_size;
    // Up to two code pages plus the full ring (including its header page).
    std::array<std::uint32_t, 2 + ring_size / page> pages;
    std::size_t count = 0;
    for (auto offset = code_size; offset; offset -= page)
        pages[count++] = data - offset;
    for (auto offset = 0U; offset < ring_size; offset += page)
        pages[count++] = data + offset;
    memory.guard_readable_pages(header_guard, data + offsetof(Prefix, enabled),
        std::span { pages }.first(count));
}

void OpenGlesHle::GuestFrontend::disable_draws(AddressSpace& memory) const
{
    const AddressSpace::ExclusiveAccess access { memory };
    if (mapping.valid())
        memory.write32(data + offsetof(Prefix, draws), 0);
}

std::string_view OpenGlesHle::GuestFrontend::install(
    UserlandHleCall& call, std::span<const std::uint8_t> code)
{
    last_header_valid_ = false;
    attempted = true;
    if (code.empty())
        return "platform";
    static_assert(sizeof(Header) == draw_header_size && offsetof(Prefix, buffered) == header_size);
    Header storage {};
    auto& initial = storage.prefix;
    initial.owner_tls = call.cpu().cthread_self().value_or(0);
    initial.owner_stack_page =
        call.cpu().registers()[13] / AddressSpace::page_size;
    owner_stack_page = initial.owner_stack_page;
    initial.write_offset = host_read_offset = record_start();
    owner_processor = call.cpu().processor_id();
    std::array<std::string_view, command_count> symbols;
    for (std::size_t i = 0; i < symbols.size(); ++i)
        symbols[i] = command(i).symbol;
    const auto directory = std::span { symbols }.first(extended ? command_count : std::size(commands));
    const auto bytes = std::as_bytes(std::span { &storage, 1 }).first(record_start());
    std::string_view failed_symbol;
    const AddressSpace::ExclusiveAccess access { call.memory() };
    const auto address = call.install_arm_frontend(
        directory, code, bytes, &failed_symbol, true, nullptr, &patches,
        capacity() / AddressSpace::page_size);
    if (!address)
        return failed_symbol.empty() ? "install" : failed_symbol;
    data = *address;
    observe(call.memory());
    call.output().write("[native-a32] GLES guest state pid=" +
                        std::to_string(call.process_id()) + " installed=" +
                        std::to_string(patches.size()) + " skipped=" +
                        std::to_string(directory.size() - patches.size()) + "\n");
    return {};
}

OpenGlesHle::ContextState* OpenGlesHle::guest_context()
{
    if (guest_->owner_retired)
        return nullptr;
    const auto owner = threads_.find(guest_->owner_processor);
    if (owner == threads_.end() || (!guest_->gli && !owner->second.context))
        return nullptr;
    const auto host = guest_->gli ? guest_->owner_host_context : owner->second.context;
    if (guest_->gli && (!guest_->owner_context ||
        dispatch_hle_->context_for_handle(guest_->owner_context) != host))
        return nullptr;
    const auto context = contexts_.find(host);
    if (context == contexts_.end())
        return nullptr;
    const auto api = context->second.client_api;
    return api == 1U || api == 2U || api == 3U ? &context->second : nullptr;
}

bool OpenGlesHle::has_linked_program(const ContextState* context) const
{
    if (!context)
        return false;
    const auto* program = programs_.program(context->uniform_program());
    return program && program->linked;
}

void OpenGlesHle::finish_guest_call(UserlandHleCall& call)
{
    const auto drained = std::exchange(neutral_drain, {});
    if (!guest_ || !guest_->mapping.valid())
        return;
    // A live mutation may be waiting for a previous writer. Publish the
    // resulting bindings only after its last host continuation has run.
    if (call.has_pending_completion()) {
        guest_->disable_draws(call.memory());
        auto wait = call.take_host_wait();
        call.suspend_for_host(std::move(wait.ready),
            [this, resume = std::move(wait.resume)](UserlandHleCall& resumed) {
                resume(resumed);
                finish_guest_call(resumed);
            }, wait.ticket);
        return;
    }
    if (sync_lease_ && sync_lease_->consumed)
        sync_lease_.reset();
    const auto& guest = *guest_;
    if (drained.call == &call && drained.owner == this && guest.gli && guest.last_header_valid_ &&
        drained.generation == guest.generation && drained.cursor == guest.host_read_offset &&
        guest.records.empty() && guest.waiting.expired() && !guest.owner_retired &&
        guest.owner_processor == call.cpu().processor_id() &&
        guest.owner_tls == call.cpu().cthread_self().value_or(0) &&
        guest.owner_stack_page == call.cpu().registers()[13] / AddressSpace::page_size &&
        guest.last_owner_tls_ == guest.owner_tls && guest.last_owner_context_ == guest.owner_context &&
        !sync_lease_ && !program_flush_failed_ && jit_draws_ && renderer_lifetime_->active() &&
        retired_guest_programs_.empty() && guest_context()) {
        // Compare the complete live shadow, including page certificates.
        // A revoked draw guard, a racing producer or any change to the owner
        // takes the ordinary reconstruction and VM guard path.
        GliHeader live;
        constexpr auto start = offsetof(Prefix, has_program);
        const auto bytes = std::as_writable_bytes(std::span { &live, 1 });
        if (guest.last_header_size_ == bytes.size() - start && guest.last_enabled_ == 2 &&
            call.memory().copy_out(guest.data, bytes) && live.prefix.enabled == 2 &&
            live.prefix.draws == 1 && !live.prefix.publication_busy &&
            live.prefix.write_offset == drained.cursor && live.prefix.owner_tls == guest.owner_tls &&
            live.prefix.owner_stack_page == guest.owner_context &&
            live.prefix.texture_slot == guest.owner_stack_page &&
            std::memcmp(bytes.data() + start, guest.last_header_.data(), bytes.size() - start) == 0)
            return;
    }
    sync_guest_frontend(call.memory());
}

void OpenGlesHle::sync_guest_frontend(AddressSpace& memory)
{
    if (!guest_)
        return;
    if (!guest_->mapping.valid()) {
        guest_->last_header_valid_ = false;
        return;
    }
    if (!guest_->records.empty())
        return;
    auto& guest = *guest_;
    Header live;
    const auto current = std::as_writable_bytes(std::span { &live, 1 }).first(guest.record_start());
    // An unchanged shadow needs no VM mutation. On a miss, take the VM
    // lock and sample the entire prefix again before changing any guards.
    std::optional<AddressSpace::ExclusiveAccess> access;
    const auto read_header = [&] {
        return guest.mapping.valid() && memory.copy_out(guest.data, current) &&
            !live.prefix.publication_busy;
    };
    const auto lock_header = [&] {
        if (access)
            return true;
        access.emplace(memory);
        if (!read_header())
            return false;
        if (live.prefix.write_offset == guest.host_read_offset)
            return true;
        // Only a freshly mapped, disabled queue can have a zeroed cursor.
        return !live.prefix.write_offset && guest.host_read_offset == guest.record_start() &&
            !live.prefix.enabled &&
            memory.write32(guest.data + offsetof(Prefix, write_offset), guest.host_read_offset);
    };
    if (guest.gli && guest.last_header_valid_ && guest.last_enabled_) {
        if (!read_header() || live.prefix.write_offset != guest.host_read_offset)
            return;
    } else if (!lock_header()) {
        return;
    }
    constexpr auto start = offsetof(Prefix, has_program);
    const auto cached = std::span { guest.last_header_ }.first(current.size() - start);
    const auto same_owner = [&] {
        return guest.last_header_valid_ && guest.last_header_size_ == cached.size() &&
            guest.last_owner_tls_ == guest.owner_tls && guest.last_owner_context_ == guest.owner_context &&
            (!guest.gli || (live.prefix.owner_tls == guest.owner_tls &&
                live.prefix.owner_stack_page == guest.owner_context));
    };
    const auto* context = guest_context();
    static_assert(sizeof(GliHeader) == GuestFrontend::gli_header_size);
    Header legacy {};
    GliHeader gli {};
    auto& state = guest.gli ? gli.prefix : legacy.prefix;
    // Bound lease storage even with disjoint streams. Reuse a certificate
    // for interleaved arrays and stop extending tags when the budget runs out.
    std::array<std::uint32_t, 1 + 6 * 16> pages;
    std::size_t count = 0;
    state.enabled = context ? (guest.extended ? 2U : 1U) : 0U;
    state.has_program = has_linked_program(context);
    const auto readable_page = [&](std::uint32_t address) -> std::uint32_t {
        constexpr auto page = AddressSpace::page_size;
        if (!state.draws || address < 0x10000)
            return 0;
        const auto base = address & ~(page - 1U);
        const auto used = std::span { pages }.first(count);
        const auto found = std::ranges::find(used, base);
        unsigned span = 0;
        if (found != used.end()) {
            while (span < 16 && found + span != used.end() &&
                   found[span] == base + span * page)
                ++span;
        } else {
            // A multi-page accessible() uses one VM interval query. Only
            // search for a shorter prefix at a mapping or permission boundary.
            unsigned limit = std::min({16U, static_cast<unsigned>(pages.size() - count),
                1U + (UINT32_MAX - base) / page});
            if (limit && memory.accessible(base, limit * page, MemoryPermission::Read))
                span = limit;
            else {
                while (span < limit) {
                    const auto mid = (span + limit + 1) / 2;
                    if (memory.accessible(base, mid * page, MemoryPermission::Read))
                        span = mid;
                    else
                        limit = mid - 1;
                }
            }
            for (unsigned i = 0; i < span; ++i)
                pages[count++] = base + i * page;
        }
        return span ? (base / page) | ((span - 1U) << 28) : 0;
    };
    state.generation = guest.generation;
    // GLI fixed-function setters only need the owner stack and program mask.
    if (guest.gli && context && context->client_api == 1U) {
        state.texture_slot = guest.owner_stack_page;
        gli.linked_programs = programs_.linked_mask();
    } else if (context && guest.extended) {
        const auto surface = surfaces_.find(threads_.at(guest.owner_processor).draw_surface);
        const bool pixmap = surface != surfaces_.end() && surface->second.backing_identifier;
        // Submitted draws already own their inputs. Replay enters the usual
        // dependency/target gate for each draw, including across FBO binds.
        state.draws = jit_draws_ && renderer_lifetime_->active() &&
            !(sync_lease_ && !sync_lease_->consumed) && !program_flush_failed_ &&
            !pixmap && supported_arrays(*context);
        state.array_buffer = context->bound_array_buffer;
        state.element_buffer = context->vertex_arrays().bound_element_array_buffer;
        (guest.gli ? gli.linked_programs : legacy.linked_programs) = programs_.linked_mask();
        if (guest.gli) {
            state.texture_slot = guest.owner_stack_page;
        } else {
            state.texture_slot = 19 + static_cast<unsigned>(context->client_active_texture_unit);
            state.texture_limit = open_gles_guest_capabilities(context->guest_capabilities).texture_units;
        }
        state.vertex_array = context->bound_vertex_array;
        const auto slots = guest.gli ? std::span<Array> { gli.slots } : std::span<Array> { legacy.slots };
        visit_arrays(*context, guest.gli, [&](unsigned slot, const auto& array) {
            if (array.enabled)
                state.arrays |= 1U << slot;
            if (array.buffer)
                state.buffered |= 1U << slot;
            else if (array.pointer) {
                const auto width = snapshot_width(array);
                auto& cache = guest.vertex_pages;
                const auto page = array.pointer >> 12;
                if (std::ranges::find(cache, page) == cache.end()) {
                    std::rotate(cache.rbegin(), cache.rbegin() + 1, cache.rend());
                    cache.front() = page;
                }
                slots[slot] =
                    Array { array.pointer, width, array.stride ? array.stride : width, 0 };
            }
        });
    }
    const auto bytes = guest.gli ? std::as_bytes(std::span { &gli, 1 })
                                 : std::as_bytes(std::span { &legacy, 1 });
    const auto shadow = bytes.first(guest.record_start()).subspan(start);
    const auto unchanged = [&] {
        return same_owner() && guest.last_enabled_ == state.enabled && live.prefix.enabled == state.enabled &&
            std::ranges::equal(shadow, cached) && std::ranges::equal(shadow, current.subspan(start));
    };
    if (state.draws) {
        auto& scratch = guest.gli ? gli.scratch_stack_page : legacy.scratch_stack_page;
        auto& second = guest.gli ? state.texture_limit : legacy.second_index_page;
        auto& third = guest.gli ? gli.third_index_page : legacy.third_index_page;
        auto& tags = guest.gli ? gli.vertex_pages : legacy.vertex_pages;
        auto slots = guest.gli ? std::span<Array> { gli.slots } : std::span<Array> { legacy.slots };
        const auto stack = guest.owner_stack_page;
        // Protection changes clear draws under this same VM lock. Try the
        // last host certificates only for a no-write hit. Never publish a
        // cached tag or trust a page number supplied by the guest.
        if (same_owner() && live.prefix.draws == 1) {
            const auto reuse = [&](std::uint32_t& tag, std::size_t offset, std::uint32_t page) {
                std::memcpy(&tag, cached.data() + (offset - start), sizeof(tag));
                return (tag & 0xfffffU) == page;
            };
            const auto scratch_offset = guest.gli ? offsetof(GliHeader, scratch_stack_page)
                                                  : offsetof(Header, scratch_stack_page);
            const auto second_offset = guest.gli ? offsetof(Prefix, texture_limit)
                                                 : offsetof(Header, second_index_page);
            const auto third_offset = guest.gli ? offsetof(GliHeader, third_index_page)
                                                : offsetof(Header, third_index_page);
            const auto tags_offset = guest.gli ? offsetof(GliHeader, vertex_pages)
                                               : offsetof(Header, vertex_pages);
            bool match = reuse(scratch, scratch_offset, stack) &&
                reuse(state.index_page, offsetof(Prefix, index_page), guest.index_pages[0]) &&
                reuse(second, second_offset, guest.index_pages[1]) &&
                reuse(third, third_offset, guest.index_pages[2]);
            for (std::size_t i = 0; match && i < tags.size(); ++i)
                match = reuse(tags[i], tags_offset + i * sizeof(tags[i]), guest.vertex_pages[i]);
            for (std::size_t i = 0; match && i < slots.size(); ++i) {
                auto& slot = slots[i];
                if (slot.pointer)
                    match = reuse(slot.readable_page,
                        offsetof(Header, slots) + i * sizeof(Array) + offsetof(Array, readable_page),
                        slot.pointer >> 12);
            }
            if (match && unchanged())
                return;
        }
        if (!lock_header())
            return;
        scratch = 0;
        if (stack > 16 && memory.accessible((stack - 1) << 12, AddressSpace::page_size,
                MemoryPermission::Read | MemoryPermission::Write)) {
            pages[count++] = (stack - 1) << 12;
            scratch = stack;
        }
        state.index_page = readable_page(guest.index_pages[0] << 12);
        second = readable_page(guest.index_pages[1] << 12);
        third = readable_page(guest.index_pages[2] << 12);
        for (auto i = slots.size(); i-- > 0;)
            if (slots[i].pointer)
                slots[i].readable_page = readable_page(slots[i].pointer);
        for (std::size_t i = 0; i < tags.size(); ++i)
            tags[i] = readable_page(guest.vertex_pages[i] << 12);
    }
    if (!lock_header())
        return;
    // mprotect consumes the guard without revoking the mapping. Recheck
    // permissions and rearm it before publishing a disabled producer again.
    if (guest.extended && state.enabled && !live.prefix.enabled) {
        if (!memory.accessible(guest.data - guest.code_size, guest.code_size,
                MemoryPermission::Read | MemoryPermission::Execute) ||
            !memory.accessible(guest.data, guest.capacity(),
                MemoryPermission::Read | MemoryPermission::Write)) {
            guest.disarm(memory);
            return;
        }
        guest.guard_producer(memory);
    }
    const auto guarded = std::span { pages }.first(count);
    if (unchanged() && std::ranges::equal(guarded, guest.last_guarded_pages_))
        return;
    const bool update_owner = guest.gli && !same_owner();
    guest.last_header_valid_ = false;
    if (update_owner && (!memory.write32(guest.data, guest.owner_tls) ||
            !memory.write32(guest.data + 4, guest.owner_context)))
        return;
    state.generation = ++guest.generation;
    if (!memory.copy_to_user(guest.data + start, shadow) ||
        (live.prefix.enabled != state.enabled && !memory.write32(guest.data + offsetof(Prefix, enabled), state.enabled))) {
        guest.owner_retired = true;
        return;
    }
    memory.guard_readable_pages(guest.mapping, guest.data + offsetof(Prefix, draws), guarded);
    std::ranges::copy(shadow, cached.begin());
    guest.last_header_size_ = static_cast<std::uint32_t>(shadow.size());
    guest.last_owner_tls_ = guest.owner_tls;
    guest.last_owner_context_ = guest.owner_context;
    guest.last_enabled_ = state.enabled;
    guest.last_guarded_pages_.assign(guarded.begin(), guarded.end());
    guest.last_header_valid_ = true;
}

std::size_t OpenGlesHle::draw_issuer(UserlandHleCall& call) const
{
    return guest_draw_ ? guest_->owner_processor : call.cpu().processor_id();
}

// Decode from the host's actual array state, never from the writable ARM
// shadow. An absent, truncated or surplus snapshot cannot become a live read.
bool OpenGlesHle::GuestDraw::decode(const ContextState& context, bool indexed,
    std::span<const std::uint32_t> words, bool gli)
{
    auto payload = std::as_bytes(words.subspan(indexed ? 4 : 3));
    if (payload.size() > max_snapshot || !supported_arrays(context))
        return false;
    first = indexed ? 0 : words[1];
    auto vertices = indexed ? 0U : words[2];
    if (indexed && !context.vertex_arrays().bound_element_array_buffer) {
        const auto size = gli && words[2] == gles_abi::unsigned_int ? 4U :
            words[2] == gles_abi::unsigned_short ? 2U : 1U;
        if (!words[1] || words[1] > (gli ? max_indices : 256U) || words[3] ||
            (size == 1 && words[2] != gles_abi::unsigned_byte))
            return false;
        const auto bytes = words[1] * size;
        const auto padded = (bytes + 3U) & ~3U;
        if (payload.size() < padded)
            return false;
        indices = payload.first(bytes);
        payload = payload.subspan(padded);
        // A VBO-only record has no vertex payload. Leave vertices zero
        // so any enabled client array still rejects a missing snapshot.
        if (!payload.empty()) {
            first = UINT32_MAX;
            unsigned last = 0;
            const auto scan = [&]<unsigned step>() {
                for (unsigned i = 0; i < bytes; i += step) {
                    auto index = std::to_integer<unsigned>(indices[i]);
                    if constexpr (step >= 2)
                        index |= std::to_integer<unsigned>(indices[i + 1]) << 8;
                    if constexpr (step == 4)
                        index |= std::to_integer<unsigned>(indices[i + 2]) << 16 |
                                 std::to_integer<unsigned>(indices[i + 3]) << 24;
                    first = std::min(first, index);
                    last = std::max(last, index);
                }
            };
            if (size == 4)
                scan.template operator()<4>();
            else if (size == 2)
                scan.template operator()<2>();
            else
                scan.template operator()<1>();
            if (last > UINT16_MAX)
                return false;
            vertices = last - first + 1;
        }
    }
    bool valid = true, has_buffered = false;
    visit_arrays(context, gli, [&](unsigned, const auto& array) {
        if (!array.enabled)
            return;
        if (array.buffer) {
            has_buffered = true;
            return;
        }
        const auto width = snapshot_width(array);
        const auto stride = array.stride ? array.stride : width;
        if (!width || !vertices || vertices > (gli ? max_vertices : 64U) || first > UINT16_MAX ||
            stride < width || stride > 256 || (stride & 3) || (array.pointer & 3) ||
            array.pointer < 0x10000 || width * vertices > GuestFrontend::max_payload ||
            width * vertices > payload.size() ||
            array.pointer > UINT32_MAX - (first + vertices - 1) * stride - (width - 1)) {
            valid = false;
            return;
        }
        inputs[count++] = { array.pointer, stride, width, payload.first(width * vertices) };
        payload = payload.subspan(width * vertices);
    });
    return valid && payload.empty() && (count || has_buffered);
}

std::span<const std::byte> OpenGlesHle::GuestDraw::vertex(
    const ContextState::ArrayPointer& array, std::uint32_t index,
    std::uint32_t width, std::uint32_t vertices) const
{
    if (index < first || index - first >= max_vertices ||
        vertices > max_vertices - (index - first))
        return {};
    const auto stride = array.stride ? array.stride : width;
    for (const auto& input : std::span { inputs }.first(count)) {
        if (input.pointer == array.pointer && input.stride == stride &&
            input.width == width && (index - first + vertices) * width <= input.bytes.size())
            return input.bytes.subspan((index - first) * width, vertices * width);
    }
    return {};
}

bool OpenGlesHle::retire_guest_frontend(UserlandHleCall& call)
{
    if (!guest_ || !guest_->attempted)
        return true;
    auto& guest = *guest_;
    auto& memory = call.memory();
    const AddressSpace::ExclusiveAccess access { memory };
    // A preempted producer owns its cursor until publication completes.
    // Do not install a second dispatch path while it can still publish.
    if (guest.mapping.valid() &&
        (memory.read32(guest.data + offsetof(Prefix, publication_busy)) != 0U ||
            !memory.accessible(guest.data, sizeof(Header), MemoryPermission::Write)))
        return false;
    if (!drain_guest_records(memory, &call))
        return false;
    if (guest.mapping.valid() &&
        memory.read32(guest.data + offsetof(Prefix, write_offset)) != guest.host_read_offset)
        return false;
    guest.disarm(memory);
    if (guest.mapping.valid())
        return false;
    // GLI decodes the original wrappers and resumes them past their SVC.
    // Restore the entire Thumb literal before either operation. Leave the
    // disabled producer mapped for threads preempted in its prologue.
    if (!guest.patches.empty() && !call.restore_arm_frontend(guest.patches))
        return false;
    guest.patches.clear();
    return true;
}

OpenGlesHle::Handler OpenGlesHle::GuestRetry::retain(OpenGlesHle& owner) const
{
    if (!handler)
        return {};
    if (!through_gate)
        return *handler;
    return [&owner, next = *handler](UserlandHleCall& resumed) {
        owner.enter_graphics_call(resumed, next);
    };
}

bool OpenGlesHle::drain_guest_records(AddressSpace& memory,
    UserlandHleCall* call, GuestRetry retry)
{
    neutral_drain = {};
    if (!guest_)
        return true;
    auto& guest = *guest_;
    if (!guest.waiting.expired()) {
        if (call && retry.handler)
            call->suspend_for_host([wait = guest.waiting] { return wait.expired(); },
                retry.retain(*this));
        return false;
    }
    // A cancelled sibling drops its wait token, but the draw and its
    // unconsumed suffix still precede any newly published ring bytes.
    const bool resumed = !guest.records.empty();
    if (resumed && !replay_guest_records(memory, call, retry))
        return false;
    if (!guest.mapping.valid())
        return true;
    Prefix header;
    if (!memory.copy_out(guest.data, std::as_writable_bytes(std::span { &header, 1 })
            .first(offsetof(Prefix, has_program))))
        return false;
    if (!guest.gli && call && !header.publication_busy &&
        !guest.owner_retired && call->cpu().processor_id() == guest.owner_processor) {
        const auto page = call->cpu().registers()[13] / AddressSpace::page_size;
        guest.owner_stack_page = page;
        if (!header.owner_tls && header.owner_stack_page != page) {
            const AddressSpace::ExclusiveAccess access { memory };
            if (guest.mapping.valid())
                memory.write32(guest.data + offsetof(Prefix, owner_stack_page), page);
        }
    }
    const auto begin = guest.host_read_offset;
    const auto end = header.write_offset;
    if (end < begin || end > guest.capacity() || end % 4) {
        guest.disarm(memory);
        set_gl_error(guest.owner_processor, gles_abi::invalid_operation);
        return false;
    }
    const bool recycle = !header.publication_busy && end != guest.record_start() &&
        (end >= guest.capacity() / 2 ||
            (call && (call->symbol() == "_IOMobileFramebufferSwapEnd" ||
                call->symbol() == "_glFlush" || call->symbol() == "_glFinish" ||
                call->symbol() == "-[EAGLContext presentRenderbuffer:]" ||
                call->symbol() == "-[EAGLContext presentRenderbuffer:atTime:]")));
    if (end != begin || recycle) {
        const AddressSpace::ExclusiveAccess access { memory };
        if (!guest.mapping.valid())
            return true;
        if (end != begin) {
            guest.records.resize((end - begin) / 4);
            if (!memory.copy_out(guest.data + begin,
                    std::as_writable_bytes(std::span { guest.records }))) {
                guest.records.clear();
                return false;
            }
            guest.host_read_offset = end;
        }
        // A peer can publish after the prefix copy. Recheck both fields
        // under the same lock as the snapshot before recycling its bytes.
        const auto cursor = guest.data + static_cast<std::uint32_t>(offsetof(Prefix, write_offset));
        if (recycle && memory.read32(guest.data + offsetof(Prefix, publication_busy)) == 0 &&
            memory.read32(cursor) == end && memory.write32(cursor, guest.record_start()))
            guest.host_read_offset = guest.record_start();
    }
    const bool complete = end == begin || replay_guest_records(memory, call, retry);
    if (resumed || !complete)
        neutral_drain = {};
    return complete;
}

bool OpenGlesHle::replay_guest_records(AddressSpace& memory,
    UserlandHleCall* call, GuestRetry retry)
{
    auto& guest = *guest_;
    const auto malformed = [&] {
        guest.disarm(memory);
        set_gl_error(guest.owner_processor, gles_abi::invalid_operation);
        return false;
    };
    const auto suspend = [&] {
        auto token = std::make_shared<int>();
        guest.waiting = token;
        // A resumed batch owns its copied inputs even after an unmap. Never
        // write through a revoked observation into replacement guest memory.
        guest.disable_draws(memory);
        call->suspend_for_host(guest.pending.ready,
            [this, token, next = retry.retain(*this)](UserlandHleCall& outer) {
                if (guest_ && guest_->waiting.lock() == token) {
                    guest_->waiting.reset();
                    if (!replay_guest_records(outer.memory(), &outer, { &next, false }))
                        return;
                }
                if (next)
                    next(outer);
            }, guest.pending.ticket);
        return false;
    };
    if (call && guest.pending.ready && !guest.pending.ready())
        return suspend();
    auto resume = std::exchange(guest.pending, {}).resume;
    auto* context = guest_context();
    // Classify the two wire directories once. Fixed setters need only a
    // registration check and an exact length match before direct dispatch.
    enum class Kind : std::uint8_t { Fixed, Uniform, Matrix, Fog, TexEnv, Draw };
    using Scalar = GlesProgramState::Scalar;
    struct Record {
        GuestFrontend::Command command;
        Kind kind;
        std::uint8_t width {};
        bool integer {};
        bool neutral {};
    };
    constexpr auto classify = [](const GuestFrontend::Command& cmd) {
        auto kind = Kind::Fixed;
        const bool uniform = cmd.symbol.starts_with("_glUniform");
        if (uniform && cmd.symbol.ends_with('v'))
            kind = cmd.symbol.starts_with("_glUniformMatrix") ? Kind::Matrix : Kind::Uniform;
        else if (cmd.apply == &OpenGlesHle::set_tex_envfv)
            kind = Kind::TexEnv;
        else if (cmd.symbol == "_glFogfv")
            kind = Kind::Fog;
        else if (cmd.symbol == "_glDrawArrays" || cmd.symbol == "_glDrawElements")
            kind = Kind::Draw;
        Record record { cmd, kind };
        record.neutral = neutral_setter(cmd.symbol);
        if (uniform) {
            const auto suffix = cmd.symbol.size() - (kind == Kind::Fixed ? 2 : 3);
            record.width = static_cast<std::uint8_t>(cmd.symbol[suffix] - '0');
            record.integer = cmd.symbol[suffix + 1] == 'i';
        }
        return record;
    };
    static constexpr auto gli = [=] {
        std::array<Record, std::size(GuestFrontend::gli_commands)> table {};
        std::ranges::transform(GuestFrontend::gli_commands, table.begin(), classify);
        return table;
    }();
    static constexpr auto legacy = [=] {
        std::array<Record, GuestFrontend::command_count> table {};
        auto next = std::ranges::transform(GuestFrontend::commands, table.begin(), classify).out;
        std::ranges::transform(GuestFrontend::extensions, next, classify);
        return table;
    }();
    const auto directory = guest.gli ? std::span<const Record> { gli }
        : std::span<const Record> { legacy }.first(
            guest.extended ? legacy.size() : std::size(GuestFrontend::commands));
    GuestDraw snapshot;
    const auto neutral_boundary = [&] {
        const auto symbol = call->symbol();
        if (symbol == "_gliSetInteger")
            return call->argument(0) == guest.owner_context &&
                call->argument(1) != eagl_gli::iosurface_attachment &&
                call->argument(1) != eagl_gli::iosurface_orientation;
        return call->prefix_argument(0) == guest.owner_context &&
            (neutral_setter(symbol) || symbol == "_glGetError" ||
                symbol == "_glGenTextures" || symbol == "_glGenBuffers" ||
                symbol == "_glGenFramebuffers" || symbol == "_glGenFramebuffersOES");
    };
    bool neutral = guest.gli && context && retry.through_gate && call && !resume &&
        !guest.pending_offset && guest.last_header_valid_ && !sync_lease_ && neutral_boundary();
    while (guest.pending_offset < guest.records.size()) {
        const auto records = std::span<const std::uint32_t> { guest.records }.subspan(guest.pending_offset);
        const auto opcode = records.front() >> 16;
        const auto bytes = records.front() & 0xffffU;
        if (opcode >= directory.size() || (guest.gli && !guest.registrations[opcode]) ||
            bytes < 4 || bytes % 4 || bytes > records.size_bytes())
            return malformed();
        const auto& record = directory[opcode];
        neutral = neutral && record.neutral;
        const auto& command = record.command;
        const auto kind = record.kind;
        const auto data = records.subspan(1, bytes / 4 - 1);
        auto words = command.words;
        const bool draw_command = kind == Kind::Draw;
        if (kind != Kind::Fixed) {
            if (kind == Kind::Matrix || kind == Kind::Uniform) {
                const unsigned prefix = kind == Kind::Matrix ? 3 : 2;
                const auto components = words - prefix;
                if (data.size() < prefix || !data[1] || data[1] > 128 / components ||
                    (kind == Kind::Matrix && data[2]))
                    return malformed();
                words = prefix + data[1] * components;
            } else if (kind == Kind::TexEnv && data.size() >= 2 &&
                data[1] == gles_abi::texture_environment_color)
                words = 6;
            else if (kind == Kind::Fog && (data.empty() || data[0] != 0xb66U))
                return malformed();
        }
        if (draw_command ? data.size() < words || data.size() > words + max_snapshot / 4
                         : data.size() != words)
            return malformed();
        if (context && (record.width || command.apply)) {
            const StateCall state { guest.owner_processor, context, command.symbol, nullptr, data };
            if (record.width)
                set_uniform(state, context->uniform_program(), 0,
                    record.integer ? Scalar::Int : Scalar::Float,
                    kind == Kind::Matrix ? record.width : 1U, record.width, kind != Kind::Fixed);
            else
                (this->*command.apply)(state);
        } else if (context && call) {
            // Thread teardown cancels unsubmitted work. Every live boundary,
            // including GLI retirement, uses the normal graphics store gate.
            const bool indexed = words == 4;
            snapshot.count = 0;
            snapshot.indices = {};
            if (draw_command && !snapshot.decode(*context, indexed, data, guest.gli)) {
                set_gl_error(guest.owner_processor, gles_abi::invalid_operation);
            } else {
                auto nested = call->frontend_command(command.symbol, data.first(words), guest.owner_context);
                struct Scope {
                    const GuestDraw*& current;
                    ~Scope() { current = nullptr; }
                } scope { guest_draw_ };
                guest_draw_ = &snapshot;
                if (!draw_command && !resume) {
                    if (!dispatch_hle_->replay_setter(nested, guest.registrations[opcode]))
                        return malformed();
                } else if (resume)
                    resume(nested);
                else
                    await_graphics_call(nested, [this, indexed](UserlandHleCall& ready) {
                        draw(ready, indexed);
                    });
                resume = {};
                if (nested.has_pending_completion()) {
                    // Keep readiness and the exact continuation with the batch.
                    // A draw may already own submitted work and cannot restart.
                    guest.pending = nested.take_host_wait();
                    return suspend();
                }
            }
        }
        guest.pending_offset += bytes / 4;
    }
    if (neutral)
        neutral_drain = { call, this, guest.generation, guest.host_read_offset };
    guest.records.clear();
    guest.pending_offset = 0;
    return true;
}

void OpenGlesHle::inherit_guest_frontend(const OpenGlesHle& parent,
    std::size_t parent_processor, AddressSpace& memory)
{
    guest_ = parent.guest_;
    if (!guest_)
        return;
    guest_->last_header_valid_ = false;
    guest_->header_guard = {};
    if (!guest_->mapping.valid())
        return;
    const AddressSpace::ExclusiveAccess access { memory };
    guest_->observe(memory);
    if (!guest_->mapping.valid()) {
        guest_->disarm(memory);
        return;
    }
    if (parent_processor == parent.guest_->owner_processor || (guest_->gli && !guest_->owner_context)) {
        guest_->owner_processor = 0;
        // Mapping observations are local to each address space. Rebuild
        // the child's page certificates at its first live boundary.
        memory.write32(guest_->data + offsetof(Prefix, draws), 0);
        // No sibling can finish an interrupted publication in the child.
        memory.write32(guest_->data + offsetof(Prefix, publication_busy), 0);
        return;
    }
    guest_->disarm(memory);
}

void OpenGlesHle::GuestFrontend::disarm(AddressSpace& memory)
{
    last_header_valid_ = false;
    owner_retired = true;
    owner_context = owner_host_context = owner_tls = 0;
    waiting.reset();
    pending = {};
    pending_offset = 0;
    records.clear();
    const std::array<std::uint32_t, 3> disarmed { };
    // Drop the queue observation only after the ARM producer is disabled.
    // A failed write must keep register batching excluded.
    const AddressSpace::ExclusiveAccess access { memory };
    if ((extended ? header_guard : mapping).valid() &&
        !memory.copy_to_user(data, std::as_bytes(std::span { disarmed })))
        return;
    mapping = {};
    header_guard = {};
}
} // namespace ilemu
