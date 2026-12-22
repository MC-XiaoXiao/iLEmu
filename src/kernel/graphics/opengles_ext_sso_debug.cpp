// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/cpu.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <new>

namespace ilemu {
namespace {
    namespace gl = gles_abi;
    constexpr std::uint32_t vertex_bit = 1U, fragment_bit = 2U;
    constexpr std::uint32_t pipeline_object = 0x8a4fU;
    constexpr std::size_t debug_string_limit = 1024;
    constexpr std::size_t debug_group_limit = 64;

    std::optional<std::string> debug_string(
        AddressSpace& memory, std::uint32_t address, std::uint32_t length)
    {
        if (!address)
            return std::string { };
        if (!length) {
            if (auto text = memory.read_c_string(address, debug_string_limit))
                return text;
            // A longer C string is truncated at the same limit as a byte span.
            length = debug_string_limit;
        }
        std::string text(
            std::min<std::size_t>(length, debug_string_limit), '\0');
        if (!memory.copy_out(
                address, std::as_writable_bytes(std::span { text })))
            return std::nullopt;
        return text;
    }

    bool write_string(AddressSpace& memory, std::string_view text,
        std::uint32_t capacity, std::uint32_t length, std::uint32_t output)
    {
        std::uint32_t copied = 0;
        if (capacity) {
            const auto count =
                std::min<std::size_t>(capacity - 1U, text.size());
            std::string terminated { text.substr(0, count) };
            terminated.push_back('\0');
            if (!output || !memory.copy_to_user(
                               output, std::as_bytes(std::span { terminated })))
                return false;
            copied = static_cast<std::uint32_t>(count);
        }
        return !length || memory.write32(length, copied);
    }

    std::optional<std::string> shader_source(
        AddressSpace& memory, std::uint32_t count, std::uint32_t strings)
    {
        if (count > gl::maximum_shader_strings ||
            (count && (!strings || !memory.accessible(strings, count * 4U,
                                       MemoryPermission::Read))))
            return std::nullopt;
        std::string source;
        for (std::uint32_t i = 0; i < count; ++i) {
            const auto address = memory.read32(strings + i * 4U);
            if (!address || !*address)
                return std::nullopt;
            auto part = memory.read_c_string(
                *address, gl::maximum_shader_source_bytes - source.size() + 1U);
            if (!part)
                return std::nullopt;
            source += *part;
        }
        return source;
    }

