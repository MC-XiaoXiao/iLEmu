// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "kernel/opengles_hle.hpp"

#include <limits>

namespace ilemu {

void OpenGlesHle::commit_texture_deletion(std::span<const std::uint32_t> names)
{
    for (const auto name : names) {
        resources_.erase_texture(name);
        for (auto& [context_name, context] : contexts_) {
            static_cast<void>(context_name);
            for (auto& unit : context.texture_units) {
                if (unit.bound_texture_3d == name)
                    unit.bound_texture_3d = 0;
                if (unit.bound_texture_array == name)
                    unit.bound_texture_array = 0;
                if (unit.bound_texture_cube == name)
                    unit.bound_texture_cube = 0;
                if (unit.bound_texture_2d == name)
                    unit.bound_texture_2d = 0;
                if (unit.bound_texture_rectangle == name)
                    unit.bound_texture_rectangle = 0;
            }
            for (auto& [framebuffer_name, framebuffer] : context.framebuffers) {
                static_cast<void>(framebuffer_name);
                if (framebuffer.depth_texture.texture == name)
                    framebuffer.depth_texture = { };
                if (framebuffer.stencil_texture.texture == name)
                    framebuffer.stencil_texture = { };
                for (auto& color : framebuffer.color_attachments)
                    if (color.texture == name)
                        color = { };
            }
        }
    }
}

// Recheck after validation and allocation. An invalid redefinition must
// leave the original GPU contents intact. No external alias may be dropped.
void OpenGlesHle::discard_replaced_targets(UserlandHleCall& call)
{
    for (auto it = pending_program_targets_.begin(); it != pending_program_targets_.end();) {
        const auto& binding = it->second.binding;
        if (binding.backing_identifier || !binding.framebuffer_texture || native_target_live(binding)) {
            ++it;
            continue;
        }
        if (!program_renderer_->enqueue_discard(it->first)) {
            const auto lease = program_wait(call);
            call.suspend_for_host([] { return gles_host_work_capacity(0); },
                [this, lease](UserlandHleCall& resumed) {
                    lease->consume();
                    discard_replaced_targets(resumed);
                });
            return;
        }
        it = pending_program_targets_.erase(it);
    }
}

void OpenGlesHle::delete_names(UserlandHleCall& call)
{
    if (program_flush_failed_)
        return;
    const auto signed_count = static_cast<std::int32_t>(call.argument(0));
    const auto input = call.argument(1);
    if (!current_context(call)) {
        set_gl_error(call, gles_abi::invalid_operation);
        return;
    }
    if (signed_count < 0 || (signed_count != 0 && input == 0)) {
        set_gl_error(call, gles_abi::invalid_value);
        return;
    }
    const auto count = static_cast<std::uint32_t>(signed_count);
    const auto read_name = [&](std::uint32_t index) {
        const auto address = static_cast<std::uint64_t>(input) +
                             static_cast<std::uint64_t>(index) * 4U;
        return address <= std::numeric_limits<std::uint32_t>::max()
                   ? call.memory().read32(static_cast<std::uint32_t>(address))
                   : std::optional<std::uint32_t> { };
    };
    if (call.symbol() != "_glDeleteTextures") {
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto name = read_name(index);
            if (!name) {
                set_gl_error(call, gles_abi::invalid_value);
                break;
            }
            resources_.erase_buffer(call.memory(), *name);
            for (auto& [context_name, context] : contexts_) {
                static_cast<void>(context_name);
                context.object_labels.erase({ 0x9151U, *name });
                std::erase_if(
                    context.additional_buffers, [&](const auto& binding) {
                        return binding.second == *name;
                    });
                const auto clear_indexed = [&](auto& bindings) {
                    for (auto& binding : bindings)
                        if (binding.buffer == *name)
                            binding = { };
                };
                clear_indexed(context.uniform_buffers);
                clear_indexed(context.default_feedback.buffers);
                for (auto& [id, feedback] : context.feedback_objects) {
                    static_cast<void>(id);
                    if (feedback)
                        clear_indexed(feedback->buffers);
                }
                if (context.bound_array_buffer == *name)
                    context.bound_array_buffer = 0;
                const auto clear_element_binding =
                    [&](ContextState::VertexArrayState& state) {
                        for (auto& [location, array] : state.generic_arrays) {
                            static_cast<void>(location);
                            if (array.buffer == *name)
                                array.buffer = 0;
                        }
                        if (state.bound_element_array_buffer == *name)
                            state.bound_element_array_buffer = 0;
                    };
                clear_element_binding(context.default_vertex_array);
                for (auto& [array_name, state] : context.vertex_array_objects) {
                    static_cast<void>(array_name);
                    if (state)
                        clear_element_binding(*state);
                }
            }
        }
        return;
    }

    constexpr std::size_t limit = 64U * 1024U * 1024U;
    const auto name_bytes = static_cast<std::uint64_t>(count) * 4U;
    if (name_bytes > limit) {
        set_gl_error(call, gles_abi::out_of_memory);
        return;
    }
    // Native images carry GlesTextureTarget ownership. Erasing the logical
    // name posts physical retirement only after its last host/fork user exits.
    for (std::uint32_t index = 0; index < count; ++index) {
        const auto name = read_name(index);
        if (!name) {
            set_gl_error(call, gles_abi::invalid_value);
            break;
        }
        if (const auto found = texture_names_.find(*name);
            found != texture_names_.end()) {
            for (auto& [id, context] : contexts_) {
                static_cast<void>(id);
                context.object_labels.erase({ 0x1702U, *name });
            }
            commit_texture_deletion(
                std::span { &found->second, std::size_t { 1 } });
            texture_names_.erase(found);
        }
    }
}

} // namespace ilemu
