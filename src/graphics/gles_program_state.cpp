// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest-visible GLES shader, program and uniform state.

#include "graphics/gles_program_state.hpp"

#include "graphics/gles_abi.hpp"

#include <algorithm>
#include <cstring>
#include <limits>
#include <utility>

namespace ilemu {

void GlesProgramState::Program::refresh_samplers()
{
    constexpr std::uint32_t sampler_2d = 0x8b5e, sampler_cube = 0x8b60;
    constexpr auto units = gles_abi::programmable_texture_unit_count;
    samplers.reset();
    for (const auto& active : active_uniforms) {
        // GLES2 scalar, vector and matrix types cannot sample a texture.
        if (active.type == gles_abi::float_type || active.type == 0x1404 ||
            (active.type >= 0x8b50 && active.type <= 0x8b5c))
            continue;
        if ((active.type != sampler_2d && active.type != sampler_cube) ||
            active.size != 1 || active.name.empty() ||
            active.name.find('[') != std::string::npos) {
            samplers.set();
            return;
        }
        std::int32_t unit = 0; // GL initializes sampler uniforms to zero.
        if (const auto location = uniform_locations.find(active.name);
            location != uniform_locations.end()) {
            const auto& value = uniforms->at(location->second);
            if (!value.integer && value.value_count) {
                samplers.set();
                return;
            }
            unit = value.integer.value_or(0);
        }
        if (unit < 0 || static_cast<std::size_t>(unit) >= units) {
            samplers.set();
            return;
        }
        samplers.set(static_cast<std::size_t>(unit) +
            (active.type == sampler_cube ? units : 0U));
    }
}

void GlesProgramState::reset()
{
    shaders_.clear();
    programs_.clear();
    next_shader_ = 1U;
    next_program_ = 1U;
}

std::uint32_t GlesProgramState::create_shader(std::uint32_t type)
{
    const auto name = next_shader_++;
    Shader value;
    value.type = type;
    shaders_.emplace(name, std::move(value));
    return name;
}

GlesProgramState::Shader* GlesProgramState::shader(std::uint32_t name)
{
    const auto found = shaders_.find(name);
    return found == shaders_.end() ? nullptr : &found->second;
}

const GlesProgramState::Shader* GlesProgramState::shader(
    std::uint32_t name) const
{
    const auto found = shaders_.find(name);
    return found == shaders_.end() ? nullptr : &found->second;
}

void GlesProgramState::delete_shader(std::uint32_t name)
{
    auto* value = shader(name);
    if (value == nullptr)
        return;
    value->delete_pending = true;
    collect_deleted_shaders();
}

std::uint32_t GlesProgramState::create_program()
{
    const auto name = next_program_++;
    programs_.try_emplace(name);
    return name;
}

GlesProgramState::Program* GlesProgramState::program(std::uint32_t name)
{
    const auto found = programs_.find(name);
    return found == programs_.end() ? nullptr : &found->second;
}

const GlesProgramState::Program* GlesProgramState::program(
    std::uint32_t name) const
{
    const auto found = programs_.find(name);
    return found == programs_.end() ? nullptr : &found->second;
}

void GlesProgramState::delete_program(std::uint32_t name)
{
    programs_.erase(name);
    collect_deleted_shaders();
}

bool GlesProgramState::attach_shader(
    std::uint32_t program_name, std::uint32_t shader_name)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr || shader(shader_name) == nullptr)
        return false;
    if (std::find(program_value->shaders.begin(), program_value->shaders.end(),
            shader_name) == program_value->shaders.end()) {
        program_value->shaders.push_back(shader_name);
    }
    program_value->linked = false;
    return true;
}

bool GlesProgramState::bind_attribute(
    std::uint32_t program_name, std::uint32_t index, std::string name)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr || name.empty())
        return false;
    program_value->attributes.insert_or_assign(std::move(name), index);
    refresh_draw_attributes(program_name);
    return true;
}

bool GlesProgramState::link(std::uint32_t program_name)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr)
        return false;
    const auto has_compiled = [&](std::uint32_t type) {
        return std::any_of(program_value->shaders.begin(),
            program_value->shaders.end(), [&](std::uint32_t shader_name) {
                const auto* value = shader(shader_name);
                return value != nullptr && value->type == type &&
                       value->compiled;
            });
    };
    program_value->linked = has_compiled(gles_abi::vertex_shader) &&
                            has_compiled(gles_abi::fragment_shader);
    if (program_value->linked) {
        program_value->interface_profile =
            GlesProgramInterfaceProfile::from_sources(
                shader_source(program_name, gles_abi::vertex_shader),
                shader_source(program_name, gles_abi::fragment_shader));
    }
    refresh_draw_attributes(program_name);
    return program_value->linked;
}

void GlesProgramState::refresh_draw_attributes(std::uint32_t program_name)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr)
        return;
    auto& cached = program_value->draw_attributes;
    cached = { };
    if (!program_value->linked)
        return;
    const auto location = [&](std::string_view name) {
        const auto found = program_value->attributes.find(name);
        return found == program_value->attributes.end()
                   ? std::nullopt
                   : std::optional<std::uint32_t> { found->second };
    };
    const auto& profile = program_value->interface_profile;
    cached.position = location(profile.position_attribute);
    cached.color = location(profile.color_attribute);
    cached.filter_coordinate = location(profile.filter.coordinate_attribute);
    for (std::size_t unit = 0; unit < gles_abi::texture_unit_count; ++unit) {
        cached.textures[unit] =
            location("vertex_texcoord" + std::to_string(unit));
        cached.matrix_textures[unit] =
            location(profile.matrix_texture_inputs[unit].attribute);
    }
}

