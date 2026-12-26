// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "foundation/address_space.hpp"
#include "foundation/userland_hle.hpp"
#include "kernel/opengles_hle.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace ilemu {
namespace {
    namespace gl = gles_abi;
    using Word = std::uint32_t;
    using Variable = GlesProgramState::ActiveVariable;

    bool write_words(
        UserlandHleCall& call, Word address, std::span<const Word> words)
    {
        return words.empty() || (address && call.memory().copy_to_user(
                                                address, std::as_bytes(words)));
    }

    std::optional<Word> property(const Variable& variable, Word pname)
    {
        switch (pname) {
        case 0x8a37:
            return variable.type;
        case 0x8a38:
            return variable.size;
        case 0x8a39:
            return static_cast<Word>(variable.name.size() + 1);
        case 0x8a3a:
            return variable.block_index;
        case 0x8a3b:
            return variable.offset;
        case 0x8a3c:
            return variable.array_stride;
        case 0x8a3d:
            return variable.matrix_stride;
        case 0x8a3e:
            return variable.row_major;
        default:
            return std::nullopt;
        }
    }
}

void OpenGlesHle::reflect_uniforms(UserlandHleCall& call)
{
    const auto symbol = call.symbol();
    const auto name = call.argument(0);
    auto* program = programs_.program(name);
    const bool frag = symbol == "_glGetFragDataLocation";
    const bool lookup = frag || symbol == "_glGetUniformBlockIndex";
    if (!program || !program->linked) {
        if (lookup)
            call.set_return(UINT32_MAX);
        return set_gl_error(call, program || programs_.is_shader(name)
                                      ? gl::invalid_operation
                                      : gl::invalid_value);
    }
    auto& blocks = program->uniform_blocks;
    if (lookup) {
        const auto key = call.string_argument(1, 4096);
        Word result = UINT32_MAX;
        if (!key)
            set_gl_error(call, gl::invalid_value);
        else if (frag) {
            const auto it = program->fragment_locations.find(*key);
            if (it != program->fragment_locations.end())
                result = static_cast<Word>(it->second);
        } else {
            const auto it = std::ranges::find(
                blocks, *key, &GlesProgramState::UniformBlock::name);
            if (it != blocks.end())
                result = static_cast<Word>(it - blocks.begin());
        }
        return call.set_return(result);
    }
    const auto index = call.argument(1);
    const auto& variables = program->active_uniforms;
    const bool indices = symbol == "_glGetUniformIndices";
    if (indices || symbol == "_glGetActiveUniformsiv") {
        const auto count = index, input = call.argument(2),
                   pname = call.argument(3);
        if (count > gl::maximum_resource_bytes / sizeof(Word))
            return set_gl_error(call, gl::invalid_value);
        if (!indices && !property({ }, pname))
            return set_gl_error(call, gl::invalid_enum);
        if (!count)
            return;
        if (!input ||
            !call.memory().accessible(input, count * 4, MemoryPermission::Read))
            return set_gl_error(call, gl::invalid_value);
        std::vector<Word> words(count);
        if (!call.memory().copy_out(
                input, std::as_writable_bytes(std::span { words })))
            return set_gl_error(call, gl::invalid_value);
        for (auto& word : words) {
            if (indices) {
                auto key = call.memory().read_c_string(word);
                if (!word || !key)
                    return set_gl_error(call, gl::invalid_value);
                auto it = std::ranges::find(variables, *key, &Variable::name);
                if (it == variables.end())
                    it = std::ranges::find(
                        variables, *key + "[0]", &Variable::name);
                word = it == variables.end()
                           ? UINT32_MAX
                           : static_cast<Word>(it - variables.begin());
            } else {
                if (word >= variables.size())
                    return set_gl_error(call, gl::invalid_value);
                word = *property(variables[word], pname);
            }
        }
        if (!write_words(call, call.argument(indices ? 3 : 4), words))
            set_gl_error(call, gl::invalid_value);
        return;
    }
    if (index >= blocks.size())
        return set_gl_error(call, gl::invalid_value);
    auto& block = blocks[index];
    const auto param = call.argument(2);
    if (symbol == "_glUniformBlockBinding") {
        if (param >= gl::uniform_bindings)
            return set_gl_error(call, gl::invalid_value);
        block.binding = param;
        return;
    }
    const auto output = call.argument(3);
    if (symbol == "_glGetActiveUniformBlockName") {
        if (param > INT32_MAX)
            return set_gl_error(call, gl::invalid_value);
        const auto length = std::min(
            static_cast<Word>(block.name.size()), param ? param - 1 : 0U);
        const auto address = call.argument(4);
        if ((output && !call.memory().write32(output, length)) ||
            (param && (!address || address > UINT32_MAX - length ||
                          !call.memory().copy_to_user(address,
                              std::as_bytes(
                                  std::span { block.name.data(), length })) ||
                          !call.memory().write8(address + length, 0))))
            set_gl_error(call, gl::invalid_value);
        return;
    }
    Word value = 0;
    switch (param) {
    case 0x8a3f:
        value = block.binding;
        break;
    case 0x8a40:
        value = block.data_size;
        break;
    case 0x8a41:
        value = static_cast<Word>(block.name.size() + 1);
        break;
    case 0x8a42:
        value = static_cast<Word>(block.indices.size());
        break;
    case 0x8a43:
        if (!write_words(call, output, block.indices))
            set_gl_error(call, gl::invalid_value);
        return;
    case 0x8a44:
        value = block.vertex;
        break;
    case 0x8a46:
        value = block.fragment;
        break;
    default:
        return set_gl_error(call, gl::invalid_enum);
    }
    if (!output || !call.memory().write32(output, value))
        set_gl_error(call, gl::invalid_value);
}

