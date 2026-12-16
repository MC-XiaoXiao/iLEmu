// SPDX-License-Identifier: MPL-2.0
#include "kernel/opengles_hle.hpp"

#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "opengles_dispatch_hle.hpp"

namespace ilemu {
namespace {
    struct Header {
        std::uint32_t owner_tls, owner_stack_page, enabled, publication_busy;
        std::uint32_t write_offset, has_program, reserved[2];
    };
    struct Page {
        Header header;
        std::uint32_t records[1016];
    };
    static_assert(offsetof(Header, owner_tls) == 0 &&
                  offsetof(Header, owner_stack_page) == 4 &&
                  offsetof(Header, enabled) == 8 &&
                  offsetof(Header, publication_busy) == 12 &&
                  offsetof(Header, write_offset) == 16 &&
                  offsetof(Header, has_program) == 20 &&
                  offsetof(Header, reserved) == 24 &&
                  offsetof(Page, records) == 32 && sizeof(Page) == 4096 &&
                  sizeof(Page) == AddressSpace::page_size);

#ifdef __ANDROID__
    constexpr std::uint8_t guest_code[] {
#include "gles_guest.inc"
    };
    static_assert(sizeof(guest_code) <= AddressSpace::page_size);
#endif
} // namespace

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
        { "_glUniform1i", 2, &OpenGlesHle::set_uniform_scalar },
        { "_glUniform1f", 2, &OpenGlesHle::set_uniform_scalar },
        { "_glUniform4f", 5, &OpenGlesHle::set_uniform_scalar },
        { "_glVertexAttribPointer", 6, &OpenGlesHle::set_attribute_pointer },
        { "_glVertexAttrib4f", 5, &OpenGlesHle::set_current_attribute },
        { "_glUniform1fv", 3, &OpenGlesHle::set_uniform_data },
        { "_glUniform2fv", 4, &OpenGlesHle::set_uniform_data },
        { "_glUniform3fv", 5, &OpenGlesHle::set_uniform_data },
        { "_glUniform4fv", 6, &OpenGlesHle::set_uniform_data },
        { "_glUniformMatrix3fv", 12, &OpenGlesHle::set_uniform_data },
        { "_glUniformMatrix4fv", 19, &OpenGlesHle::set_uniform_data },
    };

std::string_view OpenGlesHle::GuestFrontend::install(UserlandHleCall& call)
{
    attempted = true;
#ifdef __ANDROID__
    static_assert(sizeof(Header) == header_size);
    Header initial { };
    initial.owner_tls = call.cpu().cthread_self().value_or(0);
    initial.owner_stack_page =
        call.cpu().registers()[13] / AddressSpace::page_size;
    initial.write_offset = header_size;
    owner_processor = call.cpu().processor_id();
    std::array<std::string_view, std::size(commands)> symbols;
    for (std::size_t i = 0; i < symbols.size(); ++i)
        symbols[i] = commands[i].symbol;
    const auto bytes = std::as_bytes(std::span { &initial, 1 });
    std::string_view failed_symbol;
    std::size_t installed = 0;
    const auto address = call.install_arm_frontend(
        symbols, guest_code, bytes, &failed_symbol, true, &installed);
    if (!address)
        return failed_symbol.empty() ? "install" : failed_symbol;
    data = *address;
    mapping = call.memory().observe_mapping(data, AddressSpace::page_size);
    call.output().write("[native-a32] GLES guest state pid=" +
                        std::to_string(call.process_id()) + " installed=" +
                        std::to_string(installed) + "\n");
    return {};
#else
    static_cast<void>(call);
    return "platform";
#endif
}

OpenGlesHle::ContextState* OpenGlesHle::guest_context()
{
    if (guest_->owner_retired || dispatch_hle_->uses_context_first_dispatch())
        return nullptr;
    const auto owner = threads_.find(guest_->owner_processor);
    if (owner == threads_.end() || !owner->second.context)
        return nullptr;
    const auto context = contexts_.find(owner->second.context);
    if (context == contexts_.end())
        return nullptr;
    const auto api = context->second.client_api;
    return api == 1U || api == 2U ? &context->second : nullptr;
}

bool OpenGlesHle::has_linked_program(const ContextState* context) const
{
    if (!context || !context->current_program)
        return false;
    const auto* program = programs_.program(context->current_program);
    return program && program->linked;
}

