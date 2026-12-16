// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest-visible GLES shader, program and uniform state.

#include "graphics/gles_program_state.hpp"

#include "graphics/gles_abi.hpp"

#include <algorithm>
#include <cstring>
#include <charconv>
#include <limits>
#include <utility>

namespace ilemu {

void GlesProgramState::Program::refresh_samplers()
{
    constexpr std::uint32_t sampler_2d = 0x8b5e, sampler_cube = 0x8b60;
    constexpr auto units = gles_abi::programmable_texture_unit_count;
    ++sampler_revision;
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
    ++program_value->layout_revision;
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
    auto* object = program(program_name);
    if (!object || !object->linked || name.empty())
        return -1;
    std::uint32_t offset = 0;
    const auto bracket = name.rfind('[');
    const bool indexed = bracket != name.npos && name.ends_with(']');
    if (indexed) {
        const auto* end = name.data() + name.size() - 1;
        const auto parsed = std::from_chars(name.data() + bracket + 1, end, offset);
        if (parsed.ec != std::errc {} || parsed.ptr != end)
            return -1;
        name = name.substr(0, bracket);
    }
    const auto found = object->uniform_locations.find(name);
    if (found != object->uniform_locations.end()) {
        const auto& uniform = object->uniforms->at(found->second);
        return offset < uniform.length && (!indexed || uniform.array || !uniform.type)
            ? found->second + static_cast<std::int32_t>(offset) : -1;
    }
    Uniform value;
    value.name = name;
    if (object->native_execution || !object->active_uniforms.empty()) {
        const auto active = std::ranges::find_if(object->active_uniforms,
            [name](const auto& variable) {
                std::string_view base = variable.name;
                if (base.ends_with("[0]"))
                    base.remove_suffix(3);
                return base == name;
            });
        if (active == object->active_uniforms.end())
            return -1;
        value.type = active->type;
        value.length = active->size;
        value.array = active->size > 1 || active->name.ends_with("[0]");
        if ((indexed && !value.array) || offset >= value.length)
            return -1;
    } else if (offset || !std::ranges::any_of(object->shaders, [&](auto shader_name) {
                   const auto* source = shader(shader_name);
                   return source && source->source.find(name) != std::string::npos;
               })) {
        return -1;
    }
    auto& uniforms = object->writable_uniforms();
    const auto next = uniforms.empty() ? 0ULL :
        static_cast<std::uint64_t>(uniforms.rbegin()->first) + uniforms.rbegin()->second.length;
    if (next + value.length > static_cast<std::uint64_t>(std::numeric_limits<std::int32_t>::max()))
        return -1;
    const auto base = static_cast<std::int32_t>(next);
    uniforms.emplace(base, std::move(value));
    object->uniform_locations.emplace(name, base);
    ++object->uniform_revision;
    return base + static_cast<std::int32_t>(offset);
}

namespace {
    // Only base locations own storage. The reflected length reserves the
    // remaining contiguous locations, including elements never queried.
    auto uniform_base(const GlesProgramState::Program::Uniforms& uniforms,
        std::int32_t location)
    {
        auto it = uniforms.upper_bound(location);
        if (it == uniforms.begin())
            return uniforms.end();
        --it;
        return static_cast<std::uint32_t>(location - it->first) < it->second.length
            ? it : uniforms.end();
    }