    std::uint32_t create_stage_program(
        GlesProgramState& programs, std::uint32_t type, std::string source)
    {
        const auto shader = programs.create_shader(type);
        auto* stage = programs.shader(shader);
        stage->source = std::move(source);
        stage->compile();
        std::uint32_t name = 0;
        try {
            // A compilation failure still returns a queryable program.
            name = programs.create_program();
            auto& program = *programs.program(name);
            program.separable = true;
            if (stage->compiled) {
                if (!programs.attach_shader(name, shader) || !programs.link(name))
                    program.info_log = "Could not link separable shader";
                static_cast<void>(programs.detach_shader(name, shader));
            } else {
                program.info_log = "Could not compile separable shader";
            }
        } catch (...) {
            programs.delete_program(name);
            programs.delete_shader(shader);
            throw;
        }
        programs.delete_shader(shader);
        return name;
    }
}

void OpenGlesHle::register_ext_sso_debug(UserlandHleRegistry& registry)
{
    const auto add = [this, &registry](std::string symbol, auto handler) {
        registry.register_function("/OpenGLES.framework/OpenGLES",
            std::move(symbol), [this, handler](UserlandHleCall& call) {
                auto* context = current_context(call);
                if (!context) {
                    call.set_return(0);
                    return set_gl_error(call, gl::invalid_operation);
                }
                try {
                    handler(call, *context);
                } catch (const std::bad_alloc&) {
                    call.set_return(0);
                    set_gl_error(call, gl::out_of_memory);
                }
            });
    };

    const auto parameter = [this](UserlandHleCall& call, ContextState&) {
        auto* program = programs_.program(call.argument(0));
        if (!program)
            return set_gl_error(call, programs_.is_shader(call.argument(0))
                                          ? gl::invalid_operation
                                          : gl::invalid_value);
        if (call.argument(2) > 1U)
            return set_gl_error(call, gl::invalid_value);
        const bool enabled = call.argument(2) != 0;
        switch (call.argument(1)) {
        case gl::program_binary_retrievable_hint:
            program->binary_retrievable_hint = enabled;
            break;
        case gl::program_separable_ext:
            program->separable = enabled;
            break;
        default:
            set_gl_error(call, gl::invalid_enum);
        }
    };
    add("_glProgramParameteri", parameter);
    add("_glProgramParameteriEXT", parameter);

    const auto pipeline_names = [this](bool generate) {
        return [this, generate](UserlandHleCall& call, ContextState& context) {
            const auto count = call.argument(0), address = call.argument(1);
            const auto access =
                generate ? MemoryPermission::Write : MemoryPermission::Read;
            if (!count)
                return;
            if (count > UINT32_MAX / 4U || !address ||
                !call.memory().accessible(address, count * 4U, access))
                return set_gl_error(call, gl::invalid_value);
            std::vector<std::uint32_t> retired;
            auto& pipelines = context.program_pipelines;
            for (std::uint32_t i = 0; i < count; ++i) {
                const auto slot = address + i * 4U;
                if (generate) {
                    auto& name = context.next_program_pipeline;
                    while (!name || pipelines.contains(name))
                        ++name;
                    pipelines.try_emplace(name);
                    if (!call.memory().write32(slot, name)) {
                        pipelines.erase(name);
                        return set_gl_error(call, gl::invalid_value);
                    }
                    ++name;
                } else {
                    const auto name = call.memory().read32(slot);
                    if (!name)
                        return set_gl_error(call, gl::invalid_value);
                    const auto it = pipelines.find(*name);
                    if (it == pipelines.end())
                        continue;
                    if (auto& pipeline = it->second) {
                        change_program_binding(pipeline->vertex_program, 0, retired);
                        change_program_binding(pipeline->fragment_program, 0, retired);
                        change_program_binding(pipeline->active_program, 0, retired);
                    }
                    pipelines.erase(it);
                    if (context.bound_program_pipeline == *name)
                        context.bound_program_pipeline = 0;
                    context.object_labels.erase({ pipeline_object, *name });
                }
            }
            if (!generate)
                sync_guest_frontend(call.memory());
            erase_host_programs(call, std::move(retired));
        };
    };
    add("_glGenProgramPipelinesEXT", pipeline_names(true));
    add("_glDeleteProgramPipelinesEXT", pipeline_names(false));
    add("_glBindProgramPipelineEXT",
        [this](UserlandHleCall& call, ContextState& context) {
            const auto name = call.argument(0);
            if (name) {
                const auto it = context.program_pipelines.find(name);
                if (it == context.program_pipelines.end())
                    return set_gl_error(call, gl::invalid_operation);
                if (!it->second)
                    it->second.emplace();
            }
            context.bound_program_pipeline = name;
            sync_guest_frontend(call.memory());
        });
    add("_glIsProgramPipelineEXT", [](UserlandHleCall& call,
                                       ContextState& context) {
        const auto it = context.program_pipelines.find(call.argument(0));
        call.set_return(it != context.program_pipelines.end() && it->second);
    });

    using Pipeline = ContextState::ProgramPipeline;
    const auto with_pipeline = [this](auto handler) {
        return [this, handler](UserlandHleCall& call, ContextState& context) {
            const auto it = context.program_pipelines.find(call.argument(0));
            if (it == context.program_pipelines.end())
                return set_gl_error(call, gl::invalid_operation);
            if (!it->second) {
                if (call.symbol() != "_glUseProgramStagesEXT" &&
                    call.symbol() != "_glActiveShaderProgramEXT")
                    return set_gl_error(call, gl::invalid_operation);
                it->second.emplace();
            }
            handler(call, *it->second);
        };
    };
    const auto separable = [this](std::uint32_t name) {
        const auto* program = programs_.program(name);
        return !name || (program && program->linked && program->linked_separable);
    };
    add("_glUseProgramStagesEXT",
        with_pipeline([this, separable](
                          UserlandHleCall& call, Pipeline& pipeline) {
            const auto stages = call.argument(1), name = call.argument(2);
            if (stages != UINT32_MAX && (stages & ~(vertex_bit | fragment_bit)))
                return set_gl_error(call, gl::invalid_value);
            if (!separable(name))
                return set_gl_error(call, gl::invalid_operation);
            const auto* program = programs_.program(name);
            std::vector<std::uint32_t> retired;
            if (stages & vertex_bit)
                change_program_binding(pipeline.vertex_program,
                    program && !program->vertex_source.empty() ? name : 0U, retired);
            if (stages & fragment_bit)
                change_program_binding(pipeline.fragment_program,
                    program && !program->fragment_source.empty() ? name : 0U, retired);
            erase_host_programs(call, std::move(retired));
        }));
    add("_glActiveShaderProgramEXT",
        with_pipeline([this](UserlandHleCall& call, Pipeline& pipeline) {
            const auto name = call.argument(1);
            const auto* program = programs_.program(name);
            if (name && (!program || !program->linked))
                return set_gl_error(call, gl::invalid_operation);
            std::vector<std::uint32_t> retired;
            change_program_binding(pipeline.active_program, name, retired);
            sync_guest_frontend(call.memory());
            erase_host_programs(call, std::move(retired));
        }));
    add("_glValidateProgramPipelineEXT",
        with_pipeline([separable](UserlandHleCall&, Pipeline& pipeline) {
            pipeline.info_log.clear();
            if (!separable(pipeline.vertex_program))
                pipeline.info_log =
                    "Vertex program is missing, unlinked or not separable";
            else if (!separable(pipeline.fragment_program))
                pipeline.info_log =
                    "Fragment program is missing, unlinked or not separable";
            pipeline.validated = pipeline.info_log.empty();
        }));
    add("_glGetProgramPipelineivEXT",
        with_pipeline([this](UserlandHleCall& call, const Pipeline& pipeline) {
            std::uint32_t value = 0;
            switch (call.argument(1)) {
            case gl::active_program_ext:
                value = pipeline.active_program;
                break;
            case gl::vertex_shader:
                value = pipeline.vertex_program;
                break;
            case gl::fragment_shader:
                value = pipeline.fragment_program;
                break;
            case gl::validate_status:
                value = pipeline.validated;
                break;
            case gl::info_log_length:
                value =
                    static_cast<std::uint32_t>(pipeline.info_log.size() + 1U);
                break;
            default:
                return set_gl_error(call, gl::invalid_enum);
            }
            if (!call.argument(2) ||
                !call.memory().write32(call.argument(2), value))
                set_gl_error(call, gl::invalid_value);
        }));
    add("_glGetProgramPipelineInfoLogEXT",
        with_pipeline([this](UserlandHleCall& call, const Pipeline& pipeline) {
            if (static_cast<std::int32_t>(call.argument(1)) < 0 ||
                !write_string(call.memory(), pipeline.info_log,
                    call.argument(1), call.argument(2), call.argument(3)))
                set_gl_error(call, gl::invalid_value);
        }));
    add("_glCreateShaderProgramvEXT",
        [this](UserlandHleCall& call, ContextState&) {
            const auto type = call.argument(0);
            if (type != gl::vertex_shader && type != gl::fragment_shader) {
                call.set_return(0);
                return set_gl_error(call, gl::invalid_enum);
            }
            auto source = shader_source(
                call.memory(), call.argument(1), call.argument(2));
            if (!source) {
                call.set_return(0);
                return set_gl_error(call, gl::invalid_value);
            }
            call.set_return(
                create_stage_program(programs_, type, std::move(*source)));
        });

    using Scalar = GlesProgramState::Scalar;
    const auto setter = [this](Scalar scalar, std::uint32_t rows, bool vector,
                            std::uint32_t columns = 1U) {
        return [this, scalar, columns, rows, vector](
                   UserlandHleCall& call, ContextState& context) {
            set_uniform({ call.cpu().processor_id(), &context, call.symbol(),
                            &call, {} },
                call.argument(0), 1, scalar, columns, rows, vector);
        };
    };
    add("_glProgramUniform1fEXT", setter(Scalar::Float, 1, false));
    add("_glProgramUniform2fEXT", setter(Scalar::Float, 2, false));
    add("_glProgramUniform3fEXT", setter(Scalar::Float, 3, false));
    add("_glProgramUniform4fEXT", setter(Scalar::Float, 4, false));
    add("_glProgramUniform1fvEXT", setter(Scalar::Float, 1, true));
    add("_glProgramUniform2fvEXT", setter(Scalar::Float, 2, true));
    add("_glProgramUniform3fvEXT", setter(Scalar::Float, 3, true));
    add("_glProgramUniform4fvEXT", setter(Scalar::Float, 4, true));
    add("_glProgramUniform1iEXT", setter(Scalar::Int, 1, false));
    add("_glProgramUniform2iEXT", setter(Scalar::Int, 2, false));
    add("_glProgramUniform3iEXT", setter(Scalar::Int, 3, false));
    add("_glProgramUniform4iEXT", setter(Scalar::Int, 4, false));
    add("_glProgramUniform1ivEXT", setter(Scalar::Int, 1, true));
    add("_glProgramUniform2ivEXT", setter(Scalar::Int, 2, true));
    add("_glProgramUniform3ivEXT", setter(Scalar::Int, 3, true));
    add("_glProgramUniform4ivEXT", setter(Scalar::Int, 4, true));
    add("_glProgramUniform1uiEXT", setter(Scalar::UInt, 1, false));
    add("_glProgramUniform2uiEXT", setter(Scalar::UInt, 2, false));
    add("_glProgramUniform3uiEXT", setter(Scalar::UInt, 3, false));
    add("_glProgramUniform4uiEXT", setter(Scalar::UInt, 4, false));
    add("_glProgramUniform1uivEXT", setter(Scalar::UInt, 1, true));
    add("_glProgramUniform2uivEXT", setter(Scalar::UInt, 2, true));
    add("_glProgramUniform3uivEXT", setter(Scalar::UInt, 3, true));
    add("_glProgramUniform4uivEXT", setter(Scalar::UInt, 4, true));
    const auto matrix = [setter](std::uint32_t columns, std::uint32_t rows) {
        return setter(Scalar::Float, rows, true, columns);
    };
    add("_glProgramUniformMatrix2fvEXT", matrix(2, 2));
    add("_glProgramUniformMatrix3fvEXT", matrix(3, 3));
    add("_glProgramUniformMatrix4fvEXT", matrix(4, 4));
    add("_glProgramUniformMatrix2x3fvEXT", matrix(2, 3));
    add("_glProgramUniformMatrix3x2fvEXT", matrix(3, 2));
    add("_glProgramUniformMatrix2x4fvEXT", matrix(2, 4));
    add("_glProgramUniformMatrix4x2fvEXT", matrix(4, 2));
    add("_glProgramUniformMatrix3x4fvEXT", matrix(3, 4));
    add("_glProgramUniformMatrix4x3fvEXT", matrix(4, 3));

    const auto object_label = [this](bool get) {
        return [this, get](UserlandHleCall& call, ContextState& context) {
            const auto type = call.argument(0), object = call.argument(1);
            const auto size = call.argument(2);
            const auto exists = [&]() -> std::optional<bool> {
                switch (type) {
                case 0x9151U: return resources_.has_buffer(object);
                case 0x8b48U: return programs_.is_shader(object);
                case 0x8b40U: return programs_.is_program(object);
                case 0x9154U:
                    return context.vertex_array_objects.contains(object) &&
                           context.vertex_array_objects.at(object).has_value();
                case 0x9153U:
                    return context.queries.contains(object) &&
                           context.queries.at(object).target != 0;
                case pipeline_object:
                    return context.program_pipelines.contains(object) &&
                           context.program_pipelines.at(object).has_value();
                case 0x1702U:
                    return texture_names_.contains(object) &&
                           resources_.has_texture(texture_names_.at(object));
                case gl::framebuffer:
                    return context.framebuffers.contains(object) &&
                           context.framebuffers.at(object).created;
                case gl::renderbuffer:
                    return context.sharegroup->renderbuffers.contains(object) &&
                           context.sharegroup->renderbuffers.at(object).created;
                case 0x82e6U:
                    return context.sharegroup->samplers.contains(object);
                case gl::transform_feedback:
                    return context.feedback_objects.contains(object) &&
                           context.feedback_objects.at(object).has_value();
                default: return std::nullopt;
                }
            }();
            if (!exists)
                return set_gl_error(call, gl::invalid_enum);
            if (static_cast<std::int32_t>(size) < 0)
                return set_gl_error(call, gl::invalid_value);
            if (!object || !*exists)
                return set_gl_error(call, gl::invalid_operation);
            const auto key = std::pair { type, object };
            auto& labels = context.object_labels;
            if (!get) {
                if (!call.argument(3)) {
                    labels.erase(key);
                    return;
                }
                auto text = debug_string(call.memory(), call.argument(3), size);
                if (!text)
                    return set_gl_error(call, gl::invalid_value);
                labels.insert_or_assign(key, std::move(*text));
                return;
            }
            const auto it = labels.find(key);
            const std::string_view text = it == labels.end()
                                              ? std::string_view { }
                                              : std::string_view { it->second };
            const auto length = call.argument(3), output = call.argument(4);
            if (!output) {
                if (length && !call.memory().write32(length,
                                  static_cast<std::uint32_t>(text.size())))
                    set_gl_error(call, gl::invalid_value);
            } else if (!write_string(call.memory(), text, size, length, output))
                set_gl_error(call, gl::invalid_value);
        };
    };
    add("_glLabelObjectEXT", object_label(false));
    add("_glGetObjectLabelEXT", object_label(true));
    add("_glInsertEventMarkerEXT",
        [this](UserlandHleCall& call, ContextState&) {
            if (static_cast<std::int32_t>(call.argument(0)) < 0)
                set_gl_error(call, gl::invalid_value);
        });
    add("_glPushGroupMarkerEXT",
        [this](UserlandHleCall& call, ContextState& context) {
            const auto length = call.argument(0);
            if (static_cast<std::int32_t>(length) < 0)
                return set_gl_error(call, gl::invalid_value);
            if (context.debug_group_stack.size() >= debug_group_limit)
                return;
            auto text = debug_string(call.memory(), call.argument(1), length);
            if (!text)
                return set_gl_error(call, gl::invalid_value);
            context.debug_group_stack.push_back(std::move(*text));
        });
    add("_glPopGroupMarkerEXT", [](UserlandHleCall&, ContextState& context) {
        if (!context.debug_group_stack.empty())
            context.debug_group_stack.pop_back();
    });
}

} // namespace ilemu