void OpenGlesHle::program_binary(UserlandHleCall& call)
{
    const auto name = call.argument(0);
    auto* program = programs_.program(name);
    if (!program)
        return set_gl_error(call, programs_.is_shader(name)
                                      ? gl::invalid_operation
                                      : gl::invalid_value);
    if (call.symbol() == "_glGetProgramBinary") {
        const auto capacity = call.argument(1), length = call.argument(2),
                   format = call.argument(3), output = call.argument(4);
        if (capacity > INT32_MAX)
            return set_gl_error(call, gl::invalid_value);
        const auto data = program->binary();
        if (data.empty() || capacity < data.size())
            return set_gl_error(call, gl::invalid_operation);
        if (!format || !output || !call.memory().copy_to_user(output, data) ||
            !call.memory().write32(format, gl::program_binary_format) ||
            (length &&
                !call.memory().write32(length, static_cast<Word>(data.size()))))
            set_gl_error(call, gl::invalid_value);
        return;
    }
    if (call.argument(1) != gl::program_binary_format)
        return set_gl_error(call, gl::invalid_enum);
    const auto input = call.argument(2), length = call.argument(3);
    if (!input || length > gl::maximum_resource_bytes)
        return set_gl_error(call, gl::invalid_value);
    const auto data = call.memory().read_bytes(input, length);
    if (!data)
        return set_gl_error(call, gl::invalid_value);
    auto saved = std::make_shared<GlesProgramState::BinaryState>();
    if (!program->load_binary(*data, *saved)) {
        program->linked = program->validated = program->native_execution =
            false;
        programs_.refresh_linked_mask(name);
        program->info_log = "Invalid ILE3 program binary";
        sync_guest_frontend(call.memory());
        return;
    }
    programs_.reflect_sources(name);
    finish_program_link(call, std::move(saved));
}

