// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "arm64_host_gles.hpp"

#include "foundation/address_space64.hpp"
#include "foundation/cpu64.hpp"
#include "foundation/output.hpp"
#include "graphics/gles_rasterizer.hpp"
#include "graphics/gles_renderer.hpp"
#include "kernel/arm64_display_resources.hpp"

#include <algorithm>
#include <bit>
#include <charconv>
#include <limits>
#include <span>
#include <stdexcept>
#include <utility>

namespace ilemu::runtime_detail {
namespace {
    using namespace gles_abi;
    constexpr std::uint32_t int_type = 0x1404;
    constexpr std::uint32_t bool_type = 0x8b56;
    constexpr std::uint32_t float_vec2 = 0x8b50;
    constexpr std::uint32_t float_vec3 = 0x8b51;
    constexpr std::uint32_t float_vec4 = 0x8b52;
    constexpr std::uint32_t bool_vec2 = 0x8b57;
    constexpr std::uint32_t bool_vec3 = 0x8b58;
    constexpr std::uint32_t bool_vec4 = 0x8b59;
    constexpr std::uint32_t float_mat3 = 0x8b5b;
    constexpr std::uint32_t float_mat4 = 0x8b5c;
    constexpr std::uint32_t sampler_2d = 0x8b5e;
    constexpr std::uint32_t sampler_cube = 0x8b60;

    template <typename T>
    std::optional<T> read_resident(const AddressSpace64& memory, std::uint64_t address)
    {
        T value { };
        if (!memory.copy_resident(address, std::as_writable_bytes(std::span { &value, 1 })))
            return std::nullopt;
        return value;
    }

    bool mipmap_complete(const GlesResourceStore::Texture& texture)
    {
        const auto& base = texture.levels.at(0);
        if (!std::has_single_bit(base.width) || !std::has_single_bit(base.height))
            return false;
        auto width = base.width;
        auto height = base.height;
        for (std::uint32_t level = 1; width > 1 || height > 1; ++level) {
            width = std::max(1U, width / 2U);
            height = std::max(1U, height / 2U);
            const auto image = texture.levels.find(level);
            if (image == texture.levels.end() || image->second.width != width ||
                image->second.height != height ||
                image->second.internal_format != base.internal_format)
                return false;
        }
        return true;
    }

    struct ReflectedUniform {
        const GlesProgramState::ActiveVariable& variable;
        std::string_view base;
        std::uint32_t element;
        bool array;
    };

    std::optional<ReflectedUniform> reflected_uniform(
        const GlesProgramState::Program& program, std::string_view name)
    {
        for (const auto& variable : program.active_uniforms) {
            auto base = std::string_view { variable.name };
            const bool array = base.ends_with("[0]");
            if (array)
                base.remove_suffix(3);
            if (name == base || name == variable.name)
                return ReflectedUniform { variable, base, 0, array };
            if (!array || !name.starts_with(base) || name.size() < base.size() + 3 ||
                name[base.size()] != '[' || !name.ends_with(']'))
                continue;
            const auto first = name.data() + base.size() + 1;
            const auto last = name.data() + name.size() - 1;
            std::uint32_t element { };
            const auto [end, status] = std::from_chars(first, last, element);
            if (status == std::errc { } && end == last && element < variable.size)
                return ReflectedUniform { variable, base, element, array };
        }
        return std::nullopt;
    }

    std::uint32_t vertex_component_size(std::uint32_t type)
    {
        switch (type) {
        case byte:
        case unsigned_byte: return 1;
        case short_type:
        case unsigned_short: return 2;
        case float_type:
        case fixed: return 4;
        default: return 0;
        }
    }

    std::optional<std::string> shader_text(AddressSpace64& memory,
        std::uint32_t count, std::uint64_t pointers, std::uint64_t lengths)
    {
        if (count == 0)
            return std::string { };
        if (!pointers || count > maximum_shader_source_bytes / sizeof(std::uint64_t) ||
            !memory.accessible(pointers, std::uint64_t { count } * 8U, MemoryPermission::Read) ||
            (lengths && !memory.accessible(lengths, std::uint64_t { count } * 4U,
                MemoryPermission::Read)))
            return std::nullopt;
        std::string text;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto source = memory.read64(pointers + std::uint64_t { i } * 8U);
            const auto length = lengths
                ? memory.read32(lengths + std::uint64_t { i } * 4U)
                : std::optional<std::uint32_t> { UINT32_MAX };
            if (!source || !*source || !length)
                return std::nullopt;
            const auto remaining = maximum_shader_source_bytes - text.size();
            if (std::bit_cast<std::int32_t>(*length) < 0) {
                auto piece = memory.read_c_string(*source, remaining + 1);
                if (!piece || piece->size() > remaining)
                    return std::nullopt;
                text.append(*piece);
            } else {
                if (*length > remaining)
                    return std::nullopt;
                const auto start = text.size();
                text.resize(start + *length);
                if (!memory.copy_out(*source,
                        std::as_writable_bytes(std::span { text }).subspan(start)))
                    return std::nullopt;
            }
        }
        return text;
    }

    bool copy_log(AddressSpace64& memory, std::string_view log,
        std::int32_t capacity, std::uint64_t length, std::uint64_t text)
    {
        if (capacity < 0)
            return false;
        const auto count = capacity ? std::min<std::size_t>(
            log.size(), static_cast<std::uint32_t>(capacity) - 1U) : 0;
        if ((length && !memory.accessible(length, 4, MemoryPermission::Write)) ||
            (capacity && (!text ||
                !memory.accessible(text, count + 1, MemoryPermission::Write))))
            return false;
        if (capacity) {
            if (!memory.write(text, std::as_bytes(std::span { log }).first(count)) ||
                !memory.write8(text + count, 0))
                return false;
        }
        return !length || memory.write32(length, static_cast<std::uint32_t>(count));
    }

    std::uint32_t log_length(std::string_view log)
    {
        return log.empty() ? 0 : static_cast<std::uint32_t>(log.size() + 1);
    }
}

