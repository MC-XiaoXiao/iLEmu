// SPDX-License-Identifier: MPL-2.0
#include "kernel/opengles_hle.hpp"

#include "foundation/cpu.hpp"
#include "foundation/output.hpp"
#include "opengles_dispatch_hle.hpp"

#include <bit>
#include <ranges>
#include <utility>

namespace ilemu {
namespace {
    // Keep each attribute within GuestFrontend::max_payload (16 float4s).
    // QuartzCore packs 44 enabled bytes per vertex plus ushort indices.
    constexpr unsigned max_vertices = 16;
    constexpr unsigned max_indices = 64;
    constexpr unsigned max_snapshot = 44 * max_vertices + 2 * max_indices;

    // Slots 0..7 are ES2 attributes, 8..10 vertex/normal/color and
    // 11..18 the per-client-texture-unit coordinates. ARM walks high to low.
    struct Array {
        std::uint32_t pointer, width, stride, readable_page;
    };
    struct Header {
        std::uint32_t owner_tls, owner_stack_page, enabled, publication_busy;
        std::uint32_t write_offset, has_program, draws, arrays, buffered;
        std::uint32_t array_buffer, element_buffer, texture_slot, texture_limit;
        std::uint32_t index_page, generation, vertex_array;
        std::array<Array, 19> slots;
    };
    static_assert(offsetof(Header, write_offset) == 16 &&
                  offsetof(Header, draws) == 24 &&
                  offsetof(Header, array_buffer) == 36 &&
                  offsetof(Header, index_page) == 52 &&
                  offsetof(Header, slots) == 64 && sizeof(Array) == 16);
    static_assert(gles_abi::maximum_vertex_attributes >= 8 &&
                  gles_abi::programmable_texture_unit_count == 8);

    // The producer has eight generic slots and no per-instance or OES
    // palette/point-size inputs. Keep these draws on the live path.
    bool supported_arrays(const auto& context)
    {
        const auto& arrays = context.vertex_arrays();
        if (arrays.point_size_array.enabled || arrays.matrix_index_array.enabled ||
            arrays.weight_array.enabled)
            return false;
        for (const auto& [index, array] : arrays.generic_arrays)
            if ((index >= 8 && array.enabled) || array.divisor)
                return false;
        return true;
    }

    void visit_arrays(const auto& context, auto visit)
    {
        const auto& arrays = context.vertex_arrays();
        for (auto i = arrays.texture_arrays.size(); i-- > 0;)
            visit(static_cast<unsigned>(11 + i), arrays.texture_arrays[i]);
        visit(10, arrays.color_array);
        visit(9, arrays.normal_array);
        visit(8, arrays.vertex_array);
        for (const auto& [index, array] : std::views::reverse(arrays.generic_arrays))
            if (index < 8)
                visit(index, array);
    }