    std::size_t uniform_width(std::uint32_t type)
    {
        if (type >= 0x8b5a && type <= 0x8b5c) {
            const auto dimension = type - 0x8b58U;
            return dimension * dimension;
        }
        if (type >= 0x8b50 && type <= 0x8b55)
            return 2U + (type - 0x8b50U) % 3U;
        if (type >= 0x8b56 && type <= 0x8b59)
            return type - 0x8b55U;
        return 1;
    }
}

std::uint32_t GlesProgramState::validate_uniform(std::uint32_t name,
    std::int32_t location, std::size_t components, std::int32_t& count,
    bool integer, bool matrix) const
{
    const auto* object = program(name);
    if (!object || !object->linked)
        return gles_abi::invalid_operation;
    if (count < 0 || !components)
        return gles_abi::invalid_value;
    if (location == -1)
        return gles_abi::no_error;
    const auto found = uniform_base(*object->uniforms, location);
    if (found == object->uniforms->end())
        return gles_abi::invalid_operation;
    const auto& value = found->second;
    const auto offset = static_cast<std::uint32_t>(location - found->first);
    const auto bounded = [&] {
        return static_cast<std::size_t>(count) <= maximum_uniform_components / components
            ? gles_abi::no_error : gles_abi::invalid_value;
    };
    if (!value.type) {
        // Legacy unreflected matrix locations describe exactly one matrix.
        // Unreflected vectors have no declared array bound.
        return matrix && count > 1 ? gles_abi::invalid_value : bounded();
    }
    const bool is_matrix = value.type >= 0x8b5a && value.type <= 0x8b5c;
    const bool is_integer = value.type == 0x1404 ||
        (value.type >= 0x8b53 && value.type <= 0x8b55) ||
        value.type == 0x8b5e || value.type == 0x8b60;
    if (components != uniform_width(value.type) || matrix != is_matrix ||
        (!value.boolean() && integer != is_integer))
        return gles_abi::invalid_operation;
    if (count > 1 && !value.array && value.length == 1)
        return gles_abi::invalid_operation;
    count = static_cast<std::int32_t>(std::min(static_cast<std::uint32_t>(count),
        value.length - offset));
    return bounded();
}

bool GlesProgramState::set_uniform(std::uint32_t name,
    std::int32_t location, std::span<const float> values)
{
    auto* object = program(name);
    if (!object || !object->linked || values.empty())
        return false;
    const auto found = uniform_base(*object->uniforms, location);
    if (found == object->uniforms->end())
        return false;
    const auto& prior = found->second;
    const auto width = uniform_width(prior.type);
    const auto start = static_cast<std::size_t>(location - found->first) * width;
    if (prior.type && values.size() > width * prior.length - start) {
        if (prior.length == 1 && !prior.array)
            return false;
        values = values.first(width * prior.length - start);
    }
    const auto end = start + values.size();
    if (end > maximum_uniform_components)
        return false;
    if (prior.boolean()) {
        std::array<std::int32_t, maximum_uniform_components> converted;
        std::transform(values.begin(), values.end(), converted.begin(),
            [](float v) { return v != 0.F ? 1 : 0; });
        return set_integers(name, location, std::span { converted }.first(values.size()),
            static_cast<std::uint32_t>(width));
    }
    if (!prior.integer && prior.values.size() >= end &&
        !std::memcmp(prior.values.data() + start, values.data(), values.size_bytes()))
        return true;
    const bool replaced_integer = prior.integer.has_value();
    // writable_uniforms may drop the last owner of the previous map.
    const auto base = found->first;
    auto& target = object->writable_uniforms().at(base);
    if (target.values.size() < end)
        target.values.resize(end);
    std::copy(values.begin(), values.end(), target.values.data() + start);
    target.value_count = target.values.size();
    ++object->uniform_revision;
    target.integers.clear();
    target.integer.reset();
    if (replaced_integer && object->native_execution)
        object->refresh_samplers();
    return true;
}

bool GlesProgramState::set_uniform(
    std::uint32_t name, std::int32_t location, std::int32_t value)
{
    return set_integers(name, location, std::span { &value, 1U }, 1);
}

bool GlesProgramState::set_integers(std::uint32_t name, std::int32_t location,
    std::span<const std::int32_t> values, std::uint32_t components)
{
    auto* object = program(name);
    if (!object || !object->linked || !components || values.empty())
        return false;
    const auto found = uniform_base(*object->uniforms, location);
    if (found == object->uniforms->end())
        return false;
    const auto& prior = found->second;
    const auto start = static_cast<std::size_t>(location - found->first) * components;
    if (prior.type && values.size() > static_cast<std::size_t>(components) * prior.length - start) {
        if (prior.length == 1 && !prior.array)
            return false;
        values = values.first(static_cast<std::size_t>(components) * prior.length - start);
    }
    const auto end = start + values.size();
    if (end > maximum_uniform_components)
        return false;
    const bool boolean = prior.boolean();
    const auto normalize = [boolean](std::int32_t v) { return boolean ? int(v != 0) : v; };
    if (prior.integer_components == components && prior.integers.size() >= end &&
        std::equal(values.begin(), values.end(), prior.integers.data() + start,
            [&](auto v, auto old) { return normalize(v) == old; }))
        return true;
    // writable_uniforms may drop the last owner of the previous map.
    const auto base = found->first;
    auto& target = object->writable_uniforms().at(base);
    if (target.integer_components != components)
        target.integers.clear();
    target.integer_components = components;
    if (target.integers.size() < end)
        target.integers.resize(end);
    std::transform(values.begin(), values.end(), target.integers.data() + start, normalize);
    target.integer = target.integers.front();
    target.values.clear();
    target.value_count = 0;
    ++object->uniform_revision;
    if (object->native_execution)
        object->refresh_samplers();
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
