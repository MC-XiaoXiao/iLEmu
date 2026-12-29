// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
//
// Manage guest-visible GLES shader, program and uniform state.

#include "graphics/gles_program_state.hpp"

#include "graphics/gles_abi.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cstring>
#include <limits>
#include <utility>

namespace ilemu {

void GlesProgramState::reset()
{
    shaders_.clear();
    programs_.clear();
    linked_mask_.fill(0);
    next_object_name_ = 1U;
}

std::uint32_t GlesProgramState::allocate_object_name()
{
    // Programs and shaders share a namespace, including after wraparound.
    while (!next_object_name_ || is_shader(next_object_name_) ||
           is_program(next_object_name_))
        ++next_object_name_;
    return next_object_name_++;
}

std::uint32_t GlesProgramState::create_shader(std::uint32_t type)
{
    return create_shader(type, allocate_object_name());
}

std::uint32_t GlesProgramState::create_shader(std::uint32_t type, std::uint32_t name)
{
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
    return create_program(allocate_object_name());
}

std::uint32_t GlesProgramState::create_program(std::uint32_t name)
{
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

void GlesProgramState::refresh_linked_mask(std::uint32_t name)
{
    if (name >= linked_mask_.size() * 32)
        return;
    const auto* object = program(name);
    auto& word = linked_mask_[name / 32];
    const auto bit = 1U << (name % 32);
    if (object && object->linked && !object->delete_pending)
        word |= bit;
    else
        word &= ~bit;
}

void GlesProgramState::delete_program(std::uint32_t name)
{
    if (name < linked_mask_.size() * 32)
        linked_mask_[name / 32] &= ~(1U << (name % 32));
    if (auto* object = program(name); object && object->bindings) {
        object->delete_pending = true;
        return;
    }
    programs_.erase(name);
    collect_deleted_shaders();
}

bool GlesProgramState::unbind(std::uint32_t name)
{
    auto* object = program(name);
    if (!object || !object->bindings || --object->bindings ||
        !object->delete_pending)
        return false;
    delete_program(name);
    return true;
}

bool GlesProgramState::detach_shader(
    std::uint32_t program_name, std::uint32_t shader_name)
{
    auto* object = program(program_name);
    if (!object || !std::erase(object->shaders, shader_name))
        return false;
    collect_deleted_shaders();
    return true;
}

bool GlesProgramState::attach_shader(
    std::uint32_t program_name, std::uint32_t shader_name)
{
    auto* program_value = program(program_name);
    if (program_value == nullptr || shader(shader_name) == nullptr)
        return false;
    for (const auto attached : program_value->shaders)
        if (shader(attached)->type == shader(shader_name)->type)
            return false;
    program_value->shaders.push_back(shader_name);
    // Attaching a shader leaves an existing executable in place.
    if (!program_value->has_executable())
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
    program_value->info_log.clear();
    program_value->validated = false;
    program_value->linked_separable = program_value->separable;
    program_value->vertex_source.clear();
    program_value->fragment_source.clear();
    program_value->active_uniforms.clear();
    program_value->uniform_blocks.clear();
    program_value->fragment_locations.clear();
    program_value->active_attributes.clear();
    program_value->feedback_varyings.clear();
    program_value->reflected_locations.clear();
    program_value->uniforms.clear();
    program_value->refresh_sampled_units();
    program_value->uniform_locations.clear();
    program_value->draw_uniforms = { };
    const auto has_compiled = [&](std::uint32_t type) {
        return std::any_of(program_value->shaders.begin(),
            program_value->shaders.end(), [&](std::uint32_t shader_name) {
                const auto* value = shader(shader_name);
                return value != nullptr && value->type == type &&
                       value->compiled;
            });
    };
    const bool vertex = has_compiled(gles_abi::vertex_shader);
    const bool fragment = has_compiled(gles_abi::fragment_shader);
    program_value->linked = (vertex && fragment) ||
                            (program_value->separable &&
                                program_value->shaders.size() == 1U &&
                                (vertex || fragment));
    if (program_value->linked) {
        program_value->vertex_source =
            shader_source(program_name, gles_abi::vertex_shader);
        program_value->fragment_source =
            shader_source(program_name, gles_abi::fragment_shader);
        reflect_sources(program_name);
    } else
        refresh_draw_attributes(program_name);
    refresh_linked_mask(program_name);
    return program_value->linked;
}

void GlesProgramState::reflect_sources(std::uint32_t name)
{
    auto& object = programs_.at(name);
    object.interface_profile = GlesProgramInterfaceProfile::from_sources(
        object.vertex_source, object.fragment_source);
    object.active_uniforms =
        std::move(object.interface_profile.uniform_declarations);
    object.uniform_blocks = std::move(object.interface_profile.uniform_blocks);
    object.feedback_varyings.clear();
    object.feedback_mode = object.pending_feedback_mode;
    const auto outputs = std::move(object.interface_profile.vertex_outputs);
    auto remaining = 64U; // MAX_TRANSFORM_FEEDBACK_INTERLEAVED_COMPONENTS
    const auto fail_feedback = [&] {
        object.linked = false;
        object.info_log = "Invalid transform feedback varying list";
        object.feedback_varyings.clear();
        refresh_draw_attributes(name);
    };
    for (const auto& varying_name : object.pending_feedback_varyings) {
        const auto bracket = varying_name.find('[');
        const auto base = std::string_view { varying_name }.substr(0, bracket);
        const auto output =
            std::ranges::find(outputs, base, &ActiveVariable::name);
        ActiveVariable varying { varying_name, 0x8b52U, 1U }; // gl_Position
        if (output != outputs.end()) {
            varying.type = output->type;
            if (bracket == std::string::npos) {
                varying.size = output->size;
            } else {
                if (!varying_name.ends_with(']'))
                    return fail_feedback();
                const auto* end = varying_name.data() + varying_name.size() - 1;
                std::uint32_t index { };
                const auto parsed = std::from_chars(
                    varying_name.data() + bracket + 1U, end, index);
                if (parsed.ec != std::errc { } || parsed.ptr != end ||
                    index >= output->size)
                    return fail_feedback();
            }
        } else if (varying_name == "gl_PointSize") {
            varying.type = gles_abi::float_type;
        } else if (varying_name != "gl_Position") {
            return fail_feedback();
        }
        for (const auto& previous : object.feedback_varyings) {
            const auto pos = previous.name.find('[');
            if (std::string_view { previous.name }.substr(0, pos) == base &&
                (pos == std::string::npos || bracket == std::string::npos ||
                    previous.name == varying_name))
                return fail_feedback();
        }
        const auto type = varying.type;
        auto components = 1U;
        if (type >= 0x8b50U && type <= 0x8b55U)
            components = 2U + (type - 0x8b50U) % 3U;
        else if (type >= 0x8dc6U && type <= 0x8dc8U)
            components = 2U + type - 0x8dc6U;
        else if (type >= 0x8b5aU && type <= 0x8b5cU)
            components = (type - 0x8b58U) * (type - 0x8b58U);
        else if (type >= 0x8b65U && type <= 0x8b6aU) {
            constexpr std::uint32_t sizes[] { 6, 8, 6, 12, 8, 12 };
            components = sizes[type - 0x8b65U];
        }
        if (object.feedback_mode == gles_abi::separate_attribs)
            remaining = 4U;
        if (varying.size > remaining / components)
            return fail_feedback();
        remaining -= varying.size * components;
        object.feedback_varyings.push_back(std::move(varying));
    }
    object.fragment_locations.clear();
    for (auto& [output, location] :
        GlesProgramInterfaceProfile::fragment_outputs(object.fragment_source))
        object.fragment_locations.emplace(std::move(output), location);
    initialize_uniforms(object);
    refresh_draw_attributes(name);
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

void GlesProgramState::Program::refresh_sampled_units()
{
    // Only active sampler values consume bindings. A stale binding on another
    // unit must not force a CPU readback of an unrelated framebuffer.
    auto& sampled = sampled_units_;
    sampled.fill(false);
    rectangle_units.fill(false);
    extra_texture_banks.fill(false);
    SampledUnits planar {};
    for (const auto& [location, uniform] : uniforms) {
        if (!uniform.sampler)
            continue;
        for (const auto index : uniform.integers) {
            const auto unit = static_cast<std::size_t>(index);
            if (unit >= sampled.size()) {
                sampled.fill(true);
                continue;
            }
            sampled[unit] = true;
            if (uniform.type == 0x8b63)
                rectangle_units[unit] = true;
            else if (uniform.type == 0x8b5e)
                planar[unit] = true;
            else
                extra_texture_banks[unit] = true;
        }
    }
    for (std::size_t i = 0; i < sampled.size(); ++i)
        if (sampled[i] && !planar[i] && !rectangle_units[i])
            extra_texture_banks[i] = true;
}

void GlesProgramState::initialize_uniforms(Program& object)
{
    object.draw_uniforms = { };
    object.uniform_locations.clear();
    object.reflected_locations.clear();
    object.uniforms.clear();
    std::int32_t location = 0;
    std::size_t remaining = 2U * maximum_uniform_components;
    for (const auto& active : object.active_uniforms) {
        if (active.block_index != UINT32_MAX)
            continue;
        UniformValue value;
        value.name = active.name;
        value.array = value.name.ends_with("[0]") || active.size > 1;
        if (value.name.ends_with("[0]"))
            value.name.resize(value.name.size() - 3U);
        value.type = active.type;
        value.count = active.size;
        const auto type = active.type;
        Scalar scalar = Scalar::Float;
        if (type >= 0x8b50 && type <= 0x8b52)
            value.rows = type - 0x8b50 + 2;
        else if (type == 0x1404 || (type >= 0x8b53 && type <= 0x8b59)) {
            scalar = Scalar::Int;
            value.boolean = type >= 0x8b56;
            if (type != 0x1404)
                value.rows =
                    value.boolean ? type - 0x8b56 + 1 : type - 0x8b53 + 2;
        } else if (type == 0x1405 || (type >= 0x8dc6 && type <= 0x8dc8)) {
            scalar = Scalar::UInt;
            value.rows = type == 0x1405 ? 1 : type - 0x8dc6 + 2;
        } else if (type >= 0x8b5a && type <= 0x8b5c) {
            value.columns = value.rows = type - 0x8b5a + 2;
        } else if (type >= 0x8b65 && type <= 0x8b6a) {
            constexpr std::uint32_t rows[] { 3, 4, 2, 4, 2, 3 };
            value.columns = 2 + (type - 0x8b65) / 2;
            value.rows = rows[type - 0x8b65];
        } else if ((type >= 0x8b5d && type <= 0x8b64) ||
                   (type >= 0x8dc0 && type <= 0x8dc5) ||
                   (type >= 0x8dc9 && type <= 0x8dd8) || type == 0x8d66) {
            scalar = Scalar::Int;
            value.sampler = true;
        } else if (type != gles_abi::float_type)
            continue;
        if (!value.count || value.count > remaining / value.components()) {
            object.linked = false;
            object.info_log = "Uniform storage exceeds GLES limits";
            return;
        }
        const auto size = value.count * value.components();
        remaining -= size;
        switch (scalar) {
        case Scalar::Float:
            value.values.resize(size);
            break;
        case Scalar::Int:
            value.integers.resize(size);
            break;
        case Scalar::UInt:
            value.unsigned_values.resize(size);
            break;
        }
        object.uniform_locations.emplace(value.name, location);
        if (value.array) {
            for (std::uint32_t index = 0; index < value.count; ++index)
                object.uniform_locations.emplace(
                    value.name + "[" + std::to_string(index) + "]",
                    location + static_cast<std::int32_t>(index));
        }
        object.uniforms[location] = std::move(value);
        location += static_cast<std::int32_t>(active.size);
    }
    object.refresh_sampled_units();
    const auto lookup = [&](std::string_view name) -> Program::DrawUniforms::Location {
        const auto it = object.uniform_locations.find(name);
        if (it == object.uniform_locations.end())
            return std::nullopt;
        return it->second;
    };
    auto& cached = object.draw_uniforms;
    cached.vertex_matrix = lookup("vertex_matrix");
    cached.texture0 = lookup("texture0");
    for (std::size_t unit = 0; unit < cached.transforms.size(); ++unit) {
        cached.transforms[unit] = lookup("texmat" + std::to_string(unit));
        cached.scales[unit] = lookup("texscale" + std::to_string(unit));
    }
}

std::int32_t GlesProgramState::uniform_location(
    std::uint32_t program_name, std::string_view name)
{
    const auto* object = program(program_name);
    if (!object || !object->linked)
        return -1;
    const auto it = object->uniform_locations.find(name);
    return it == object->uniform_locations.end() ? -1 : it->second;
}

const GlesProgramState::UniformValue* GlesProgramState::uniform_at(
    std::uint32_t program_name, std::int32_t location,
    std::size_t& offset) const
{
    const auto* object = program(program_name);
    if (!object || !object->linked)
        return nullptr;
    auto it = object->uniforms.upper_bound(location);
    if (it == object->uniforms.begin())
        return nullptr;
    --it;
    const auto index = static_cast<std::uint32_t>(location - it->first);
    if (index >= it->second.count)
        return nullptr;
    offset = index * it->second.components();
    return &it->second;
}

std::int32_t GlesProgramState::Program::remember_reflected_location(std::string_view base,
    std::uint32_t type, std::uint32_t size, std::uint32_t element, bool array)
{
    std::string indexed;
    if (element)
        indexed = std::string { base } + '[' + std::to_string(element) + ']';
    const auto name = element ? std::string_view { indexed } : base;
    if (const auto found = uniform_locations.find(name); found != uniform_locations.end())
        return found->second;

    // Allocate before publishing a new location. A failed query must not
    // leave a location without its matching reflection.
    const auto next = uniform_locations.size();
    if (next >= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()))
        return -1;
    auto base_location = static_cast<std::int32_t>(next);
    if (element) {
        const auto existing = uniform_locations.find(base);
        base_location = existing == uniform_locations.end() ? -1 : existing->second;
    }
    reflected_locations.resize(next + 1);
    reflected_locations[next] = { type, size, element, array, base_location };
    try {
        return remember_uniform_location(name);
    } catch (...) {
        reflected_locations.pop_back();
        throw;
    }
}

std::int32_t GlesProgramState::Program::remember_uniform_location(std::string_view name)
{
    if (const auto found = uniform_locations.find(name); found != uniform_locations.end())
        return found->second;
    if (uniform_locations.size() >=
        static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max())) {
        return -1;
    }
    const auto location = static_cast<std::int32_t>(uniform_locations.size());
    UniformValue uniform;
    uniform.name = name;
    auto entry = uniform_locations.emplace(uniform.name, location).first;
    try {
        uniforms.emplace(location, std::move(uniform));
    } catch (...) {
        uniform_locations.erase(entry);
        throw;
    }
    return location;
}

void GlesProgramState::UniformValue::write_floats(
    std::span<const float> update, std::size_t first)
{
    // Zero-initialize any unassigned elements and preserve prior uploads.
    if (values.size() < first + update.size())
        values.resize(first + update.size());
    std::ranges::copy(update, std::span { values }.subspan(first).begin());
    value_count = values.size();
    integer.reset();
}

bool GlesProgramState::set_uniform(std::uint32_t program_name,
    std::int32_t location, std::int32_t value)
{
    const auto word = std::bit_cast<std::uint32_t>(value);
    return set_uniform(program_name, location, Scalar::Int, 1, 1,
        std::span { &word, 1 }, false);
}

bool GlesProgramState::set_uniform(std::uint32_t program_name,
    std::int32_t location, Scalar scalar, std::uint32_t columns,
    std::uint32_t rows, std::span<const std::uint32_t> words, bool transpose)
{
    auto* object = program(program_name);
    if (!object || !object->linked)
        return false;
    auto it = object->uniforms.upper_bound(location);
    if (it == object->uniforms.begin())
        return false;
    --it;
    const auto first = static_cast<std::uint32_t>(location - it->first);
    const auto& current = it->second;
    const auto components = columns * rows;
    if (!columns || columns > 4 || !rows || rows > 4 || words.size() % components)
        return false;
    if (current.type && first >= current.count)
        return false;
    auto count = words.size() / components;
    if (current.type)
        count = std::min(count, static_cast<std::size_t>(current.count - first));
    const auto incoming = [&, boolean = current.boolean](std::size_t i) {
        const auto component = i % components;
        const auto word = words[transpose
                ? i - component + (component % rows) * columns + component / rows
                : i];
        if (!boolean)
            return word;
        return static_cast<std::uint32_t>(scalar == Scalar::Float
                ? std::bit_cast<float>(word) != 0 : word != 0);
    };
    if (current.type) {
        if (columns != current.columns || rows != current.rows ||
            (!current.array && words.size() > components) ||
            (!current.boolean &&
                ((scalar == Scalar::Float && current.values.empty()) ||
                    (scalar == Scalar::Int && current.integers.empty()) ||
                    (scalar == Scalar::UInt && current.unsigned_values.empty()))))
            return false;
        // Compare the actual stored bits, including signed zero and NaN payloads,
        // before detaching a snapshot still owned by the render worker.
        const auto matches = [&]<class T>(const std::vector<T>& storage) {
            const auto* data = storage.data() + first * components;
            if (!transpose && !current.boolean)
                return std::memcmp(data, words.data(), count * components * sizeof(T)) == 0;
            for (std::size_t i = 0; i < count * components; ++i)
                if (std::bit_cast<std::uint32_t>(data[i]) != incoming(i))
                    return false;
            return true;
        };
        if (!count || (!current.values.empty() ? matches(current.values)
                          : !current.integers.empty() ? matches(current.integers)
                                                       : matches(current.unsigned_values)))
            return true;
    } else if (first || words.empty() || words.size() > maximum_uniform_components ||
               (scalar != Scalar::Float && !(scalar == Scalar::Int && words.size() == 1)))
        return false;

    const auto slot = static_cast<std::size_t>(it - object->uniforms.begin());
    auto& entries = object->uniforms.write();
    auto& value = entries.values[slot].second;
    // A legacy location has no reflected shape. Size its storage from
    // the upload, then use the same typed writes as a linked declaration.
    if (!value.type) {
        auto size = words.size();
        if (scalar == Scalar::Float) {
            if (value.columns == columns && value.rows == rows)
                size = std::max(size, value.values.size());
            value.values.resize(size);
            value.integers.clear();
        } else {
            value.integers.resize(1);
            value.values.clear();
        }
        value.columns = columns;
        value.rows = rows;
        value.count = static_cast<std::uint32_t>(size / value.components());
        value.array = value.count > 1;
    }
    const auto write = [&]<class T>(std::vector<T>& storage) {
        auto* destination = storage.data() + first * components;
        if (!transpose && !value.boolean) {
            std::memcpy(destination, words.data(), count * components * sizeof(std::uint32_t));
        } else {
            for (std::size_t i = 0; i < count * components; ++i)
                destination[i] = std::bit_cast<T>(incoming(i));
        }
    };
    if (!value.values.empty())
        write(value.values);
    else if (!value.integers.empty())
        write(value.integers);
    else
        write(value.unsigned_values);
    if (value.sampler)
        object->refresh_sampled_units();
    // Binary restoration can advance the program independently of this store.
    uniform_revision_ = std::max(uniform_revision_, entries.revision);
    value.revision = entries.revision = ++uniform_revision_;
    if (!value.type) {
        value.value_count = value.values.size();
        value.integer = value.integers.empty()
                            ? std::nullopt
                            : std::optional { value.integers.front() };
    }
    return true;
}

const GlesProgramState::UniformValue* GlesProgramState::uniform(
    std::uint32_t program_name, std::string_view name) const
{
    const auto* object = program(program_name);
    if (!object)
        return nullptr;
    const auto location = object->uniform_locations.find(name);
    if (location == object->uniform_locations.end())
        return nullptr;
    const auto value = object->uniforms.find(location->second);
    return value == object->uniforms.end() ? nullptr : &value->second;
}

void GlesProgramState::validate(Program& object, std::uint32_t units)
{
    object.validated = false;
    if (!object.linked) {
        object.info_log = "Program is not linked";
        return;
    }
    std::map<std::int32_t, std::uint32_t> samplers;
    for (const auto& [location, value] : object.uniforms) {
        static_cast<void>(location);
        if (!value.sampler)
            continue;
        for (const auto unit : value.integers) {
            if (unit < 0 || static_cast<std::uint32_t>(unit) >= units) {
                object.info_log = "Sampler texture unit is out of range";
                return;
            }
            if (samplers.emplace(unit, value.type).first->second !=
                value.type) {
                object.info_log =
                    "Different sampler types share a texture unit";
                return;
            }
        }
    }
    object.info_log.clear();
    object.validated = true;
}

std::string_view GlesProgramState::shader_source(
    std::uint32_t program_name, std::uint32_t type) const
{
    const auto* program_value = program(program_name);
    if (program_value == nullptr)
        return { };
    const auto& linked = type == gles_abi::vertex_shader
                             ? program_value->vertex_source
                             : program_value->fragment_source;
    if (!linked.empty())
        return linked;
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