void Arm64HostGles::wait_for_program(std::uint32_t thread, Context& context,
    std::function<bool()> complete)
{
    host_call_ = PendingHostCall { thread, [&context, complete = std::move(complete)] {
        try {
            return complete();
        } catch (const std::bad_alloc&) {
            set_error(context, out_of_memory);
        } catch (const std::exception&) {
            set_error(context, invalid_operation);
        }
        return true;
    } };
}

bool Arm64HostGles::initialize_programs(Context& context, std::uint32_t thread)
{
    auto& group = sharegroups_.at(context.sharegroup);
    if (!programmable_slots_ || !renderer_ || !renderer_->accelerated() ||
        group.probed_programs)
        return false;
    wait_for_program(thread, context, [&group, output = output_,
        init = std::shared_ptr<GlesValueResult<GlesProgramWorker::Initialization>> { },
        limits = std::shared_ptr<GlesValueResult<std::optional<GlesProgramWorker::Limits>>> { }]
        () mutable {
            if (!group.worker) {
                group.worker = GlesProgramWorker::begin_create(init);
                if (!group.worker)
                    return false;
            }
            if (init) {
                if (!init->completion->ready())
                    return false;
                if (!init->completion->succeeded()) {
                    group.worker.reset();
                    group.probed_programs = true;
                    return true;
                }
                group.worker->complete_initialization(std::move(init->value));
                init.reset();
            }
            if (!limits)
                limits = group.worker->enqueue_limits();
            if (!limits || !limits->completion->ready())
                return false;
            if (limits->completion->succeeded() && limits->value &&
                limits->value->shader_compiler &&
                limits->value->fragment_texture_units >= programmable_texture_unit_count &&
                limits->value->combined_texture_units >= programmable_texture_unit_count) {
                group.limits = limits->value;
                if (output)
                    output->marker("[gles] ARM64 GLES2 renderer=" + std::string { group.worker->name() });
            } else {
                group.worker.reset();
            }
            group.probed_programs = true;
            return true;
        });
    return true;
}

void Arm64HostGles::delete_unused_program(Sharegroup& group, std::uint32_t name,
    std::uint32_t thread, Context& context)
{
    auto* program = group.programs.program(name);
    if (!program || !program->delete_pending ||
        std::ranges::any_of(contexts_, [&](const auto& item) {
            return item.second.sharegroup == context.sharegroup && item.second.program == name;
        }))
        return;
    group.programs.delete_program(name);
    group.attribute_bindings.erase(name);
    const auto retired_shader = [&](const auto& entry) {
        return !group.programs.shader(entry.first);
    };
    std::erase_if(group.shader_logs, retired_shader);
    std::erase_if(group.compiled_shader_sources, retired_shader);
    if (!group.worker->contains(name))
        return;
    wait_for_program(thread, context, [&group, name,
        ticket = std::shared_ptr<GlesValueResult<GlesProgramWorker::ErasedProgram>> { }]
        () mutable {
            if (!ticket)
                ticket = group.worker->enqueue_erase(name);
            if (!ticket || !ticket->completion->ready())
                return false;
            group.worker->record_program(name, ticket->value.present);
            return true;
        });
}

std::optional<std::uint32_t> Arm64HostGles::bitmap_row_bytes(
    const AddressSpace64& memory, const Arm64State& cpu, std::uint64_t pixels,
    std::uint32_t level, std::uint32_t width, std::uint32_t height) const
{
    using Upload = EaglContextFirstArm64Profile::QuartzCoreBitmap::Upload;
    if (!quartzcore_bitmap_ || pixels == 0 || pixels != cpu.x[28])
        return std::nullopt;
    const auto& uploads = quartzcore_bitmap_->uploads;
    const auto call = std::ranges::find(uploads, cpu.x[30], &Upload::return_address);
    if (call == uploads.end() ||
        (call->mip_loop ? cpu.x[25] != level : level != 0) ||
        !memory.accessible(call->dispatch_load, sizeof(std::uint32_t), MemoryPermission::Execute) ||
        read_resident<std::uint32_t>(memory, call->dispatch_load) != call->load_instruction ||
        read_resident<std::uint32_t>(memory, call->return_address - 4U) != call->branch_instruction)
        return std::nullopt;

    // The caller keeps its live bitmap in X20 while supplying the source
    // pixels through GLI. The concrete bitmap owns the adjacent row table.
    constexpr auto row_table = 0x78U;
    const auto bitmap = cpu.x[20];
    const auto last_row_entry = row_table + sizeof(std::uint64_t) * (level + 1U);
    if (bitmap >= AddressSpace64::user_address_end - last_row_entry ||
        read_resident<std::uint64_t>(memory, bitmap) != quartzcore_bitmap_->vtable)
        return std::nullopt;
    const auto level_count = read_resident<std::uint8_t>(memory, bitmap + 0x71U);
    const auto base = read_resident<std::uint64_t>(memory, bitmap + 0x38U);
    const auto base_width = read_resident<std::uint32_t>(memory, bitmap + 0xcU);
    const auto base_height = read_resident<std::uint32_t>(memory, bitmap + 0x10U);
    if (!level_count || level >= *level_count || !base || !*base || pixels < *base ||
        !base_width || !*base_width || *base_width > gles_abi::maximum_texture_dimension ||
        !base_height || !*base_height || *base_height > gles_abi::maximum_texture_dimension)
        return std::nullopt;

    if (std::max(1U, *base_width >> level) != width ||
        std::max(1U, *base_height >> level) != height)
        return std::nullopt;
    std::uint64_t offset = 0;
    for (std::uint32_t index = 0; index <= level; ++index) {
        const auto pitch = read_resident<std::uint64_t>(memory,
            bitmap + row_table + index * sizeof(std::uint64_t));
        const auto row_width = std::uint64_t { std::max(1U, *base_width >> index) } * 4U;
        if (!pitch || *pitch < row_width || *pitch > gles_abi::maximum_resource_bytes)
            return std::nullopt;
        if (index == level) {
            const auto extent = *pitch * (height - 1U) + row_width;
            if (pixels - *base != offset || extent > gles_abi::maximum_resource_bytes ||
                !memory.accessible(pixels, extent, MemoryPermission::Read))
                return std::nullopt;
            return static_cast<std::uint32_t>(*pitch);
        }
        offset += *pitch * std::max(1U, *base_height >> index);
    }
    return std::nullopt;
}