void OpenGlesHle::sync_guest_frontend(AddressSpace& memory)
{
    if (!guest_ || !guest_->mapping.valid())
        return;
    const auto* context = guest_context();
    const std::uint32_t enabled = context ? 1U : 0U;
    const std::uint32_t has_program = has_linked_program(context);
    if (!memory.copy_to_user(guest_->data + offsetof(Header, has_program),
            std::as_bytes(std::span { &has_program, 1 })) ||
        !memory.copy_to_user(guest_->data + offsetof(Header, enabled),
            std::as_bytes(std::span { &enabled, 1 })))
        guest_->owner_retired = true;
}

void OpenGlesHle::drain_guest_frontend(UserlandHleCall& call)
{
    drain_guest_records(call.memory(), &call);
}

void OpenGlesHle::drain_guest_records(
    AddressSpace& memory, UserlandHleCall* call)
{
    if (!guest_ || !guest_->mapping.valid())
        return;
    auto& guest = *guest_;
    Header header;
    if (!memory.copy_out(
            guest.data, std::as_writable_bytes(std::span { &header, 1 })))
        return;
    auto* context = guest_context();
    // A TLS-less owner traps once when its stack crosses a page boundary.
    if (call && !header.publication_busy && !header.owner_tls &&
        !guest.owner_retired &&
        call->cpu().processor_id() == guest.owner_processor &&
        !call->cpu().cthread_self().value_or(0)) {
        const auto stack_page =
            call->cpu().registers()[13] / AddressSpace::page_size;
        if (header.owner_stack_page != stack_page)
            memory.write32(
                guest.data + offsetof(Header, owner_stack_page), stack_page);
    }
    const auto begin = guest.host_read_offset;
    const auto end = header.write_offset;
    if (end < begin || end > sizeof(Page) || end % 4)
        return;
    if (end > begin && context) {
        std::array<std::uint32_t, std::size(Page { }.records)> buffer;
        auto records = std::span { buffer }.first((end - begin) / 4);
        if (!memory.copy_out(
                guest.data + begin, std::as_writable_bytes(records)))
            return;
        while (!records.empty()) {
            const auto opcode = records.front() >> 16;
            const auto bytes = records.front() & 0xffffU;
            if (opcode >= std::size(GuestFrontend::commands) ||
                bytes > records.size_bytes())
                break;
            const auto& command = GuestFrontend::commands[opcode];
            auto words = command.words;
            if (command.apply == &OpenGlesHle::set_tex_envfv &&
                records.size() >= 3 &&
                records[2] == gles_abi::texture_environment_color)
                words = 6;
            if (bytes != (words + 1) * 4)
                break;
            (this->*command.apply)({ guest.owner_processor, context,
                command.symbol, nullptr, records.subspan(1, words) });
            records = records.subspan(words + 1);
        }
    }
    // A producer may have cleared has_program ahead of publishing UseProgram(0).
    if (!header.publication_busy &&
        (header.enabled != (context ? 1U : 0U) ||
            header.has_program != has_linked_program(context)))
        sync_guest_frontend(memory);
    // Reclaim the consumed prefix only in the last KiB. A preempted
    // producer may still hold the old write cursor in a register.
    guest.host_read_offset = end;
    if (!header.publication_busy && end >= sizeof(Page) - 1024U &&
        memory.copy_to_user(guest.data + offsetof(Header, write_offset),
            std::as_bytes(std::span { &GuestFrontend::header_size, 1 })))
        guest.host_read_offset = GuestFrontend::header_size;
}

void OpenGlesHle::inherit_guest_frontend(const OpenGlesHle& parent,
    std::size_t parent_processor, AddressSpace& memory)
{
    guest_ = parent.guest_;
    if (!guest_ || !guest_->mapping.valid())
        return;
    guest_->mapping =
        memory.observe_mapping(guest_->data, AddressSpace::page_size);
    if (parent_processor == parent.guest_->owner_processor) {
        guest_->owner_processor = 0;
        return;
    }
    guest_->disarm(memory);
}

void OpenGlesHle::GuestFrontend::disarm(AddressSpace& memory)
{
    owner_retired = true;
    const std::array<std::uint32_t, 3> disarmed { };
    // Drop the queue observation only after the ARM producer is disabled.
    // A failed write must keep register batching excluded.
    if (mapping.valid() &&
        memory.copy_to_user(data, std::as_bytes(std::span { disarmed })))
        mapping = { };
}
} // namespace ilemu