void OpenGlesHle::register_es3_textures_uniforms(UserlandHleRegistry& registry)
{
    const auto add = [this, &registry](
                         std::initializer_list<const char*> symbols,
                         UserlandHleRegistry::Handler handler) {
        for (auto symbol : symbols)
            registry.register_state_function("/OpenGLES.framework/OpenGLES", symbol,
                [this, handler](UserlandHleCall& call) {
                    const auto failure = [&] {
                        if (call.symbol() == "_glIsSampler")
                            call.set_return(0);
                        if (call.symbol() == "_glGetUniformBlockIndex" ||
                            call.symbol() == "_glGetFragDataLocation")
                            call.set_return(UINT32_MAX);
                    };
                    if (!current_context(call)) {
                        failure();
                        return set_gl_error(call, gl::invalid_operation);
                    }
                    try {
                        handler(call);
                    } catch (const std::bad_alloc&) {
                        failure();
                        set_gl_error(call, gl::out_of_memory);
                    }
                }, std::string_view { symbol } == "_glBindSampler" ?
                    UserlandHleRegistry::StateAbi::ContextFirst : UserlandHleRegistry::StateAbi::None);
    };

    add({ "_glTexImage3D", "_glTexSubImage3D", "_glCompressedTexImage3D",
            "_glCompressedTexSubImage3D" },
        [this](UserlandHleCall& call) {
            auto& context = *current_context(call);
            const auto image = texture_image(
                call, context, static_cast<std::int32_t>(call.argument(1)));
            if (!image)
                return;
            const bool sub =
                call.symbol().find("SubImage") != std::string_view::npos;
            const bool compressed =
                call.symbol().find("Compressed") != std::string_view::npos;
            const auto first = sub ? 5U : 3U;
            const auto width = call.argument(first),
                       height = call.argument(first + 1),
                       depth = call.argument(first + 2);
            const auto level = image->second;
            const bool volume = call.argument(0) == gl::texture_3d;
            const auto limit = (volume ? gl::maximum_3d_size
                                       : open_gles_guest_capabilities(
                                             context.guest_capabilities)
                                             .maximum_texture_dimension) >>
                               level;
            if (width > limit || height > limit ||
                depth > (volume ? limit : gl::maximum_array_layers) ||
                (!sub && call.argument(6)))
                return set_gl_error(call, gl::invalid_value);
            const auto format = sub          ? call.argument(8)
                                : compressed ? call.argument(2)
                                             : call.argument(7);
            const auto size_or_type = call.argument(sub          ? 9U
                                                    : compressed ? 7U
                                                                 : 8U);
            const GlesResourceStore::VolumeUpload upload { level,
                sub ? call.argument(2) : 0, sub ? call.argument(3) : 0,
                sub ? call.argument(4) : 0, width, height, depth,
                sub ? 0 : call.argument(2), format,
                compressed ? 0 : size_or_type,
                call.argument(sub          ? 10U
                              : compressed ? 8U
                                           : 9U),
                compressed ? size_or_type : 0, context.unpack_image_height,
                context.unpack_skip_images, sub, compressed };
            const auto error = resources_.upload_texture_3d(call.memory(),
                image->first, upload, context.unpack,
                resources_.buffer(
                    context.additional_binding(gl::pixel_unpack_buffer)));
            if (error)
                set_gl_error(call, error);
        });
    add({ "_glTexStorage2D", "_glTexStorage2DEXT", "_glTexStorage3D" },
        [this](UserlandHleCall& call) {
            auto& context = *current_context(call);
            const auto target = call.argument(0);
            const bool volume = target == gl::texture_3d;
            const bool layered = volume || target == gl::texture_2d_array;
            if (layered != (call.symbol() == "_glTexStorage3D") ||
                (!layered && target != gl::texture_2d &&
                    target != gl::texture_cube_map))
                return set_gl_error(call, gl::invalid_enum);
            const auto limit = volume ? gl::maximum_3d_size
                                      : open_gles_guest_capabilities(
                                            context.guest_capabilities)
                                            .maximum_texture_dimension;
            if (call.argument(3) > limit || call.argument(4) > limit)
                return set_gl_error(call, gl::invalid_value);
            const auto error =
                resources_.texture_storage(active_texture(context, target),
                    call.argument(1), call.argument(2), call.argument(3),
                    call.argument(4), layered ? call.argument(5) : 1U);
            if (error)
                set_gl_error(call, error);
        });
    add({ "_glCopyTexSubImage3D" },
        [this](UserlandHleCall& call) { copy_texture(call); });
    add({ "_glCopyTextureLevelsAPPLE" }, [this](UserlandHleCall& call) {
        const auto dst = texture_names_.find(call.argument(0)),
                   src = texture_names_.find(call.argument(1));
        if (dst == texture_names_.end() || src == texture_names_.end())
            return set_gl_error(call, gl::invalid_value);
        const auto error = resources_.copy_texture_levels(
            dst->second, src->second, call.argument(2), call.argument(3));
        if (error)
            set_gl_error(call, error);
    });
    add({ "_glGenSamplers", "_glDeleteSamplers" }, [this](
                                                       UserlandHleCall& call) {
        const auto count = call.argument(0), address = call.argument(1);
        if (!count)
            return;
        const bool generate = call.symbol() == "_glGenSamplers";
        if (count > gl::maximum_resource_bytes / 4 || !address ||
            !call.memory().accessible(address, count * 4,
                generate ? MemoryPermission::Write : MemoryPermission::Read))
            return set_gl_error(call, gl::invalid_value);
        auto& group = current_context(call)->sharegroup;
        for (auto i = 0U; i < count; ++i) {
            if (generate) {
                const auto name = resources_.generate_sampler();
                group->samplers.insert(name);
                if (!call.memory().write32(address + i * 4, name))
                    return set_gl_error(call, gl::invalid_value);
            } else {
                const auto name =
                    call.memory().read32(address + i * 4).value_or(0);
                if (!group->samplers.erase(name))
                    continue;
                resources_.erase_sampler(name);
                for (auto& [id, context] : contexts_) {
                    static_cast<void>(id);
                    if (context.sharegroup == group) {
                        std::ranges::replace(context.bound_samplers, name, 0U);
                        context.object_labels.erase({ 0x82e6U, name });
                    }
                }
            }
        }
    });
    add({ "_glIsSampler" }, [this](UserlandHleCall& call) {
        call.set_return(current_context(call)->sharegroup->samplers.contains(
            call.argument(0)));
    });
    add({ "_glBindSampler" }, [this](UserlandHleCall& call) {
        auto& context = *current_context(call);
        const auto unit = call.argument(0), name = call.argument(1);
        if (unit >= context.bound_samplers.size())
            return set_gl_error(call, gl::invalid_value);
        if (name && !context.sharegroup->samplers.contains(name))
            return set_gl_error(call, gl::invalid_operation);
        context.bound_samplers[unit] = name;
    });
    add({ "_glSamplerParameteri", "_glSamplerParameteriv",
            "_glSamplerParameterf", "_glSamplerParameterfv",
            "_glGetSamplerParameteriv", "_glGetSamplerParameterfv" },
        [this](UserlandHleCall& call) {
            const auto name = call.argument(0), param = call.argument(1),
                       arg = call.argument(2);
            auto* sampler = resources_.sampler(name);
            if (!sampler ||
                !current_context(call)->sharegroup->samplers.contains(name))
                return set_gl_error(call, gl::invalid_operation);
            const auto symbol = call.symbol();
            const bool floating =
                symbol.ends_with('f') || symbol.ends_with("fv");
            if (symbol == "_glGetSamplerParameteriv" ||
                symbol == "_glGetSamplerParameterfv") {
                const auto value = sampler->get(param);
                if (!value)
                    return set_gl_error(call, gl::invalid_enum);
                const auto word =
                    floating ? std::bit_cast<Word>(static_cast<float>(*value))
                             : static_cast<Word>(static_cast<std::int32_t>(
                                   std::clamp(std::round(*value), -2147483648.,
                                       2147483647.)));
                if (!arg || !call.memory().write32(arg, word))
                    set_gl_error(call, gl::invalid_value);
                return;
            }
            auto word = arg;
            if (symbol.ends_with('v')) {
                const auto read = call.memory().read32(arg);
                if (!arg || !read)
                    return set_gl_error(call, gl::invalid_value);
                word = *read;
            }
            if (continuous_parameter(param) && !floating)
                word = std::bit_cast<Word>(
                    static_cast<float>(static_cast<std::int32_t>(word)));
            else if (!continuous_parameter(param) && floating) {
                const auto value = std::bit_cast<float>(word);
                if (!std::isfinite(value) || value < 0 ||
                    static_cast<double>(value) > UINT32_MAX)
                    return set_gl_error(call, gl::invalid_enum);
                word = static_cast<Word>(std::round(value));
            }
            if (const auto error = sampler->set(param, word))
                set_gl_error(call, error);
        });

    using Scalar = GlesProgramState::Scalar;
    const auto setter = [this](Word columns, Word rows, bool vector) {
        return [this, columns, rows, vector](UserlandHleCall& call) {
            set_current_uniform(call,
                columns == 1 ? Scalar::UInt : Scalar::Float, columns, rows,
                vector);
        };
    };
    add({ "_glUniform1ui" }, setter(1, 1, false));
    add({ "_glUniform2ui" }, setter(1, 2, false));
    add({ "_glUniform3ui" }, setter(1, 3, false));
    add({ "_glUniform4ui" }, setter(1, 4, false));
    add({ "_glUniform1uiv" }, setter(1, 1, true));
    add({ "_glUniform2uiv" }, setter(1, 2, true));
    add({ "_glUniform3uiv" }, setter(1, 3, true));
    add({ "_glUniform4uiv" }, setter(1, 4, true));
    add({ "_glGetUniformuiv" },
        [this](UserlandHleCall& call) { get_uniform(call); });
    add({ "_glUniformMatrix2x3fv" }, setter(2, 3, true));
    add({ "_glUniformMatrix3x2fv" }, setter(3, 2, true));
    add({ "_glUniformMatrix2x4fv" }, setter(2, 4, true));
    add({ "_glUniformMatrix4x2fv" }, setter(4, 2, true));
    add({ "_glUniformMatrix3x4fv" }, setter(3, 4, true));
    add({ "_glUniformMatrix4x3fv" }, setter(4, 3, true));
    add({ "_glGetUniformIndices", "_glGetActiveUniformsiv",
            "_glGetUniformBlockIndex", "_glGetActiveUniformBlockiv",
            "_glGetActiveUniformBlockName", "_glUniformBlockBinding",
            "_glGetFragDataLocation" },
        [this](UserlandHleCall& call) { reflect_uniforms(call); });
    add({ "_glGetProgramBinary", "_glProgramBinary" },
        [this](UserlandHleCall& call) { program_binary(call); });
}
} // namespace ilemu
