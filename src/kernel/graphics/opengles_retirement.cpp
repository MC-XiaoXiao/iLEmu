// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <limits>

namespace ilemu {

// Retire a level-zero binding only once its replacement is valid. An
// alias still needs the accepted clear, including after a failed fill.
void OpenGlesHle::retire_texture_target(std::uint32_t name)
{
    for (auto& pending : pending_targets_) {
        auto& binding = pending.binding;
        if (binding.framebuffer_texture != name)
            continue;
        if (const auto alias = resources_.texture_alias(name, binding.host_surface))
            binding.framebuffer_texture = alias;
        else
            forget_target(binding.key);
        return;
    }
}

void OpenGlesHle::commit_texture_deletion(std::span<const std::uint32_t> names)
{
    for (const auto name : names) {
        retire_texture_target(name);
        resources_.erase_texture(name);
        for (auto& [context_name, context] : contexts_) {
            static_cast<void>(context_name);
            ++context.texture_revision;
            for (auto& unit : context.texture_units) {
                if (unit.bound_texture_cube == name)
                    unit.bound_texture_cube = 0;
                if (unit.bound_texture_2d == name) {
                    unit.bound_texture_2d = 0;
                    unit.guest_texture_2d = 0;
                }
                if (unit.bound_texture_rectangle == name)
                    unit.bound_texture_rectangle = 0;
            }
            for (auto& [framebuffer_name, framebuffer] : context.framebuffers) {
                static_cast<void>(framebuffer_name);
                if (framebuffer.color_texture == name) {
                    ++framebuffer.revision;
                    framebuffer.color_texture = 0;
                }
            }
        }
    }
}

std::uint32_t OpenGlesHle::validate_texture_deletion(UserlandHleCall& call) const
{
    const auto count = static_cast<std::int32_t>(call.argument(0));
    const auto input = call.argument(1);
    if (count < 0 || (count && !input))
        return gles_abi::invalid_value;
    const auto bytes = static_cast<std::uint64_t>(count) * 4U;
    constexpr std::uint64_t maximum_name_bytes = 64ULL * 1024 * 1024;
    if (bytes > maximum_name_bytes)
        return gles_abi::out_of_memory;
    if (bytes && (input + bytes > (std::uint64_t { 1 } << 32U) ||
            !call.memory().accessible(input, bytes, MemoryPermission::Read)))
        return gles_abi::invalid_value;
    return gles_abi::no_error;
}

struct OpenGlesHle::TextureDeletion {
    std::vector<std::uint32_t> names;
    std::array<GlesRenderTargetKey, gles_target_count> keys {};
    std::size_t count {};
};

void OpenGlesHle::drain_texture_deletion(UserlandHleCall& call,
    std::shared_ptr<TextureDeletion> deletion)
try {
    if (!deletion) {
        // The gate validated the count and complete guest range. Freeze the
        // input once, so a parked guest cannot substitute a new dirty name.
        deletion = std::make_shared<TextureDeletion>();
        deletion->names.resize(call.argument(0));
        if (!deletion->names.empty() && !call.memory().copy_out(call.argument(1),
                std::as_writable_bytes(std::span { deletion->names })))
            return set_gl_error(call, gles_abi::invalid_value);
        for (const auto name : deletion->names) {
            const auto found = texture_names_.find(name);
            if (found == texture_names_.end())
                continue;
            const auto* pending = pending_texture(found->second);
            if (!pending)
                continue;
            const auto keys = std::span { deletion->keys }.first(deletion->count);
            if (std::ranges::find(keys, pending->binding.key) == keys.end())
                deletion->keys.at(deletion->count++) = pending->binding.key;
            if (deletion->count == pending_targets_.size())
                break;
        }
    }
    if (deletion->count) {
        const auto key = deletion->keys[--deletion->count];
        return await_program_flush(call, [this, deletion](UserlandHleCall& resumed) {
            drain_texture_deletion(resumed, deletion);
        }, FlushScope::TextureDeletion, key);
    }
    for (const auto name : deletion->names) {
        if (const auto found = texture_names_.find(name); found != texture_names_.end()) {
            commit_texture_deletion(std::span { &found->second, std::size_t { 1 } });
            texture_names_.erase(found);
        }
    }
} catch (const std::bad_alloc&) {
    set_gl_error(call, gles_abi::out_of_memory);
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
    const bool textures = call.symbol() == "_glDeleteTextures";
    if (textures) {
        // This is also the fast path when there are no resident targets.
        // Revalidate after any publication wait before deleting the first name.
        const auto error = validate_texture_deletion(call);
        if (error != gles_abi::no_error)
            return set_gl_error(call, error);
    } else if (signed_count < 0 || (signed_count != 0 && input == 0)) {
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
    if (!textures) {
        for (std::uint32_t index = 0; index < count; ++index) {
            const auto name = read_name(index);
            if (!name) {
                set_gl_error(call, gles_abi::invalid_value);
                break;
            }
            resources_.erase_buffer(call.memory(), *name);
            for (auto& [context_name, context] : contexts_) {
                static_cast<void>(context_name);
                if (context.bound_array_buffer == *name)
                    context.bound_array_buffer = 0;
                const auto clear_element_binding =
                    [&](ContextState::VertexArrayState& state) {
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
            commit_texture_deletion(
                std::span { &found->second, std::size_t { 1 } });
            texture_names_.erase(found);
        }
    }
}

} // namespace ilemu