void Arm64HostGles::program_gl(AddressSpace64& memory, Arm64State& cpu,
    Context& context, Gl operation, std::uint32_t thread)
{
    using namespace gles_abi;
    auto& group = sharegroups_.at(context.sharegroup);
    auto& objects = group.programs;
    const auto u = [&](std::size_t index) { return static_cast<std::uint32_t>(cpu.x[index]); };
    const auto i = [&](std::size_t index) { return std::bit_cast<std::int32_t>(u(index)); };
    const auto error = [&](std::uint32_t value) { set_error(context, value); };

    if (operation == Gl::ActiveTexture) {
        const auto index = u(1) - texture0;
        if (u(1) < texture0 || index >= (group.programmable()
                ? programmable_texture_unit_count : 1U))
            return error(invalid_enum);
        context.active_unit = index;
        return;
    }
    if (!group.programmable()) {
        if (operation == Gl::CreateShader || operation == Gl::CreateProgram)
            cpu.x[0] = 0;
        if (operation == Gl::GetAttribLocation || operation == Gl::GetUniformLocation)
            cpu.x[0] = UINT32_MAX;
        return error(invalid_operation);
    }

    const auto name = u(1);
    const auto priority = context.parameters.at(eagl_gli::context_priority);
    auto* shader = objects.shader(name);
    auto* program = objects.program(name);
    switch (operation) {
    case Gl::TexImage2D: {
        if (u(1) != texture_2d)
            return error(invalid_enum);
        constexpr auto level_count =
            static_cast<std::uint32_t>(std::bit_width(maximum_texture_dimension));
        const auto level = u(2);
        if (level >= level_count || i(6) != 0 ||
            i(4) < 0 || i(5) < 0)
            return error(invalid_value);
        const auto limit = maximum_texture_dimension >> level;
        const auto width = u(4);
        const auto height = u(5);
        if (width > limit || height > limit ||
            (level != 0 && ((width && !std::has_single_bit(width)) ||
                (height && !std::has_single_bit(height)))))
            return error(invalid_value);
        // Context-first AAPCS64 places GLenum type and the LP64 client
        // pointer in separately aligned stack slots after X0-X7.
        if (cpu.sp > AddressSpace64::user_address_end - 16U)
            return error(invalid_value);
        const auto type = memory.read32(cpu.sp);
        const auto input = memory.read64(cpu.sp + 8U);
        if (!type || !input)
            return error(invalid_value);
        const auto& texture = context.bindings()[0];
        if (!texture)
            return error(invalid_operation);
        const auto producer_row_bytes =
            !context.unpack_layout_explicit && *type == unsigned_byte &&
                (u(7) == bgra_apple || u(7) == rgba)
            ? bitmap_row_bytes(memory, cpu, *input, level, width, height)
            : std::nullopt;
        std::vector<std::uint32_t> pixels;
        const auto result = unpack_gles_texture_2d(memory, u(4), u(5), u(3), u(7),
            *type, *input, context.unpack, context.unpack_layout_explicit, pixels, producer_row_bytes);
        if (result != no_error)
            return error(result);
        if (level != 0) {
            auto& resources = group.sampled_textures;
            resources.ensure_texture(texture->name);
            const auto status = resources.define_texture_2d(texture->name,
                level, u(3), width, height, std::move(pixels));
            if (status != no_error)
                return error(status);
            return;
        }
        if (pixels.empty()) {
            texture->storage.reset();
            return;
        }
        auto storage = make_storage(u(4), u(5), surface_pixel_format_rgba, pixels);
        if (!storage)
            return error(out_of_memory);
        // GL client uploads begin with the texture's bottom row.
        storage->inverted_vertical = true;
        storage->internal_format = u(3);
        texture->storage = std::move(storage);
        return;
    }
    case Gl::CreateShader:
    case Gl::CreateProgram:
        cpu.x[0] = 0;
        if (operation == Gl::CreateShader && name != vertex_shader && name != fragment_shader)
            return error(invalid_enum);
        if (!group.next_shader_or_program)
            return error(out_of_memory);
        cpu.x[0] = operation == Gl::CreateShader
            ? objects.create_shader(name, group.next_shader_or_program++)
            : objects.create_program(group.next_shader_or_program++);
        return;
    case Gl::ShaderSource: {
        if (!shader || i(2) < 0)
            return error(invalid_value);
        auto source = shader_text(memory, u(2), cpu.x[3], cpu.x[4]);
        if (!source)
            return error(invalid_value);
        shader->source = std::move(*source);
        return;
    }
    case Gl::CompileShader:
        if (!shader)
            return error(invalid_value);
        wait_for_program(thread, context, [&group, name, priority, &context,
            ticket = std::shared_ptr<GlesValueResult<GlesProgramWorker::CompileResult>> { }]
            () mutable {
                auto& entry = *group.programs.shader(name);
                if (!ticket)
                    ticket = group.worker->enqueue_compile(entry.type, entry.source, priority);
                if (!ticket || !ticket->completion->ready())
                    return false;
                entry.compiled = ticket->completion->succeeded() && ticket->value.compiled;
                if (!ticket->completion->succeeded())
                    set_error(context, invalid_operation);
                if (entry.compiled)
                    group.compiled_shader_sources.insert_or_assign(name, entry.source);
                else
                    group.compiled_shader_sources.erase(name);
                group.shader_logs.insert_or_assign(name, std::move(ticket->value.log));
                return true;
            });
        return;
    case Gl::GetShaderIv: {
        if (!shader)
            return error(invalid_value);
        std::uint32_t value { };
        switch (u(2)) {
        case shader_type: value = shader->type; break;
        case compile_status: value = shader->compiled; break;
        case delete_status: value = shader->delete_pending; break;
        case shader_source_length: value = log_length(shader->source); break;
        case info_log_length:
            if (const auto log = group.shader_logs.find(name); log != group.shader_logs.end())
                value = log_length(log->second);
            break;
        default: return error(invalid_enum);
        }
        if (!memory.write32(cpu.x[3], value))
            error(invalid_value);
        return;
    }
    case Gl::GetShaderInfoLog: {
        if (!shader)
            return error(invalid_value);
        const auto log = group.shader_logs.find(name);
        if (!copy_log(memory, log == group.shader_logs.end() ?
                std::string_view { } : std::string_view { log->second }, i(2), cpu.x[3], cpu.x[4]))
            error(invalid_value);
        return;
    }
    case Gl::DeleteShader:
    case Gl::DeleteProgram:
        // The context-first driver ABI uses one deletion slot for both types.
        if (shader) {
            objects.delete_shader(name);
            if (!objects.shader(name)) {
                group.shader_logs.erase(name);
                group.compiled_shader_sources.erase(name);
            }
        } else if (program) {
            program->delete_pending = true;
            delete_unused_program(group, name, thread, context);
        } else if (name) {
            error(invalid_value);
        }
        return;
    case Gl::AttachShader: {
        const auto* attached = objects.shader(u(2));
        if (!program || !attached)
            return error(invalid_value);
        if (std::ranges::any_of(program->shaders, [&](std::uint32_t id) {
                return objects.shader(id)->type == attached->type;
            }))
            return error(invalid_operation);
        const bool was_linked = program->linked;
        static_cast<void>(objects.attach_shader(name, u(2)));
        program->linked = was_linked;
        return;
    }
    case Gl::BindAttribLocation: {
        if (!program)
            return error(shader ? invalid_operation : invalid_value);
        if (u(2) >= context.vertices.size())
            return error(invalid_value);
        const auto attribute = memory.read_c_string(cpu.x[3], maximum_shader_source_bytes);
        if (!attribute)
            return error(invalid_value);
        if (attribute->starts_with("gl_"))
            return error(invalid_operation);
        group.attribute_bindings[name].insert_or_assign(*attribute, u(2));
        return;
    }
    case Gl::LinkProgram:
        if (!program)
            return error(invalid_value);
        if (program->shaders.size() != 2 ||
            std::ranges::any_of(program->shaders, [&](auto id) { return !objects.shader(id)->compiled; })) {
            program->linked = false;
            program->info_log = "A compiled vertex and fragment shader are required";
            return;
        }
        wait_for_program(thread, context, [&group, name, priority, &context,
            ticket = std::shared_ptr<GlesValueResult<GlesProgramWorker::LinkedProgram>> { }]
            () mutable {
                auto& destination = *group.programs.program(name);
                if (!ticket) {
                    const auto first = destination.shaders[0];
                    const auto second = destination.shaders[1];
                    const bool vertex_first = group.programs.shader(first)->type == vertex_shader;
                    const auto& sources = group.compiled_shader_sources;
                    ticket = group.worker->enqueue_link(name,
                        sources.at(vertex_first ? first : second),
                        sources.at(vertex_first ? second : first),
                        group.attribute_bindings[name], priority);
                }
                if (!ticket || !ticket->completion->ready())
                    return false;
                auto& result = ticket->value.result;
                group.worker->record_program(name, ticket->value.present);
                destination.linked = ticket->completion->succeeded() && result.linked;
                destination.native_execution = destination.linked;
                destination.attributes = std::move(result.attributes);
                destination.active_attributes = std::move(result.active_attributes);
                destination.active_uniforms = std::move(result.active_uniforms);
                destination.info_log = std::move(result.log);
                destination.uniform_locations.clear();
                destination.uniforms.clear();
                if (!ticket->completion->succeeded())
                    set_error(context, invalid_operation);
                return true;
            });
        return;
    case Gl::GetProgramIv: {
        if (!program)
            return error(invalid_value);
        std::uint32_t value { };
        switch (u(2)) {
        case link_status: value = program->linked; break;
        case delete_status: value = program->delete_pending; break;
        case info_log_length: value = log_length(program->info_log); break;
        case attached_shaders: value = static_cast<std::uint32_t>(program->shaders.size()); break;
        case active_attributes: value = static_cast<std::uint32_t>(program->active_attributes.size()); break;
        case active_uniforms: value = static_cast<std::uint32_t>(program->active_uniforms.size()); break;
        default: return error(invalid_enum);
        }
        if (!memory.write32(cpu.x[3], value))
            error(invalid_value);
        return;
    }
    case Gl::GetProgramInfoLog:
        if (!program || !copy_log(memory, program->info_log, i(2), cpu.x[3], cpu.x[4]))
            return error(invalid_value);
        return;
    case Gl::UseProgram: {
        if (name && (!program || !program->linked || !group.worker->contains(name)))
            return error(program ? invalid_operation : invalid_value);
        const auto previous = std::exchange(context.program, name);
        return delete_unused_program(group, previous, thread, context);
    }
    case Gl::GetAttribLocation:
    case Gl::GetUniformLocation: {
        cpu.x[0] = UINT32_MAX;
        if (!program || !program->linked)
            return error(program ? invalid_operation : invalid_value);
        const auto symbol = memory.read_c_string(cpu.x[2]);
        if (!symbol)
            return error(invalid_value);
        if (operation == Gl::GetAttribLocation) {
            cpu.x[0] = objects.attribute(name, *symbol).value_or(UINT32_MAX);
            return;
        }
        if (const auto uniform = reflected_uniform(*program, *symbol)) {
            const auto location_name = uniform->element == 0 ? std::string { uniform->base }
                : std::string { uniform->base } + '[' + std::to_string(uniform->element) + ']';
            cpu.x[0] = static_cast<std::uint32_t>(program->remember_uniform_location(location_name));
        }
        return;
    }
    case Gl::Uniform1i: {
        if (i(1) == -1)
            return;
        const auto* current = objects.program(context.program);
        if (!current || !current->linked || !current->uniforms.contains(i(1)))
            return error(invalid_operation);
        const auto& uniform = current->uniforms.at(i(1));
        const auto reflected = reflected_uniform(*current, uniform.name);
        if (!reflected || (reflected->array && (reflected->element != 0 ||
                reflected->variable.size != 1 || reflected->variable.type != sampler_2d)))
            return error(invalid_operation);
        const auto type = reflected->variable.type;
        if (type != sampler_2d && type != sampler_cube && type != int_type && type != bool_type)
            return error(invalid_operation);
        if ((type == sampler_2d || type == sampler_cube) &&
            (i(2) < 0 || u(2) >= programmable_texture_unit_count))
            return error(invalid_value);
        static_cast<void>(objects.set_uniform(context.program, i(1), i(2)));
        return;
    }
    case Gl::Uniform2fv:
    case Gl::Uniform3fv:
    case Gl::Uniform4fv:
    case Gl::Uniform4f:
    case Gl::UniformMatrix3fv:
    case Gl::UniformMatrix4fv: {
        const bool inline_vector = operation == Gl::Uniform4f;
        const auto matrix = operation == Gl::UniformMatrix3fv ? float_mat3
            : operation == Gl::UniformMatrix4fv ? float_mat4 : 0U;
        const auto requested = inline_vector ? 1U : u(2);
        if ((!inline_vector && i(2) < 0) ||
            (matrix && static_cast<std::uint8_t>(u(3)) != 0))
            return error(invalid_value);
        auto* current = objects.program(context.program);
        if (!current || !current->linked)
            return error(invalid_operation);
        if (i(1) == -1)
            return;
        const auto location = current->uniforms.find(i(1));
        if (location == current->uniforms.end())
            return error(invalid_operation);
        const auto uniform = reflected_uniform(*current, location->second.name);
        const std::size_t vectors = operation == Gl::Uniform2fv ? 2U :
            operation == Gl::Uniform3fv ? 3U : 4U;
        const auto matches_type = [matrix, vectors](std::uint32_t reflected) {
            if (matrix)
                return reflected == matrix;
            constexpr std::array float_types { float_vec2, float_vec3, float_vec4 };
            constexpr std::array bool_types { bool_vec2, bool_vec3, bool_vec4 };
            return reflected == float_types[vectors - 2U] ||
                reflected == bool_types[vectors - 2U];
        };
        if (!uniform || (!uniform->array && requested > 1) ||
            !matches_type(uniform->variable.type))
            return error(invalid_operation);
        const auto count = std::min(requested, uniform->variable.size - uniform->element);
        if (!count)
            return;
        const auto components = matrix == float_mat3 ? 9U
            : matrix == float_mat4 ? 16U : vectors;
        std::array<float, 4> inline_values;
        std::vector<float> pointed_values;
        std::span<const float> values;
        if (inline_vector) {
            // The context is inserted in X0. The four GLfloat arguments
            // still occupy S0 through S3, independent of integer registers.
            for (std::size_t component = 0; component < inline_values.size(); ++component) {
                inline_values[component] = std::bit_cast<float>(
                    static_cast<std::uint32_t>(cpu.v[component][0]));
            }
            values = inline_values;
        } else {
            pointed_values.resize(std::size_t { count } * components);
            const auto address = cpu.x[matrix ? 4 : 3];
            if (!address || !memory.copy_out(address,
                    std::as_writable_bytes(std::span { pointed_values })))
                return error(invalid_operation);
            values = pointed_values;
        }
        const auto base = current->remember_uniform_location(uniform->base);
        if (base < 0)
            return error(out_of_memory);
        current->uniforms.at(base).write_floats(values, uniform->element * components);
        return;
    }
    case Gl::VertexAttribPointer: {
        const auto type = u(3);
        const auto component_size = vertex_component_size(type);
        if (!component_size)
            return error(invalid_enum);
        if (name >= context.vertices.size() || u(2) < 1 || u(2) > 4 || i(5) < 0)
            return error(invalid_value);
        auto& vertex = context.vertices[name];
        vertex.address = cpu.x[6];
        vertex.size = u(2);
        vertex.type = type;
        vertex.normalized = static_cast<std::uint8_t>(u(4)) != 0;
        vertex.stride = u(5) ? u(5) : u(2) * component_size;
        return;
    }
    case Gl::EnableVertexAttribArray:
    case Gl::DisableVertexAttribArray:
        if (name >= context.vertices.size())
            return error(invalid_value);
        context.vertices[name].enabled = operation == Gl::EnableVertexAttribArray;
        return;
    default:
        return error(invalid_operation);
    }
}