    std::uint32_t snapshot_width(const auto& array)
    {
        if (!array.size || array.size > 4)
            return 0;
        if (array.type == gles_abi::float_type || array.type == gles_abi::fixed)
            return 4 * array.size;
        if ((array.type == gles_abi::short_type || array.type == gles_abi::unsigned_short) &&
            (array.size == 2 || array.size == 4))
            return 2 * array.size;
        if (array.type == gles_abi::unsigned_byte && array.size == 4)
            return 4;
        return 0;
    }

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

constexpr OpenGlesHle::GuestFrontend::Command
    OpenGlesHle::GuestFrontend::extensions[] {
        { "_glUniformMatrix2fv", 7, &OpenGlesHle::set_uniform_data },
        { "_glUniform2f", 3, &OpenGlesHle::set_uniform_scalar },
        { "_glUniform3f", 4, &OpenGlesHle::set_uniform_scalar },
        { "_glBindFramebuffer", 2, &OpenGlesHle::set_bind_framebuffer },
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

std::string_view OpenGlesHle::GuestFrontend::install(
    UserlandHleCall& call, std::span<const std::uint8_t> code)
{
    attempted = true;
    if (code.empty())
        return "platform";
    static_assert(sizeof(Header) == draw_header_size && offsetof(Header, buffered) == header_size);
    Header initial { };
    initial.owner_tls = call.cpu().cthread_self().value_or(0);
    initial.owner_stack_page =
        call.cpu().registers()[13] / AddressSpace::page_size;
    initial.write_offset = host_read_offset = record_start();
    owner_processor = call.cpu().processor_id();
    std::array<std::string_view, command_count> symbols;
    for (std::size_t i = 0; i < symbols.size(); ++i)
        symbols[i] = command(i).symbol;
    const auto directory = std::span { symbols }.first(extended ? command_count : std::size(commands));
    const auto bytes = std::as_bytes(std::span { &initial, 1 }).first(record_start());
    std::string_view failed_symbol;
    const auto address = call.install_arm_frontend(
        directory, code, bytes, &failed_symbol, true, nullptr, &patches,
        capacity() / AddressSpace::page_size);
    if (!address)
        return failed_symbol.empty() ? "install" : failed_symbol;
    data = *address;
    mapping = call.memory().observe_mapping(data, capacity());
    call.output().write("[native-a32] GLES guest state pid=" +
                        std::to_string(call.process_id()) + " installed=" +
                        std::to_string(patches.size()) + " skipped=" +
                        std::to_string(directory.size() - patches.size()) + "\n");
    return {};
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
    if (!context)
        return false;
    const auto* program = programs_.program(context->uniform_program());
    return program && program->linked;
}

void OpenGlesHle::finish_guest_call(UserlandHleCall& call)
{
    if (!guest_ || !guest_->mapping.valid())
        return;
    // A live mutation may be waiting for a previous writer. Publish the
    // resulting bindings only after its last host continuation has run.
    if (call.has_pending_completion()) {
        call.memory().write32(guest_->data + offsetof(Header, draws), 0);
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
    sync_guest_frontend(call.memory());
}

void OpenGlesHle::sync_guest_frontend(AddressSpace& memory)
{
    // GLI dispatch has no ARM queue to publish. Recheck the observation
    // under the memory lock before touching a live header.
    if (!guest_ || !guest_->mapping.valid() || !guest_->records.empty())
        return;
    const AddressSpace::ExclusiveAccess access { memory };
    if (!guest_->mapping.valid() ||
        memory.read32(guest_->data + offsetof(Header, publication_busy)) != 0U)
        return;
    // Only overwrite the shadow when all published setters have been applied.
    // A peer can enter the host while the owner is still in its ARM prologue.
    const auto cursor = guest_->data + offsetof(Header, write_offset);
    const auto published = memory.read32(cursor);
    if (published != guest_->host_read_offset) {
        // A freshly mapped, disabled queue can have a zeroed prefix.
        if (published != 0U || guest_->host_read_offset != guest_->record_start() ||
            memory.read32(guest_->data + offsetof(Header, enabled)) != 0U ||
            !memory.write32(cursor, guest_->host_read_offset))
            return;
    }
    const auto* context = guest_context();
    Header state {};
    // One index tag and one per client array, each covering up to two pages.
    std::array<std::uint32_t, 2 * (1 + Header {}.slots.size())> pages;
    std::size_t count = 0;
    // Interleaved attributes usually share a page. The exclusive scope keeps
    // its permission certificate valid through this header publication.
    std::uint32_t last_tag = 0;
    const auto readable_page = [&](std::uint32_t address) -> std::uint32_t {
        constexpr auto page = AddressSpace::page_size;
        const auto base = address & ~(page - 1U);
        if (!state.draws || address < 0x10000)
            return 0;
        if ((last_tag & 0x7fffffffU) == address / page)
            return last_tag;
        if (!memory.accessible(base, page, MemoryPermission::Read))
            return 0;
        pages[count++] = base;
        // A fixed stack allocation can straddle the same boundary every frame.
        // Bit 31 authorizes the following page only if it was also checked.
        const bool next = base <= UINT32_MAX - page &&
            memory.accessible(base + page, page, MemoryPermission::Read);
        if (next)
            pages[count++] = base + page;
        last_tag = (address / page) | (next ? 0x80000000U : 0U);
        return last_tag;
    };
    state.enabled = context ? (guest_->extended ? 2U : 1U) : 0U;
    state.has_program = has_linked_program(context);
    state.generation = ++guest_->generation;
    if (context && guest_->extended) {
        const auto surface = surfaces_.find(threads_.at(guest_->owner_processor).draw_surface);
        const bool pixmap = surface != surfaces_.end() && surface->second.backing_identifier;
        // Submitted draws already own their inputs. Replay enters the usual
        // dependency/target gate for each draw, including across FBO binds.
        state.draws = jit_draws_ && renderer_lifetime_->active() &&
            !(sync_lease_ && !sync_lease_->consumed) && !program_flush_failed_ &&
            !pixmap && supported_arrays(*context);
        state.array_buffer = context->bound_array_buffer;
        state.element_buffer = context->vertex_arrays().bound_element_array_buffer;
        state.texture_slot = 11 + static_cast<unsigned>(context->client_active_texture_unit);
        state.texture_limit = open_gles_guest_capabilities(context->guest_capabilities).texture_units;
        state.index_page = readable_page(guest_->index_page << 12);
        state.vertex_array = context->bound_vertex_array;
        visit_arrays(*context, [&](unsigned slot, const auto& array) {
            if (array.enabled)
                state.arrays |= 1U << slot;
            if (array.buffer)
                state.buffered |= 1U << slot;
            else if (array.pointer) {
                const auto width = snapshot_width(array);
                state.slots[slot] = { array.pointer, width, array.stride ? array.stride : width,
                    readable_page(array.pointer) };
            }
        });
    }
    const auto bytes = std::as_bytes(std::span { &state, 1 });
    constexpr auto start = offsetof(Header, has_program);
    if (!memory.copy_to_user(guest_->data + start, bytes.first(guest_->record_start()).subspan(start)) ||
        !memory.write32(guest_->data + offsetof(Header, enabled), state.enabled))
        guest_->owner_retired = true;
    else
        memory.guard_readable_pages(guest_->mapping, guest_->data + offsetof(Header, draws),
            std::span { pages }.first(count));
}

std::size_t OpenGlesHle::draw_issuer(UserlandHleCall& call) const
{
    return guest_draw_ ? guest_->owner_processor : call.cpu().processor_id();
}

// Decode from the host's actual array state, never from the writable ARM
// shadow. An absent, truncated or surplus snapshot cannot become a live read.
bool OpenGlesHle::GuestDraw::decode(const ContextState& context, bool indexed,
    std::span<const std::uint32_t> words)
{
    auto payload = std::as_bytes(words.subspan(indexed ? 4 : 3));
    if (payload.size() > max_snapshot || !supported_arrays(context))
        return false;
    first = indexed ? 0 : words[1];
    auto vertices = indexed ? 0U : words[2];
    if (indexed && !context.vertex_arrays().bound_element_array_buffer) {
        const auto size = words[2] == gles_abi::unsigned_short ? 2U : 1U;
        if (!words[1] || words[1] > max_indices || words[3] ||
            (size == 1 && words[2] != gles_abi::unsigned_byte))
            return false;
        const auto bytes = words[1] * size;
        const auto padded = (bytes + 3U) & ~3U;
        if (payload.size() < padded)
            return false;
        indices = payload.first(bytes);
        payload = payload.subspan(padded);
        unsigned mask = 0;
        for (unsigned i = 0; i < bytes; i += size) {
            auto index = std::to_integer<unsigned>(indices[i]);
            if (size == 2)
                index |= std::to_integer<unsigned>(indices[i + 1]) << 8;
            // VBO-only draws need no client vertex range. Their indices may
            // address any part of the captured buffers, even sparse offsets.
            if (index >= max_vertices) {
                mask = 0;
                break;
            }
            mask |= 1U << index;
        }
        vertices = static_cast<unsigned>(std::bit_width(mask));
        if (mask != (1U << vertices) - 1)
            vertices = 0;
    }
    bool valid = true, has_buffered = false;
    visit_arrays(context, [&](unsigned, const auto& array) {
        if (!array.enabled)
            return;
        if (array.buffer) {
            has_buffered = true;
            return;
        }
        const auto width = snapshot_width(array);
        const auto stride = array.stride ? array.stride : width;
        if (!width || !vertices || vertices > max_vertices || first > UINT16_MAX ||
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
    if (guest.mapping.valid()) {
        // A preempted producer owns its cursor until publication completes.
        // Do not install a second dispatch path while it can still publish.
        if (memory.read32(guest.data + offsetof(Header, publication_busy)) != 0U ||
            !memory.accessible(guest.data, sizeof(Header), MemoryPermission::Write))
            return false;
        if (!drain_guest_records(memory, &call))
            return false;
        if (memory.read32(guest.data + offsetof(Header, write_offset)) != guest.host_read_offset)
            return false;
        guest.disarm(memory);
        if (guest.mapping.valid())
            return false;
    }
    // GLI decodes the original wrappers and resumes them past their SVC.
    // Restore the entire Thumb literal before either operation. Leave the
    // disabled producer mapped for threads preempted in its prologue.
    if (!call.restore_arm_frontend(guest.patches))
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
    if (!guest_ || !guest_->mapping.valid())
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
    if (!guest.records.empty() && !replay_guest_records(memory, call, retry))
        return false;
    Header header;
    if (!memory.copy_out(guest.data, std::as_writable_bytes(std::span { &header, 1 })
            .first(offsetof(Header, slots))))
        return false;
    if (call && !header.publication_busy && !header.owner_tls &&
        !guest.owner_retired && call->cpu().processor_id() == guest.owner_processor &&
        !call->cpu().cthread_self().value_or(0)) {
        const auto page = call->cpu().registers()[13] / AddressSpace::page_size;
        if (header.owner_stack_page != page)
            memory.write32(guest.data + offsetof(Header, owner_stack_page), page);
    }
    const auto begin = guest.host_read_offset;
    const auto end = header.write_offset;
    if (end < begin || end > guest.capacity() || end % 4) {
        guest.disarm(memory);
        set_gl_error(guest.owner_processor, gles_abi::invalid_operation);
        return false;
    }
    if (end != begin) {
        guest.records.resize((end - begin) / 4);
        if (!memory.copy_out(guest.data + begin,
                std::as_writable_bytes(std::span { guest.records }))) {
            guest.records.clear();
            return false;
        }
        guest.host_read_offset = end;
    }
    // A preempted publisher may still hold the old cursor. Otherwise reclaim
    // at frame boundaries as well as on overflow, leaving room for a full frame.
    if (!header.publication_busy && end != guest.record_start() &&
        (end >= guest.capacity() - 1024 ||
            (call && (call->symbol() == "_IOMobileFramebufferSwapEnd" ||
                call->symbol() == "_glFlush" || call->symbol() == "_glFinish" ||
                call->symbol() == "-[EAGLContext presentRenderbuffer:]" ||
                call->symbol() == "-[EAGLContext presentRenderbuffer:atTime:]"))) &&
        memory.write32(guest.data + offsetof(Header, write_offset), guest.record_start()))
        guest.host_read_offset = guest.record_start();
    return end == begin || replay_guest_records(memory, call, retry);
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
        memory.write32(guest.data + offsetof(Header, draws), 0);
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
    while (guest.pending_offset < guest.records.size()) {
        const auto records = std::span<const std::uint32_t> { guest.records }.subspan(guest.pending_offset);
        const auto opcode = records.front() >> 16;
        const auto bytes = records.front() & 0xffffU;
        if (opcode >= (guest.extended ? GuestFrontend::command_count : std::size(GuestFrontend::commands)) || bytes % 4 ||
            bytes > records.size_bytes())
            return malformed();
        const auto& command = GuestFrontend::command(opcode);
        auto words = command.words;
        if (command.apply == &OpenGlesHle::set_tex_envfv &&
            records.size() >= 3 && records[2] == gles_abi::texture_environment_color)
            words = 6;
        if (bytes < (words + 1) * 4 || bytes > (words + 1) * 4 + max_snapshot)
            return malformed();
        const auto data = records.subspan(1, bytes / 4 - 1);
        if (command.apply && data.size() != words)
            return malformed();
        if (context && command.apply) {
            (this->*command.apply)({ guest.owner_processor, context,
                command.symbol, nullptr, data });
        } else if (context && call) {
            // Thread teardown cancels unsubmitted work. Every live boundary,
            // including GLI retirement, uses the normal graphics store gate.
            const bool indexed = words == 4;
            GuestDraw snapshot;
            if (!snapshot.decode(*context, indexed, data)) {
                set_gl_error(guest.owner_processor, gles_abi::invalid_operation);
            } else {
                auto nested = call->frontend_command(command.symbol, data.first(words));
                struct Scope {
                    const GuestDraw*& current;
                    ~Scope() { current = nullptr; }
                } scope { guest_draw_ };
                guest_draw_ = &snapshot;
                if (resume)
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
    guest.records.clear();
    guest.pending_offset = 0;
    return true;
}

void OpenGlesHle::inherit_guest_frontend(const OpenGlesHle& parent,
    std::size_t parent_processor, AddressSpace& memory)
{
    guest_ = parent.guest_;
    if (!guest_ || !guest_->mapping.valid())
        return;
    guest_->mapping =
        memory.observe_mapping(guest_->data, guest_->capacity());
    if (parent_processor == parent.guest_->owner_processor) {
        guest_->owner_processor = 0;
        // Mapping observations are local to each address space. Rebuild
        // the child's page certificates at its first live boundary.
        if (guest_->mapping.valid())
            memory.write32(guest_->data + offsetof(Header, draws), 0);
        return;
    }
    guest_->disarm(memory);
}

void OpenGlesHle::GuestFrontend::disarm(AddressSpace& memory)
{
    owner_retired = true;
    waiting.reset();
    pending = {};
    pending_offset = 0;
    records.clear();
    const std::array<std::uint32_t, 3> disarmed { };
    // Drop the queue observation only after the ARM producer is disabled.
    // A failed write must keep register batching excluded.
    if (mapping.valid() &&
        memory.copy_to_user(data, std::as_bytes(std::span { disarmed })))
        mapping = { };
}
} // namespace ilemu