std::optional<std::uint32_t> GlesProgramState::attribute(
    std::uint32_t program_name, std::string_view name) const
{
    const auto* program_value = program(program_name);
    if (program_value == nullptr || !program_value->linked)
        return std::nullopt;
    const auto found = program_value->attributes.find(name);
    return found == program_value->attributes.end()
               ? std::nullopt
               : std::optional<std::uint32_t> { found->second };
}

std::int32_t GlesProgramState::uniform_location(
    std::uint32_t program_name, std::string_view name)
{
    if (name.ends_with("[0]"))
        name.remove_suffix(3U);
    auto* program_value = program(program_name);
    if (program_value == nullptr || !program_value->linked || name.empty())
        return -1;
    const auto declared = std::any_of(program_value->shaders.begin(),
        program_value->shaders.end(), [&](std::uint32_t shader_name) {
            const auto* value = shader(shader_name);
            return value != nullptr &&
                   value->source.find(name) != std::string::npos;
        });
    if (!declared)
        return -1;
    if (const auto found = program_value->uniform_locations.find(name);
        found != program_value->uniform_locations.end()) {
        return found->second;
    }
    if (program_value->uniform_locations.size() >=
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return -1;
    }
    const auto location =
        static_cast<std::int32_t>(program_value->uniform_locations.size());
    auto owned_name = std::string { name };
    program_value->uniform_locations.emplace(owned_name, location);
    Uniform uniform;
    uniform.name = std::move(owned_name);
    program_value->writable_uniforms().emplace(location, std::move(uniform));
    return location;
}

bool GlesProgramState::set_uniform(std::uint32_t program_name,
    std::int32_t location, std::span<const float> values)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr || !program_value->linked)
        return false;
    const auto found = program_value->uniforms->find(location);
    if (found == program_value->uniforms->end() ||
        values.size() > maximum_uniform_components) {
        return false;
    }
    const auto& previous = found->second;
    if (!previous.integer && previous.value_count == previous.values.size() &&
        previous.values.size() >= values.size() &&
        (values.empty() || std::memcmp(previous.values.data(), values.data(),
            values.size_bytes()) == 0))
        return true;
    // Float updates cannot select a sampler. Revisit reflection only if
    // this replaces an integer (which could have selected a texture unit).
    const bool replaced_integer = previous.integer.has_value();
    // A partial upload preserves the remaining array elements.
    auto& target = program_value->writable_uniforms().at(location);
    if (target.values.size() < values.size())
        target.values.resize(values.size());
    std::copy(values.begin(), values.end(), target.values.begin());
    target.value_count = target.values.size();
    target.integer.reset();
    if (replaced_integer && program_value->native_execution)
        program_value->refresh_samplers();
    return true;
}

bool GlesProgramState::set_uniform(
    std::uint32_t program_name, std::int32_t location, std::int32_t value)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr || !program_value->linked)
        return false;
    const auto found = program_value->uniforms->find(location);
    if (found == program_value->uniforms->end())
        return false;
    if (found->second.integer == value)
        return true;
    auto& target = program_value->writable_uniforms().at(location);
    target.integer = value;
    target.value_count = 0U;
    if (program_value->native_execution)
        program_value->refresh_samplers();
    return true;
}

const GlesProgramState::Uniform* GlesProgramState::uniform(
    std::uint32_t program_name, std::string_view name) const
{
    if (name.ends_with("[0]"))
        name.remove_suffix(3U);
    const auto* program_value = program(program_name);
    if (program_value == nullptr)
        return nullptr;
    const auto location = program_value->uniform_locations.find(name);
    if (location == program_value->uniform_locations.end())
        return nullptr;
    const auto value = program_value->uniforms->find(location->second);
    return value == program_value->uniforms->end() ? nullptr : &value->second;
}

std::string_view GlesProgramState::shader_source(
    std::uint32_t program_name, std::uint32_t type) const
{
    const auto* program_value = program(program_name);
    if (program_value == nullptr)
        return { };
    for (const auto shader_name : program_value->shaders) {
        const auto* value = shader(shader_name);
        if (value != nullptr && value->type == type)
            return value->source;
    }
    return { };
}

void GlesProgramState::collect_deleted_shaders()
{
    for (auto candidate = shaders_.begin(); candidate != shaders_.end();) {
        const auto attached = std::any_of(
            programs_.begin(), programs_.end(), [&](const auto& program_entry) {
                return std::find(program_entry.second.shaders.begin(),
                           program_entry.second.shaders.end(),
                           candidate->first) !=
                       program_entry.second.shaders.end();
            });
        if (candidate->second.delete_pending && !attached) {
            candidate = shaders_.erase(candidate);
        } else {
            ++candidate;
        }
    }
}

} // namespace ilemu