bool Arm64HostGles::refresh_sampled_texture(Sharegroup& group, const Texture& texture)
{
    if (!texture.storage || !texture.storage->target)
        return false;
    auto& image = *texture.storage;
    auto& resources = group.sampled_textures;
    resources.ensure_texture(texture.name);
    auto& destination = *resources.texture(texture.name);
    const auto internal_format = image.iosurface ? rgba : image.internal_format;
    const auto level = destination.levels.find(0);
    const auto matches = [&](std::span<const std::uint32_t> pixels) {
        return level != destination.levels.end() &&
            level->second.width == image.width && level->second.height == image.height &&
            level->second.internal_format == internal_format &&
            std::ranges::equal(level->second.pixels(), pixels);
    };
    const auto define = [&](std::vector<std::uint32_t> pixels) {
        return resources.define_texture_2d(texture.name, 0, internal_format,
            image.width, image.height, std::move(pixels)) == no_error;
    };
    const auto refresh_level = [&] {
        if (!image.iosurface && image.inverted_vertical) {
            const auto mapping = image.target->try_map_current_cpu(false,
                PerfCpuMapReason::SoftwareFallback);
            // A newer CPU write supersedes the native image. Capture the
            // current bottom-up texels while holding the same surface lock.
            if (mapping && mapping->generation() > mapping->gpu_generation()) {
                // Both sides of the comparison can change independently. Only
                // reuse the match while the source is still CPU-authoritative
                // and this texture level still holds the compared texels.
                if (level != destination.levels.end() &&
                    image.sampled_cpu_generation == mapping->generation() &&
                    image.sampled_level_revision == level->second.revision)
                    return true;
                const auto& pixels = mapping->frame().pixels;
                if (!matches(pixels) && !define(pixels))
                    return false;
                image.sampled_cpu_generation = mapping->generation();
                image.sampled_level_revision = destination.levels.at(0).revision;
                return true;
            }
        }
        DisplayFrame frame;
        if (image.iosurface) {
            auto data = SurfaceStore::read_shared_argb(*image.iosurface);
            if (!data)
                return false;
            frame.pixels = std::move(*data);
        } else if (!renderer_->read_surface(*image.target, frame)) {
            return false;
        }
        if (frame.pixels.size() != std::size_t { image.width } * image.height)
            return false;
        if (!image.inverted_vertical) {
            const auto pixels = std::span { frame.pixels };
            for (std::uint32_t row = 0; row < image.height / 2U; ++row) {
                auto first = pixels.subspan(std::size_t { row } * image.width, image.width);
                auto opposite = pixels.subspan(
                    std::size_t { image.height - row - 1U } * image.width, image.width);
                std::ranges::swap_ranges(first, opposite);
            }
        }
        return matches(frame.pixels) || define(std::move(frame.pixels));
    };
    if (!refresh_level())
        return false;
    destination.parameters = {
        { texture_min_filter, texture.sampler.min_filter },
        { texture_mag_filter, texture.sampler.mag_filter },
        { texture_wrap_s, texture.sampler.wrap_s },
        { texture_wrap_t, texture.sampler.wrap_t },
    };
    return true;
}

void Arm64HostGles::draw_program(AddressSpace64& memory, Arm64State& cpu,
    Context& context, std::uint32_t thread, Arm64DisplayResources& display,
    const std::shared_ptr<Storage>& target, bool indexed)
{
    auto& group = sharegroups_.at(context.sharegroup);
    const auto* program = group.programs.program(context.program);
    const auto mode = static_cast<std::uint32_t>(cpu.x[1]);
    const auto first = indexed ? 0U : static_cast<std::uint32_t>(cpu.x[2]);
    const auto count = static_cast<std::uint32_t>(cpu.x[indexed ? 2 : 3]);
    const auto index_type = static_cast<std::uint32_t>(cpu.x[3]);
    if (mode > triangle_fan ||
        (indexed && index_type != unsigned_byte && index_type != unsigned_short))
        return set_error(context, invalid_enum);
    if (std::bit_cast<std::int32_t>(first) < 0 || std::bit_cast<std::int32_t>(count) < 0)
        return set_error(context, invalid_value);
    if (!count)
        return;
    if (count > maximum_draw_vertices)
        return set_error(context, out_of_memory);
    if (!group.programmable() || !program || !program->linked ||
        !group.worker->contains(context.program))
        return set_error(context, invalid_operation);

    GlesProgramDraw draw;
    draw.program = context.program;
    draw.dither_enabled = context.dither_enabled;
    draw.vertex_count = count;
    draw.state = program;
    std::vector<std::uint16_t> source_vertices;
    if (indexed) {
        const auto index_size = index_type == unsigned_short ? 2U : 1U;
        std::vector<std::uint8_t> elements(std::size_t { count } * index_size);
        if (!cpu.x[4] || !memory.copy_out(cpu.x[4], std::as_writable_bytes(std::span { elements })))
            return set_error(context, invalid_operation);
        const auto namespace_size = 1U << (8U * index_size);
        // A quad has only six indices. Searching its packed vertices avoids
        // allocating and filling a 256 KiB lookup table for a GLushort draw.
        std::vector<std::uint32_t> packed_indices;
        if (count > 16)
            packed_indices.assign(namespace_size, UINT32_MAX);
        source_vertices.reserve(std::min(count, namespace_size));
        draw.indices.reserve(count);
        // Keep the submitted order and repeated vertices. Pack just the
        // referenced attributes, including arrays with unreadable stride gaps.
        for (std::size_t offset = 0; offset < elements.size(); offset += index_size) {
            auto index = static_cast<std::uint32_t>(elements[offset]);
            if (index_size == 2)
                index |= static_cast<std::uint32_t>(elements[offset + 1U]) << 8U;
            const auto next = static_cast<std::uint32_t>(source_vertices.size());
            std::uint32_t packed;
            if (packed_indices.empty()) {
                const auto it = std::ranges::find(source_vertices, index);
                packed = static_cast<std::uint32_t>(it - source_vertices.begin());
            } else {
                auto& entry = packed_indices[index];
                if (entry == UINT32_MAX)
                    entry = next;
                packed = entry;
            }
            if (packed == next)
                source_vertices.push_back(static_cast<std::uint16_t>(index));
            draw.indices.push_back(static_cast<std::uint16_t>(packed));
        }
    }
    for (const auto& uniform : program->active_uniforms) {
        if (uniform.type == sampler_cube)
            return set_error(context, invalid_operation);
        if (uniform.type != sampler_2d)
            continue;
        const auto* assigned = group.programs.uniform(context.program, uniform.name);
        const auto unit = assigned ? assigned->integer.value_or(0) : 0;
        if (uniform.size != 1 || unit < 0 ||
            static_cast<std::size_t>(unit) >= draw.textures.size())
            return set_error(context, invalid_operation);
        const auto index = static_cast<std::size_t>(unit);
        if (draw.textures[index])
            continue;
        const auto& texture = context.texture_units[index][0];
        // QuartzCore also samples the current color attachment. Refresh before
        // submitting the draw so the sampler sees a snapshot in its own host texture.
        if (!texture || !refresh_sampled_texture(group, *texture))
            return set_error(context, invalid_operation);
        const auto min_filter = texture->sampler.min_filter;
        if (min_filter == nearest || min_filter == linear ||
            mipmap_complete(*group.sampled_textures.texture(texture->name)))
            draw.textures[index] = texture->name;
        // An incomplete mipmap samples as (0,0,0,1), like the renderer's
        // default unbound texture. Do not bind an older native incarnation.
    }
    const auto vertex_count = indexed ? static_cast<std::uint32_t>(source_vertices.size()) : count;
    std::uint64_t remaining = 64U * 1024U * 1024U;
    for (const auto& [name, location] : program->attributes) {
        static_cast<void>(name);
        if (location >= context.vertices.size())
            return set_error(context, invalid_operation);
        const auto& vertex = context.vertices[location];
        GlesProgramDraw::Attribute attribute;
        attribute.location = location;
        attribute.value[3] = 1.0F;
        if (vertex.enabled) {
            const auto stride = vertex.size * vertex_component_size(vertex.type);
            const auto size = std::uint64_t { vertex_count } * stride;
            if (!vertex.address || !stride || size > remaining)
                return set_error(context, invalid_operation);
            remaining -= size;
            attribute.size = vertex.size;
            attribute.type = vertex.type;
            attribute.normalized = vertex.normalized;
            attribute.stride = stride;
            attribute.client.resize(static_cast<std::size_t>(size));
            const auto fetch = [&](std::uint64_t index, std::span<std::byte> output) {
                const auto offset = index * vertex.stride;
                return offset <= UINT64_MAX - vertex.address &&
                    memory.copy_out(vertex.address + offset, output);
            };
            if (!indexed && vertex.stride == stride) {
                if (!fetch(first, attribute.client))
                    return set_error(context, invalid_operation);
            } else {
                const auto bytes = std::span { attribute.client };
                for (std::uint32_t i = 0; i < vertex_count; ++i) {
                    const auto index = indexed ? std::uint64_t { source_vertices[i] }
                                               : std::uint64_t { first } + i;
                    if (!fetch(index, bytes.subspan(std::size_t { i } * stride, stride)))
                        return set_error(context, invalid_operation);
                }
            }
        }
        draw.attributes.push_back(std::move(attribute));
    }
    // A private GL attachment has no guest-visible page backing. Keep its
    // authoritative contents on the renderer until a CPU consumer requests it.
    const bool native_target = !target->iosurface &&
        group.worker->shares_target_with(*renderer_);
    DisplayFrame frame { target->width, target->height, 0, { } };
    std::shared_ptr<const DisplayFrame> retained_frame;
    std::vector<std::uint64_t> surface_generations;
    std::uint64_t previous_sequence { };
    const auto generation_under_read_lock = [](const auto& page) {
        const auto lock = page->lock_instruction_read();
        return page->shared_write_generation();
    };
    if (target->iosurface) {
        // Snapshot the page generations before selecting or reading the input.
        // Subsequent writes still require the completion merge.
        const auto& pages = target->iosurface->pages;
        if (std::ranges::all_of(pages, [](const auto& page) {
                return page && page->shared_write_tracking_enabled() &&
                    !page->file_backed();
            })) {
            surface_generations.reserve(pages.size());
            for (const auto& page : pages)
                surface_generations.push_back(page->shared_write_generation());
        }
        const auto resident_input_is_current = [&] {
            return !surface_generations.empty() &&
                surface_generations == target->resident_page_generations &&
                std::ranges::equal(pages, surface_generations,
                    std::ranges::equal_to {}, generation_under_read_lock);
        };
        retained_frame = target->resident_cpu_frame.lock();
        if (retained_frame && resident_input_is_current()) {
            previous_sequence = target->resident_draw_sequence;
        } else {
            retained_frame.reset();
            auto pixels = SurfaceStore::read_shared_argb(*target->iosurface);
            if (!pixels)
                return set_error(context, invalid_operation);
            frame = DisplayFrame { target->width, target->height, 0U, std::move(*pixels) };
            if (resident_input_is_current())
                previous_sequence = target->resident_draw_sequence;
        }
    } else if (!native_target && !renderer_->read_surface(*target->target, frame)) {
        return set_error(context, invalid_operation);
    }
    GlesRasterState raster;
    raster.resources = &group.sampled_textures;
    raster.viewport_x = context.viewport[0];
    raster.viewport_y = context.viewport[1];
    raster.viewport_width = static_cast<std::uint32_t>(context.viewport[2]);
    raster.viewport_height = static_cast<std::uint32_t>(context.viewport[3]);
    raster.scissor_enabled = context.scissor;
    raster.scissor_box = context.scissor_rectangle;
    raster.blend_enabled = context.blend_enabled;
    raster.blend_source = context.blend_source;
    raster.blend_destination = context.blend_destination;
    raster.blend_constant = context.blend_constant;
    raster.color_mask = context.color_mask;
    raster.render_target_inverted_vertical = target->inverted_vertical;
    wait_for_program(thread, context, [&group, &context, &display, target, thread, mode,
        draw = std::move(draw), frame = std::move(frame), raster, previous_sequence,
        retained_frame = std::move(retained_frame), renderer = renderer_, native_target = native_target,
        generation_under_read_lock, surface_generations = std::move(surface_generations),
        prepared = std::shared_ptr<GlesProgramWorker::PreparedDraw> { },
        capture = std::shared_ptr<GlesWorkResult> { },
        gpu = std::shared_ptr<GlesWorkResult> { }]
        () mutable {
            if (native_target && !prepared) {
                std::size_t bytes {};
                try {
                    prepared = group.worker->prepare_draw(frame, target->key, draw, mode,
                        raster, thread, bytes, true, true, display.surface_store());
                    if (!prepared)
                        return false;
                } catch (const std::length_error&) {
                    // External target preparation can require more credit than
                    // an ordinary owned CPU draw at this attachment size.
                    native_target = false;
                }
            }
            if (native_target && !group.worker->inputs_ready(prepared)) {
                if (!capture)
                    capture = group.worker->enqueue_input_readback(
                        prepared, renderer, target->target, true);
                if (!capture || !capture->ready())
                    return false;
                if (capture->succeeded()) {
                    group.worker->complete_inputs(prepared, group.sampled_textures);
                } else {
                    // No GPU draw was issued. Retry using the ordinary CPU
                    // snapshot if the external target could not be captured.
                    prepared.reset();
                    native_target = false;
                }
                capture.reset();
            }
            if (!prepared) {
                if (!target->iosurface && frame.pixels.empty() &&
                    !renderer->read_surface(*target->target, frame)) {
                    set_error(context, invalid_operation);
                    return true;
                }
                prepared = retained_frame
                    ? group.worker->prepare_cpu_draw(retained_frame, target->key, draw,
                          mode, raster, thread, display.surface_store(), previous_sequence)
                    : group.worker->prepare_cpu_draw(frame, target->key, draw,
                          mode, raster, thread, display.surface_store(), previous_sequence);
                if (!prepared)
                    return false;
                retained_frame.reset();
                if (!group.worker->inputs_ready(prepared)) {
                    set_error(context, invalid_operation);
                    return true;
                }
            }
            if (!gpu)
                gpu = group.worker->enqueue_draw(prepared, GlesProgramWorker::DrawOutput::CpuFrame);
            if (!gpu || !gpu->ready())
                return false;
            if (!gpu->succeeded()) {
                set_error(context, invalid_operation);
                return true;
            }
            if (native_target) {
                if (gpu->frame.host_surface != target->target || !gpu->frame.pixels.empty())
                    set_error(context, invalid_operation);
                return true;
            }
            const HostRectangle full { 0, 0, target->width, target->height };
            const auto crop = GlesProgramWorker::cpu_draw_readback_region(*prepared);
            const auto area = crop.value_or(full);
            const auto pixel_count = std::size_t { target->width } * target->height;
            auto& result = gpu->frame;
            if (area.x < 0 || area.y < 0 ||
                std::uint64_t { static_cast<std::uint32_t>(area.x) } + area.width > target->width ||
                std::uint64_t { static_cast<std::uint32_t>(area.y) } + area.height > target->height ||
                result.width != area.width || result.height != area.height ||
                result.pixels.size() != std::size_t { area.width } * area.height) {
                set_error(context, invalid_operation);
                return true;
            }
            const auto surface_offset = [&](std::uint32_t row) {
                return (std::size_t { static_cast<std::uint32_t>(area.y) } + row) *
                    target->width + static_cast<std::uint32_t>(area.x);
            };
            std::optional<std::vector<std::uint32_t>> current;
            if (target->iosurface) {
                // Preserve channels written by another client while the draw
                // was in flight, relative to the input used by EGL.
                const bool unchanged = !surface_generations.empty() &&
                    std::ranges::equal(target->iosurface->pages, surface_generations,
                        std::ranges::equal_to {}, generation_under_read_lock);
                if (!unchanged) {
                    current = SurfaceStore::read_shared_argb(*target->iosurface);
                    if (!current || current->size() != pixel_count) {
                        set_error(context, invalid_operation);
                        return true;
                    }
                    const auto baseline = GlesProgramWorker::cpu_draw_baseline(*prepared);
                    if (crop || !std::ranges::equal(*current, baseline)) {
                        for (std::uint32_t row = 0; row < area.height; ++row) {
                            const auto surface_row = surface_offset(row);
                            const auto local = std::size_t { row } * area.width;
                            for (std::uint32_t column = 0; column < area.width; ++column) {
                                const auto before = baseline[surface_row + column];
                                const auto latest = (*current)[surface_row + column];
                                if (latest == before)
                                    continue;
                                auto& output = result.pixels[local + column];
                                for (const auto channel :
                                    { 0xffU, 0xff00U, 0xff0000U, 0xff000000U }) {
                                    if ((before & channel) == (output & channel))
                                        output = (output & ~channel) | (latest & channel);
                                }
                            }
                        }
                    }
                }
            }
            auto retained_baseline = target->iosurface && crop && area.width && area.height && !current
                ? GlesProgramWorker::take_retained_cpu_draw_baseline(*prepared) : nullptr;
            if (crop && !retained_baseline) {
                auto pixels = current ? std::move(*current)
                                      : GlesProgramWorker::take_cpu_draw_baseline(*prepared);
                for (std::uint32_t row = 0; row < area.height && area.width != 0; ++row) {
                    std::copy_n(result.pixels.begin() + std::size_t { row } * area.width,
                        area.width, pixels.begin() + surface_offset(row));
                }
                result.pixels = std::move(pixels);
            }
            // An empty draw still completes the existing publication and seed
            // update. Other cropped draws touch only their proven rectangle.
            const auto write_area = area.width && area.height ? area : full;
            if (retained_baseline) {
                const auto published = target->target->replace_cpu_retained_region(
                    area, result.pixels, std::move(retained_baseline), [&] {
                        return display.write_retained_surface_argb(*target->iosurface,
                            result.pixels, area, surface_generations, SurfaceStore::ArgbSource::Rectangle);
                    });
                if (!published) {
                    set_error(context, invalid_operation);
                    return true;
                }
                target->resident_cpu_frame = published;
            } else {
                if (target->iosurface) {
                    if (current)
                        surface_generations.clear();
                    if (!display.write_retained_surface_argb(*target->iosurface,
                            result.pixels, write_area, surface_generations)) {
                        set_error(context, invalid_operation);
                        return true;
                    }
                }
                // A failed publication must never pair an older image with the
                // generations and draw sequence of the newly written target.
                target->resident_cpu_frame.reset();
                if (surface_generations.empty()) {
                    target->target->replace_cpu(std::move(result.pixels));
                } else {
                    target->resident_cpu_frame =
                        target->target->replace_cpu_retained(std::move(result.pixels));
                }
            }
            if (target->iosurface) {
                target->resident_page_generations = std::move(surface_generations);
                target->resident_draw_sequence = gpu->sequence();
            }
            return true;
        });
}

} // namespace ilemu::runtime_detail
